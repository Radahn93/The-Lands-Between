# The Lands Between（交界地）研发过程

[English](DEVELOPMENT.md) | 简体中文

这份文档按解决问题的顺序，说明 The Lands Between 的核心 kext TBICMBridge 背后的思路：怎样找到故障点，怎样让苹果的代码变得可读，钩子为什么挂在现在的位置，
以及每一轮真机测试怎样改变了驱动。技术参考见 [DESIGN.zh-CN.md](DESIGN.zh-CN.md)，各版本的改动见
[更新日志](../CHANGELOG.zh-CN.md)。想在自己的硬件上照着做，请从 [METHOD.zh-CN.md](METHOD.zh-CN.md) 开始。

文中引用的地址都是 macOS 15.8.3（24H241）启动内核集合里未加 slide 的地址，只用于对照；驱动里一律按符号名解析。

## 目录

1. [起点](#1-起点)
2. [工作方法](#2-工作方法)
3. [找准故障点](#3-找准故障点)
4. [让苹果的代码可读](#4-让苹果的代码可读)
5. [逆向控制通道](#5-逆向控制通道)
6. [协议参考Linux 的 ICM 驱动](#6-协议参考linux-的-icm-驱动)
7. [设计决策与取舍](#7-设计决策与取舍)
8. [第一次上机前的假设](#8-第一次上机前的假设)
9. [真机测试](#9-真机测试)
10. [审计](#10-审计)
11. [结果怎样核实](#11-结果怎样核实)
12. [经验](#12-经验)
13. [尚未解决的问题](#13-尚未解决的问题)
14. [附录关键地址](#附录关键地址)

## 1. 起点

| | |
|---|---|
| 机器 | Intel NUC8i5BEK（Bean Canyon），SMBIOS `Macmini8,1` |
| 控制器 | Alpine Ridge C 2C（JHL6340）：NHI `8086:15d9`，桥 `8086:15da`，xHCI `8086:15db`，挂在根端口 RP05 下 |
| 系统 | macOS 15.8.3（24H241），Darwin 24.6.0 |
| 苹果驱动 | IOThunderboltFamily 9.3.3，AppleThunderboltNHI 7.2.81（都在 BootKernelExtensions.kc 里） |
| 引导 | OpenCore，Lilu 1.7.2；RP05 走 ACPI 热插拔（`_E40 → XE40` 加 SSDT） |
| 工具 | Ghidra（通过 REA 分析服务）、llvm-objdump、几个 Python 小脚本、Xcode 的 clang |

**现象。** 系统信息显示"雷雳/USB4：未载入驱动程序"。雷电口的 PCIe 热插拔和睡眠在此之前已经调稳，靠的是 ICM 加 ACPI 热插拔。

**目标。** 方案由 Radahn93 提出：借鉴 nullmoth 的 nvidia-macos-driver，写一个只负责转译的 kext：挂住苹果驱动收发控制包的函数，并且

- 读请求交给真实硬件；
- 写请求吞掉，记进影子副本，苹果读回时返回它自己写的值；
- 建隧道这类真实操作仍交给 ICM；
- 把 ICM 的插拔事件翻译成苹果驱动能理解的通知。

**不做的事。** 不停用 ICM，不让苹果驱动真正接管控制器，也不破坏已经调好的热插拔和睡眠。

## 2. 工作方法

每一步都遵循五条规则：

1. **先有证据再写代码。** 每处改动都从机器上的观察出发，而不是从"苹果驱动大概是这样工作的"这种假设出发。
2. **二进制就是规格书。** 包格式、挂钩点、对象生命周期和函数签名都从苹果的代码里读出来。Linux 只用作 ICM 协议的参考。
3. **改动尽量小。** 挂尽量少的函数，挂在最窄的地方，苹果自己的逻辑原样运行。
4. **出错就退回。** 每个苹果函数都按名字解析并检查。缺了什么或者情况不对，就保持透传，机器的表现和没装这个 kext 一样。
5. **诊断是产品的一部分。** 驱动在 IORegistry 里发布计数、生命周期日志和可选的包轨迹，`tools/collect.sh`
   一次收集一轮测试。每一轮只验证一个假设。

## 3. 找准故障点

用 `kmutil`、`ioreg`、`system_profiler` 和统一日志观察到：

1. 两个苹果驱动都已加载。
2. 注册表里 `NHI0 → AppleThunderboltHAL → AppleThunderboltNHIType3 → IOThunderboltController` 这条链都在，
   但控制器下面只有 `IOThunderboltLocalNode` 和 `IOThunderboltPort`，**一个 `IOThunderboltSwitch` 都没有**。
3. `AppleThunderboltHAL` 的统计是 `Total Tx Packets = 8`、`Total Rx Packets = 0`。
4. 内核日志在接收环分配之后就没有下文了。

也就是说，控制环发出了 8 个包，一个回包都没收到。后面的逆向证实，这 8 个包就是第一次读根路由器头部和它的重试。
读不到，根交换机就建不出来；没有根交换机，后面的一切都不会出现。

## 4. 让苹果的代码可读

从 macOS 11 起，`/System/Library/Extensions` 里的 kext 包已经不带可执行文件，代码都在 `BootKernelExtensions.kc` 里
（`MH_FILESET` 格式，本机有 211 个条目）。为了单独分析 IOThunderboltFamily，写了 `tools/kcinfo.py` 和
`tools/kcextract.py`，把一个 `LC_FILESET_ENTRY` 切出来，变成独立的 `MH_KEXT_BUNDLE`。过程中解决了三个问题：

| 问题 | 现象 | 解决 |
|---|---|---|
| 指针格式 | 预期的链式指针格式 8，实际是 **11** | 格式 11 是 `DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE`：位域与 8 相同，步长 **1 字节** |
| `segment_offset` | `__HIB` 段算出来是 `0xffff…f00000`，越界 | 这个值相对 Mach header，而 `__HIB` 在 header 之前，所以会回绕；改为按段的索引取 vmaddr 和 fileoff |
| fixup 目标基址 | 抽出来的 vtable 指针整体多了 0x100000 | 目标相对**最低的段 `__HIB`**，不是 `__TEXT`；改正后 vtable 和反编译结果都对上了 |

另加两个零填充段（`__KC_LO`、`__KC_HI`），把 36,546 个内核和相关 family 的符号挂到真实地址上，反汇编里对内核的调用就能带出名字
（`_IOLog`、`IOBufferMemoryDescriptor::withCapacity` 等）。抽出来的 IOThunderboltFamily 有 9,251 个带完整 C++ 名字的符号
（修正了 23,482 个 fixup），AppleThunderboltNHI 有 1,914 个符号（4,637 个 fixup）。

## 5. 逆向控制通道

### 5.1 根交换机是怎么建的

`IOThunderboltConnectionManager::createRootSwitch()` 用一个预先建好的读命令（route 0、switch 空间、offset 0、5 个 dword），
通过 `submitSynchronous()` 读根路由器头部，再把 ID 交给 `IOThunderboltController::createSwitchForDeviceHeader()`。
`IOThunderboltConnectionManager::scan()` 第一件事就是调用它。所以根交换机缺失，就等于这一次同步读失败了。

### 5.2 包格式

来自 `IOThunderboltConfigReadCommand::prepareForExecution` 和对应的写命令：

```
dword0 = BE(route_hi)   dword1 = BE(route_lo)
dword2 = BE(offset[12:0] | len[18:13] | port[24:19] | space[26:25] | seq[28:27])
data[len] ...           CRC = BE(_IOThunderboltCRC32(pkt, n))
tx->setLength(); tx->setEOF(pdf); tx->setSOF(pdf)     // PDF 记录在描述符里，不在包体里
```

把所有调用 `setEOF` 的地方扫一遍，得到苹果会发出的 PDF：1 读、2 写、3 错误、4 notify-ack、6/7 XDomain、8 CM override、
9 reset、0xd prepare-to-sleep。写回包必须回显长度、端口、空间、偏移和序号（`IOThunderboltConfigWriteCommand::processResponse`）。

### 5.3 发送的咽喉

`submitRequestQueueWorkToTransmitter` 和 `submitResponseQueueWorkToTransmitter` 都是先 `cmd->prepareForExecution(tx)`，
再经 vtable 调 **`checkPacketUnderSizeLimit(cmd, tx)`**，最后才 `txQueue->submit(tx)`。release 版里这个函数只比较帧长、返回 true。
挂住它，就能同时拿到命令对象*和*组好的帧，时机正好在帧进入硬件之前。苹果的请求队列一次只放出一个请求。

### 5.4 接收路径

`rxCommandCallback(ctx, status, rx)` 先把帧交给注册的 listener，再交给当前请求或当前响应的 `processResponse()`，然后完成或重发。
`status` 是 `kIOReturnAborted` 时这些全部跳过：只回收帧并踢一下发送器。于是"吞掉一个帧"有了干净的做法：用 Aborted 调原函数。
`completeCommand(cmd, status)` 只在 `cmd` 是当前请求或当前响应时才起作用，可以放心直接调用；读写命令的 `complete()`
只读取 `prepareForExecution` 清零过的错误标志。

### 5.5 插拔事件

`IOThunderboltControlPath::fakePlugEvent` 在 release 版里最后是 `ud2`：**一调用就 panic**。真实的 PDF 5 插拔包由
`IOThunderboltSwitch::listenerCallback` 处理，最终走到 `IOThunderboltConnectionManager::startRescan()`。
把 ICM 事件转成一次 `startRescan()`，效果和苹果处理插拔包一样，而且不用伪造接收帧。

### 5.6 其他影响设计的事实

- `createSwitchForDeviceHeader` 把 `8086:15da` 映射到 `IOThunderboltSwitchType3`：苹果支持这颗芯片。
- 接收环创建时 SOF/EOF 的 PDF 掩码都是 `0xffff`，ICM 的帧（PDF 10 和 12）能送进回调。
- AppleThunderboltNHI 从不访问 ICM 的 mailbox、`FW_STS` 和 `REG_RESET`：固件启动的 ICM 在 macOS 下一直在运行。
- 驱动需要的每个苹果函数都是所在 kext 的外部符号，Lilu 能按名字解析。

## 6. 协议参考：Linux 的 ICM 驱动

常量对照 Linux `drivers/thunderbolt`（`icm.c`、`nhi_regs.h`、`tb_msgs.h`）核对过：

- PDF：读 1、写 2、错误 3、notify-ack 4、事件 5、XDomain 6/7、override 8、reset 9、**ICM 事件 10、ICM 命令 11、ICM 回包 12**。
- NHI 寄存器：`REG_INMAIL_DATA` 0x39900，`REG_INMAIL_CMD` 0x39904，`REG_OUTMAIL_CMD` 0x3990c（bit 11:8 是 opmode），
  `REG_FW_STS` 0x39944（bit 0 ICM 已启用，bit 31 NVM 认证完成）。
- mailbox 命令：`SAVE_DEVS` 5、`DRV_UNLOADS` 7、`ALLOW_ALL_DEVS` 0x23。ICM 命令：`DRIVER_READY` 3、`APPROVE_DEVICE` 4。
  ICM 事件：设备接入 3、断开 4。
- Linux 在 Alpine Ridge 上的启动顺序：确认 ICM 在运行 → 等 NVM 认证完成并读 opmode → CM 模式下发 `ALLOW_ALL_DEVS` →
  复位两个物理口 → `DRIVER_READY` → 之后才读路由器。挂起：先 `SAVE_DEVS` 再 `DRV_UNLOADS`；恢复：重新发 `DRIVER_READY`。

TBICMBridge 照这个顺序做，只有**复位物理口**这一步不做，因为它会断开开机时已经接好的设备。

## 7. 设计决策与取舍

| 问题 | 选择 | 放弃的方案和原因 |
|---|---|---|
| 发送挂在哪里 | `checkPacketUnderSizeLimit` | 挂各个 `prepareForExecution`：类太多，还漏掉两段式命令；挂 NHI 发送环：太底层，拿不到命令对象 |
| 接收挂在哪里 | `rxCommandCallback`，吞包时用 Aborted | 注册自己的 listener：要继承苹果的类，也没法保证排第一 |
| 写怎么吞 | 改写成同地址的读，读回后 `completeCommand(cmd, 0)` | 伪造写回包：要自己注入接收帧；返回 false：命令会重新入队，不会被丢弃 |
| 影子语义 | 按位：`mask = hw ^ apple`，读回 `(hw & ~mask) \| (apple & mask)` | 整个 dword 钉住会把状态位和自清零位冻住（仍可用 `tbxshadow=1` 切换） |
| 自清零位 | 被钉住的 dword 在短时间内连续读 32 次后交还硬件 | 不处理的话，苹果轮询"命令完成"位会一直超时 |
| Reset、CM override、prepare-to-sleep | 改写成 route 0 的 1-dword 读，按成功完成 | 直接丢弃：苹果会重试；读目标 route：设备拔掉后会失败 |
| ICM 命令通道 | 借苹果自己的一个读命令，用 `submitSynchronous()` 发送 | 直接往 ring 0 写描述符：一个环有两个主人 |
| 插拔通知 | ICM 事件进队列，由线程在 250 ms 后调 `startRescan()` | `fakePlugEvent` 会 panic；伪造 PDF 5 需要先查 route，还会引出苹果的 notify-ack |
| 设备批准 | 只在 SL1 且尚未批准时自动批准 | 不批准的话，`DRIVER_READY` 之后 SL1 下插上的设备会一直等主机批准 |
| 启动时复位端口 | **不做** | 会断开开机时已经接好的设备 |
| EEPROM 写 | 放行 EEPROM 控制寄存器（route、能力偏移 + 4，1 个 dword，switch 空间）；0.1.0 及以前是 8 个 dword，见[第 10 节](#10-审计) | 拦住的话设备 DROM 读不出来，系统信息里没有设备名；Linux 也这样读 DROM |
| 睡眠 | 苹果控制器 `lateSleep` 之后卸载 ICM，`earlyWakeScan` / `wakeScan` 之前重新握手，清空影子 | 让 ICM 在睡眠期间回到"没有驱动"的状态，也就是原来已经调稳的状态 |
| Titan Ridge | 拒绝（Alpine Ridge 白名单） | `DRIVER_READY` 回包结构不同 |
| 钩子装得晚 | 10 s 后还没有扫描经过我们，就自己握手并 rescan（最多 3 次） | 否则 Lilu 的钩子如果晚于苹果第一次扫描，根交换机就永远建不出来 |
| 结构体偏移 | 转译路径上完全不用，只用导出函数 | 结构变化也不受影响；缺符号就整体不启用 |

## 8. 第一次上机前的假设

| # | 假设 | 什么证据能确认 | 如果不成立 |
|---|---|---|---|
| H1 | ICM 收到 `DRIVER_READY` 之前不回应主机的读，这就是 Rx = 0 的原因 | `ICM State = ready`，统计里有 ICM 回包和读回包 | 接收环本身有问题，是另一回事 |
| H2 | ICM 运行在 CM 模式（opmode 3），`ICM_EN` 置位 | IORegistry 里的 `FW Mode`、`FW_STS` | 控制器不归 ICM 管，这个插件就不需要 |
| H3 | 读走真实硬件、写进影子，苹果就能枚举根路由器和端口 | 出现 `IOThunderboltSwitchType3` 和端口子节点；轨迹里没有无休止的轮询 | 逐个寄存器加例外，或调整自动解钉 |
| H4 | 发了 `DRIVER_READY` 之后热插拔和睡眠照常 | 接设备和不接设备反复插拔、睡眠 | 用 `-tbxnoallowall`、`-tbxnoapprove` 二分定位 |
| H5 | 苹果的 PCIe 适配器驱动不会和 ACPI 热插拔打架 | 没有 panic，PCI 设备正常出现和消失 | 在 OpenCore 里屏蔽这些 kext |
| H6 | Lilu 能在苹果第一次扫描之前装好钩子 | 日志顺序 `hooks installed` → `IOThunderboltController` → `[scan] ICM ready` | 依靠兜底 kick |

## 9. 真机测试

每一轮都要开机，做一遍操作（冷启动、热插拔、拔出、睡眠唤醒、接着设备重启），再用 `tools/collect.sh` 收集。

| 轮次 | 构建 | 观察到 | 根因 | 改动 |
|---|---|---|---|---|
| 1 | pre.2 | 内核拒绝加载 kext | `OSBundleCompatibleVersion` 1.0.0 大于 `CFBundleVersion` | 版本号由编译脚本填写，`build.sh` 强制检查这条规则 |
| 2 | pre.2 | 握手成功，建出 `IOThunderboltSwitchType3`，HAL 统计从 8 / 0 变成 14 / 14。**H1 成立** | —（发布的计数是旧快照） | pre.3：定期发布，新增生命周期 `Log` |
| 3 | pre.3 | 苹果写根路由器每次都重试 4 次后失败，没有枚举端口 | 回包里的端口是**应答方的上行端口**（5），不是请求的端口（0）；Linux 也不检查这个字段 | pre.4：地址比较忽略端口，回包对应唯一的在途请求 |
| 4 | pre.4 | 系统信息显示总线、Intel、UID、固件 33.0 和端口；HAL 3332 / 3332，没有错误回包。**H3 成立** | EEPROM 窗口没有检查配置空间（未触发） | pre.5：窗口限定在 switch 空间；逐个写的日志 |
| 5 | pre.5 | 热插拔、拔出都正常，NVMe 盘出现（**插入方面 H4、H5 成立**）；但接着设备时苹果的 `Generation` 一直是 −1，系统信息丢了总线详情；睡眠入口要 11 s | 不明 | pre.6：在扫描计数和苹果睡眠流程上加只记录的钩子 |
| 6 | pre.6 | 找到根因（见下） | ① 苹果在等一个不存在的 PCI 桥；② GO2SX 在 ICM 卸载之前就发了 | pre.7 |
| 7 | pre.7 | `Generation` 再没出现 −1，系统信息列出设备；`lateSleep` 11.1 s → 0.16 s | — | — |
| 8 | pre.7 | 接着设备重启：没有根交换机；Domain UUID 每次开机都不同 | 开机时 ICM 还在枚举；固件没提供 UUID 时苹果随机生成 | pre.8：根交换机重试；推导 Domain UUID |
| 9 | pre.8 | 接着设备重启：重试 2 次后建出根交换机，设备列出；拔出正常 | — | — |
| 10 | 0.1.0 | 开机、重启、热插拔、接着设备重启（同样重试 2 次）、接着设备睡眠唤醒都正常；Domain UUID 多次开机一致 | — | 发布 |
| 11 | 0.2.3 | 第一次在 macOS 26.7.5 上运行：握手、总线、热插入、拔出、不接设备和接着 X5 的睡眠唤醒都正常；ICM 命令失败 0，CRC 错误 0 | — | — |
| 12 | 0.2.3 | 在 26.7.5 上接着设备冷启动：5 次重试里第 4 次才建出根交换机 | 连接管理器自己的读命令仍是每次 50 ms（见 9.5） | 0.2.4：按时间重试 |
| 13 | 0.2.4 | 同样的冷启动：还是第 4 次重试成功，但上限已是 2.4 s；设备以 40 Gb/s 列出；不接设备开机也正常 | — | 发布 |

第 14–21 轮是关于雷雳网桥的，见 [9.6](#96-雷雳网桥第-1421-轮)。

第 1–10 轮在 macOS 15.8.3 上，第 11–21 轮在 macOS 26.7.5 上。0.2.2（只含审计修复）和 0.2.3 是内部构建；0.2.2 没有单独上过机，
它的修复在第 11 轮才第一次经过真机测试。

### 9.1 影子实际拦下了什么（第 5 轮）

打开逐个写的日志后，开机时苹果对根路由器的 13 次写都能看到。多数写入的值和硬件里的一样（掩码 0）。其余几次置了插拔事件延迟位、
一个厂商能力使能位和链路控制器的位；还有一组写往路由器的 IECS 邮箱写了 4 字符命令字、参数和门铃。之后苹果一直轮询命令字，
等固件把它清零；读了 32 次都是自己写的值后，自动解钉把寄存器交还硬件，苹果读到 0，当作命令已完成。命令从未到达硬件，正是设计想要的结果。

### 9.2 `Generation` 卡在 −1（第 5–7 轮）

- 系统信息的雷电报告插件在控制器 `Generation` 为 −1 时会重试 15 s，然后不显示交换机。只要有任何扫描计数没归还，`Generation` 就是 −1。
- 只记录的钩子显示：控制器扫描计数正常归零，但设备上的 `AppleThunderboltPCIUpAdapter` 拿走的一个 *client* 扫描计数要到拔出时才归还。
- 逆向抽出来的 PCIe 适配器驱动：上行适配器的路径建立要等上游所有 PCIe 下行适配器都*已激活*；下行适配器只有找到自己的 PCI 桥后才会激活。
- 主机适配器 6 对应 PCI 设备 1，已激活。主机适配器 7 对应 PCI 设备 4，但这颗单口 JHL6340 的上行桥下面只有设备 0、1、2。
  适配器 7 永远不会激活，上行适配器就一直等下去。
- 修法：苹果读取缺少 PCI 桥的主机下行适配器的类型时，报告为未使用。设备的上行适配器随即找到 ICM 已经建好的隧道，使能适配器，
  约 0.34 s 后归还扫描计数。

### 9.3 睡眠入口要 11 s（第 5–7 轮）

- `AppleThunderboltNHIType3::lateSleep` 一开头就 `signalGo2Sx()`，往 PCIE2TBT 邮箱写 `(2 << 1) | 1`，之后才让总线驱动和
  TBICMBridge 做睡眠相关的通信。
- GO2SX 一发，ICM 就不再应答：116 个请求各重试 4 次，然后 `SAVE_DEVS` / `DRV_UNLOADS` 超时。系统日志是 `lateSleep took 11117 ms`。
- Linux 的顺序正好相反：先卸载 ICM，最后才发 GO2SX。
- 修法：ICM 处于加载状态时先压住苹果的 `signalGo2Sx()`，卸载 ICM 后，在苹果 `waitForOk2Go2Sx()` 之前（或 `lateSleep` 返回时）再发 GO2SX。
  结果：没有不应答的请求，`SAVE_DEVS 0x0 DRV_UNLOADS 0x0`，几毫秒就拿到 GO2SX 的 OK，`lateSleep` 159 ms。

### 9.4 接着设备重启（第 8–9 轮）

- 1.71 s `DRIVER_READY` 成功，苹果对根路由器的 8 次读到 2.42 s 都没有应答，ICM 在 2.49 s 才报告开机时接着的设备：
  它比苹果多忙了 75 ms。之后的 rescan 不会再尝试建根交换机。
- `createRootSwitch()` 只在第一次调用时创建 NHI 端口，失败后保留端口并清掉端口的 busy 状态。所以重试时要先把端口设回 busy，
  调用原函数，再次失败才清 busy，和苹果第一次调用的行为完全一致。
- 修法：最多重试 5 次、间隔约 0.8 s（与 Linux 等待的约 5 s 相当），只在 ICM 活着时重试。
- Domain UUID：`IOThunderboltLocalNode` 从注册表继承 `ThunderboltUUID`，找不到就随机生成。现在没有时由 TBICMBridge 在 NHI 上设一个由本机推导的值。

### 9.5 macOS 26（第 11–13 轮）

macOS 26.7.5 的 IOThunderboltFamily 是 9.3.3，AppleThunderboltNHI 是 7.2.81，版本号与 15.8.3 相同，二进制却不同。对比两者发现：

- `IOThunderboltController::lateSleep()` 变成了 `lateSleep(bool)`。`AppleThunderboltNHI::lateSleepInternal()` 仍在同一处调用它，
  参数固定是 false。不支持新形式的话，核心钩子装不上，插件就不启用。
- 命令的默认超时从每次 100 ms 变成 50 ms，一条命令（共 4 次尝试）从等 400 ms 变成等 200 ms。TBICMBridge 在命令初始化后立即恢复。
- 错误回包的 route 校验更严。不需要改动。
- 插件需要的其他函数名称都没变；发包、收包、CRC、EEPROM 读取、GO2SX 顺序和 PCIe 适配器匹配的逻辑也没有变化。

第 12 轮暴露了超时恢复的一个漏洞。`createResources()` 在 `poweredStart` 之前就创建了连接管理器的读命令，那时还不知道 ICM 在运行，
所以这条命令仍是 50 ms，而读根路由器用的正是它。5 次重试只相当于约 1.2 s，而不是 2.4 s；根交换机在 `DRIVER_READY` 之后 805 ms 才建出来。
改成按时间重试后，macOS 26 的余量与 macOS 15 相同。

### 9.6 雷雳网桥（第 14–21 轮）

另一台电脑是一台 Windows 10 笔记本。这些都是 0.3.0 的测试构建，最后一个就是发布版。

| 轮次 | 现象 | 原因 | 改动 |
|---|---|---|---|
| 14 | 两台电脑互相能找到，但对方每次登录都失败，错误 `0xe00002bc` | NHI 端口的最大 HopID 是 0：DROM 把适配器 5 标为停用，苹果从不读取它 | 上限取自 NHI 的环数 |
| 15 | 对方已经接受，我们自己的登录却一直完不成 | 同一个原因让苹果把 NHI 当成端口 0，那里什么也没有 | 填上路由器自己使用的编号 |
| 16 | 正好是这些请求在苹果那边超时 | 苹果会核对应答里的端口，而现在写的是 5 | 应答里换回端口 0 |
| 17 | 网络通了，但发给 PC 只有 75 MB/s | 发送环的端到端流量控制每秒只放行约 2 万帧 | 发送时关掉 |
| 18 | 发给 PC 11 Gb/s；重插、睡眠、冷启动和 X5 都正常 | — | — |
| 19 | 对苹果寄存器读取的猜测没有带来提升；重启后网络接不通 | 固件只在关机再开机后标记旧连接，重启后不标记 | 开机时不管有没有标记都重置通道 |
| 20 | 重启正常；四处省略在传输中实时开关对比：11.9 → 15.3 Gb/s | 全部提升来自其中两处 | 只保留这两处 |
| 21 | 发布版：重启、重插、睡眠后都能接通，X5 速度和校验正常 | — | 发布 |

查发送速度的上限走了好几次弯路，所以把步骤列出来：

- 先后怀疑过 PC 太慢、`curl` 和丢包。丢包减少到十三分之一，速度只变了 4%。
- 不限速的 UDP 不等对方。发送队列一直是满的，Mac 只送出 11.8 Gb/s，所以瓶颈在这一边。
- 8100 和 8300 字节的包分别要两帧和三帧，速度差了四分之一：开销是按帧算的。
- 苹果的跟踪点（`tools/ringtrace.py`）显示发送环几乎是空的：控制器在等 CPU。
- CPU 具体在忙什么，当时靠猜，猜错了（第 19 轮）。内核采样（`tools/cpuprofile.py`）立刻给出答案：复制数据 26%，队列上锁 17%，
  查找 IOMMU 映射器 12%，重建 DMA 对象 12%。
- "记住没有映射器"在采样里看起来同样值得做，实测却没有提升，所以没有放进发布版。（那次测量无效，见 9.7。）

### 9.7 另一个方向（0.3.1 和 0.3.2）

对网桥代码的一次独立审查带来了 0.3.1：6 处修复，都是少见的时机，例如正要重置通道时拔了线。清单见[更新日志](../CHANGELOG.zh-CN.md)。

在这之前，对方一直是 Windows，Mac 接收最快 8.25 Gb/s。同一台笔记本换成 Ubuntu 后，发给 0.3.1 有 12.4 Gb/s：瓶颈在 Windows，不在 Mac。
接着对接收方向做内核采样：

- 苹果的接收线程有 85% 的时间在忙，其中重建 DMA 对象占 22%，查找 IOMMU 占 16%；没有 IOMMU 时这两件事都是白做的。
- 但接收环几乎每一帧之后都是空的，在那次记录里是对方或线路决定了速度。所以采样预示的是省 CPU，不是更快。

查找 IOMMU 在做 0.3.0 时试过，当时认为没有用。那次挂钩的是 `IOThunderboltController::copyMapper()`，而收发两个队列从不调用它，
它们各有自己的 `copyMapper()`。挂对地方之后，它让 Mac 送出的速度多了 1.4 Gb/s。

然后一边传数据，一边逐项关掉（对着 Ubuntu，每项 3 秒，两轮）：

| | 发送，UDP 不限速 | 接收，1 条 TCP 连接 | 接收时内核占用的 CPU（以一个核心为 100%） |
|---|---|---|---|
| 全开 | 14.7 Gb/s | 12.1 Gb/s | 99% |
| 不含 1，发送的 DMA 对象 | 13.6 Gb/s | — | — |
| 不含 2，空队列的锁 | 13.5 Gb/s | — | — |
| 不含 4，接收的 DMA 对象 | — | 12.4 Gb/s | 117% |
| 不含 8，查找 IOMMU | 13.3 Gb/s | 12.0 Gb/s | 116% |
| 全关，苹果的做法 | 10.9 Gb/s | 11.8 Gb/s | 141% |

和预计的一样，接收没有变快，11.8 到 12.4 Gb/s 之间的差别是误差。换成 TCP，发送的提升在单条连接时缩小到 7%，4 条连接时淹没在误差里。

### 9.8 第二条通道（0.4.0）

对方换成 Linux 电脑后，出现了一个 Windows 从没引起过的故障：下一个插上的设备（三星 X5）只走第二条通道，还反复掉线。从内部构建 0.3.3 到 0.3.11，才把它解决。

**试过什么。** 不是接触不良，也和插头的正反无关。告诉固件另一个 HopID，故障照旧。0.3.6 可以省掉或改变连接过程中的个别步骤，
并保存路由器的全部寄存器用来对比，做了九轮，没有找到原因。能确定的是：要批准过网络路径才会出现；等 160 s 没有用；接口空着重启 Mac 有用。
芯片为什么会这样，到现在也不知道。

**从重启到断电。** 对比寄存器没有结果，出路来自换一个问题。Radahn93 问：能不能只在 Mac 这一端解决，给控制器断电，由插件补上 NUC 缺少的 ACPI 方法
`RTPC`，让苹果的驱动先自己停下来？写代码之前，先用接口空着的重启做对照，证明芯片需要的只是重新启动一次。反汇编表明，苹果的驱动本来就会放开这颗芯片：
停好之后，它们会主动调用 `RTPC(0)`，意思是"我用完了，可以断电"。Mac 上有这个方法，NUC 没有。

| 构建 | 试了什么 | 结果 |
|---|---|---|
| 0.3.7 | 把所有驱动带到那一步再恢复，不断电 | 整棵 PCI 树能睡下也能恢复，故障还在 |
| 0.3.8 | 同上，中间断电 3 s | 芯片重新启动，**故障消失，2 次中的 2 次** |
| 0.3.9 | 对方电脑拔掉后自动做 | 符合预期，途中睡眠、重启、插入设备也都正常；查出一个错误，见下 |
| 0.3.10 | 等控制器真正睡下 | 在同样的情况下验证，错误消失 |
| 0.3.11 | 用过 USB 或显示器的，等拔掉后再重置 | 接过 USB 硬盘后正常；作为 0.4.0 发布 |

**两个只有真机才暴露的错误：**

- 0.3.8 的第一个构建有一项固件设置读不出来。苹果的 `evaluateObject()` 拒绝超过四个字符的名字，而测试里模拟的内核没有拒绝。现在插件直接调用 ACPICA，模拟的内核也同样拒绝。
- Ubuntu 连着线重启之后，苹果的空闲计时器到点时，控制器会被唤醒一次，第二次才真正睡下。0.3.9 在第二次没有卸载 ICM，仍然断了电，接口从此没有反应，直到重启 Mac。
  现在必须为这一次睡眠卸载过 ICM，否则不断电。

**还剩什么。** 对方电脑连着线重启后，会带着同样的故障连回来（Ubuntu），或者不再登录（Windows）。插着线时主板自己给芯片供电，Mac 这边断不了电，只能拔线。

### 9.9 少等一会儿，以及反过来的方向（0.4.2）

**23 s 花在哪里。** 5 s 确认接口空着，10 s 是苹果的空闲计时器，3 s 断电，3 s 等芯片固件启动，约 1.5 s 恢复驱动。第一项和第四项省不掉。
苹果计时器的时长原来是一个字段，每次启动时重新读取，所以可以只在一轮里改短，用完改回。

| 空闲计时器 / 断电 | 拔掉后接口可用 | 芯片重新启动 |
|---|---|---|
| 10 s / 3 s | 22.5 s | 是 |
| 2 s / 3 s | 17.2 s | 是 |
| 2 s / 1 s | 14.9 到 15.3 s | 是，接过电脑后的 5 次都是 |

第二行原来估计是 14.6 s。但芯片在拔掉后 7.2 s 收到断电指令，到 10.0 s 才真正没电；另一轮因为插过 USB 硬盘，开始得晚，就马上断电了。
以前每一轮的指令都在 15 s 之后发出，所以没有人注意到。
用这个办法，约 15 s 就是下限。

**途中发现的故障。** 最后一项测试里，Ubuntu 紧接在 X5 之后插上，连不到 Mac。从它的计数看，它收得到 Mac 发的，而 Mac 什么都没收到。重置之后再接就通，
X5 之后直接接就不通，重做一次还是这样。这就是 9.8 的故障反过来，同样的重置可以治好。需要它的人很少，而打开之后每次拔掉设备都要等，所以 Radahn93 决定默认关闭。
Radahn93 还提出过插上之后认出 Linux 再决定：约 3 s 就能认出来，但插着线时已经断不了电。

## 10. 审计

**第一轮审计（pre.9）**：逐行重读每个源文件。没有发现会崩溃或让写漏到硬件的问题，修了 7 处（迟到的 ICM 回包与已超时的载体竞争、
ICM 没有应答时仍重试、影子时间戳残留、不必要的定时器、静默失败的路径）。诊断默认关闭，普通用户只得到计数和生命周期日志。

**第二轮审计（0.1.0）**：在反编译器里逐个对照苹果的二进制核对钩子。

- 所有包装函数的返回类型都与苹果的函数一致（例如 `NHIType3::lateSleep` 是 `void`，`checkPacketUnderSizeLimit` 返回 bool，
  `signalGo2Sx` 返回 0）。有一个包装（`IOThunderboltEEPROM::setCapabilityOffset`）返回了值，而苹果的是 `void`；无害，但已改正。
- `IOThunderboltPort::setBusyState` 只有基类实现，按符号调用是对的。
- 根交换机重试原来按偏移读 connection manager 的两个字段；改为苹果导出的 `getNHIPort()` / `getRootSwitch()` 加类型检查，
  在别的 macOS 版本上结构变了，也不会把垃圾指针交给苹果。
- 隐私：Domain UUID 原来是 system-id 与源码里公开的常量做异或，可以反推。现在是 SHA-1 名字型 UUID（版本 5 格式），SHA-1 在
  kext 内实现，不新增内核符号，并用 16 组参考向量核对过。所有用户都能读的 IORegistry 日志里去掉了内核指针。
- 并发：有一条探测路径没有拿锁，现在与握手共用一把锁。
- 退路：插件不再在安全模式下启动。

**第三轮审计（0.1.0 之后，0.2.4 修复）**：对照苹果的二进制和 Linux，重新审查了一遍代码。

- **有写漏到硬件。** EEPROM 窗口覆盖了 8 个寄存器，而苹果的 EEPROM 代码只会写其中一个（能力偏移 + 4）。旁边的能力偏移 + 1 是插拔事件掩码，
  `enablePlugEvents()` 会写它。在两组不接设备的记录里，一次睡眠唤醒让 `Writes Passed` 从 1906 变成 1908：睡眠前关闭，唤醒后打开。
  放行的写只计数、不记日志，所以一直没人发现。Linux 在 ICM 模式下不碰这个寄存器。
- **热插拔并不依赖这次漏写。** 有一份记录里没有任何写到达硬件，拔出事件照样到了，因为插拔是 ICM 自己发现的。修复之后，热插入和拔出在第 11 轮得到真机确认。
- 另有 6 处：窗口在设备拔出后仍开着、回包不校验 CRC、短暂状态被永久记住、没核对命令码就接受 ICM 回包、关机后任务仍在运行、
  睡眠遇上握手时可能卡死。
- 这些发现都写成了 `tests/` 里的检查。同一套 37 项，0.1.0 通过 13 项（都是描述原有行为的），修复后全部通过；适配 macOS 26 时又加了 8 项。

## 11. 结果怎样核实

- **计数必须对得上。** 每一轮都把 TBICMBridge 的收发计数和 HAL 自己的统计对照（例如 3332 / 3332）。
- **看苹果自己的状态。** 注册表里的 `IOThunderboltSwitch` 对象、`Generation`、系统信息的输出、系统日志里的 `lateSleep took … ms`。
- **符号。** 每次编译都列出外部符号，逐个与内核、Lilu、IOPCIFamily 的导出比对。0.1.0 用到的 338 个外部符号与真机测过的 pre.8 完全相同；0.2.4 多了两个（`IOLockTryLock`、`version_major`），0.3.0 又多了一个（`memcmp`），0.3.2 没有增加，0.4.0 多了十四个，0.4.2 没有增加。
- **可重复编译。** 同一份源码编译两次，只差链接器生成的 `LC_UUID`。
- **版本号规则。** `OSBundleCompatibleVersion` 大于 `CFBundleVersion` 时 `build.sh` 直接失败，第一个测试版就是因为这个没能加载。

## 12. 经验

- 雷电回包里的端口字段是应答方的端口，不能拿来和请求比对。
- 每个被吞掉的写必须恰好完成一次，不管之后迟到的是什么。
- 苹果的驱动默认运行在 Mac 硬件上：每个 PCIe 下行适配器都有一个 PCI 桥，操作系统就是连接管理器，GO2SX 是睡眠的第一步。
  每一条假设都要先在二进制里找到，再在最窄的地方满足它。
- release 版的代码路径和调试版不同：`fakePlugEvent` 会 panic。
- 打包（Info.plist）要和代码一样仔细审查。
- 即使某个版本的偏移已经核实，也优先用导出的访问函数。
- 由硬件标识推导、又展示给用户的东西，必须不可反推。
- 放行了什么也要记日志，不能只记拦下了什么：只计数的例外会把自己的错误藏起来。
- 版本号相同不代表二进制相同。每个 macOS 版本都要重新比对代码。
- 先量清时间花在哪里再动手，每一处改动都单独测量。
- "没有效果"也可能是改动根本没有运行。先看挂钩被用了多少次，再相信测量结果。
- 在苹果自己的硬件上从不运行的代码，就是没测过的代码："没有 IOMMU"就是这样一种情况。
- 模拟环境只和写它的人一样严格。真机拒绝了测试放行的东西，就把模拟环境也改正。
- 找不到原因时，先问什么能让故障消失，再问能不能用更小的代价做到。

## 13. 尚未解决的问题

- Titan Ridge 等其他控制器：`DRIVER_READY` 结构不同。
- 安全级别 SL2 / SL3（基于密钥的批准）没有实现。
- dock 和菊花链："隐藏适配器"目前只处理主机路由器。
- 雷雳网桥只对着一台笔记本测过（Windows 和 Ubuntu）。还没测：另一台 Mac、同时接两台电脑、持续几小时的传输，以及固件能否在两台电脑之间合并双通道。
- 接过 Linux 电脑后芯片为什么只用第二条通道（9.8），雷电设备之后为什么收不到 Linux 电脑的数据（9.9），以及别的主板能不能给它断电。
- 发送没有流量控制，向较慢的对方同时开多条连接时，个别连接可能停住。
- 苹果通过路由器 IECS 邮箱发的命令被影子拦下，没有送到硬件；目前没有观察到副作用，如果以后出现 USB-C 供电方面的异常，要从这里查。
- 苹果只置一个使能位、而寄存器里其余都是只读状态位时，这些位会被钉住，直到自动解钉（每次插入设备约 0.3 s）；按寄存器给出只读掩码可以避免。

## 附录：关键地址

macOS 15.8.3（24H241）中未加 slide 的地址，仅供对照。

| 符号 | 地址 |
|---|---|
| IOThunderboltControlPath::checkPacketUnderSizeLimit | 0xffffff8002a4c0f2 |
| IOThunderboltControlPath::rxCommandCallback | 0xffffff8002a4a000 |
| IOThunderboltControlPath::completeCommand | 0xffffff8002a4a3b6 |
| IOThunderboltControlPath::submitRequestQueueWorkToTransmitter | 0xffffff8002a496e2 |
| IOThunderboltControlPath::submitResponseQueueWorkToTransmitter | 0xffffff8002a4997c |
| IOThunderboltControlPath::fakePlugEvent（release 版会 panic） | 0xffffff8002a4bcdc |
| IOThunderboltConnectionManager::scan / rescan / wakeScan / earlyWakeScan | 0x…a456fe / a45d96 / a453ba / a44d4c |
| IOThunderboltConnectionManager::createRootSwitch | 0xffffff8002a468ce |
| IOThunderboltConnectionManager::startRescan | 0xffffff8002a45a96 |
| IOThunderboltController::poweredStart / lateSleep / systemWillShutdown | 0x…a294e6 / a2ca5c / a2e3c8 |
| IOThunderboltController::createSwitchForDeviceHeader | 0xffffff8002a2f990 |
| IOThunderboltConfigReadCommand::prepareForExecution | 0xffffff8002a4cb78 |
| IOThunderboltConfigWriteCommand::prepareForExecution / processResponse | 0x…a5082c / a50b40 |
| IOThunderboltSwitch::listenerCallback / processPlugEvent | 0x…a77c4e / a78332 |
| IOThunderboltEEPROM::setRouteString / setCapabilityOffset | 0x…af796c / af781e |
