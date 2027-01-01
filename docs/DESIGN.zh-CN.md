# The Lands Between（交界地）— TBICMBridge 设计文档

[English](DESIGN.md) | 简体中文

0.2.4 版的技术参考：挂了哪些函数，每类包怎样转译，开机、热插拔、睡眠和关机按什么顺序进行。为什么最后是这个样子，见
[DEVELOPMENT.zh-CN.md](DEVELOPMENT.zh-CN.md)。

## 1. 架构

```
苹果 IOThunderboltFamily（软件 CM）                         Intel ICM（固件 CM，真正控制）
        │ prepareForExecution(tx)                                  ▲
        ▼                                                          │
checkPacketUnderSizeLimit ──► TBICMBridge TX ──► NHI ring 0 ───────┘
        ▲                       │ 读             原样放行
        │                       │ 写             改写成同地址的读，记下 pending
        │                       │ Reset / Override / PrepSleep   改写成 route 0 的 1-dword 读
        │                       │ ICM 载体       改写成 ICM_CMD（PDF 11）
rxCommandCallback ◄── TBICMBridge RX ◄── NHI ring 0 ◄─────────────┘
                                │ 命中 pending 的读回包：算影子掩码 → completeCommand(write, 0) → 吞掉
                                │ 其他读回包：叠加影子，重算 CRC → 交给苹果
                                │ ICM_RESP（12）：完成载体
                                │ ICM_EVENT（10）：进队列 → 工作线程 → startRescan()
```

苹果的请求队列一次只放出一个请求。TBICMBridge 跟踪这唯一的在途请求，每个回包都和它比对。

## 2. 挂钩

Lilu 报告 kext 加载后，所有函数按符号名解析。核心钩子有一个装不上，插件就保持不启用。

| kext | 函数 | 类别 | 作用 |
|---|---|---|---|
| IOThunderboltFamily | `IOThunderboltControlPath::checkPacketUnderSizeLimit` | 核心 | 发送咽喉：改写帧 |
| IOThunderboltFamily | `IOThunderboltControlPath::rxCommandCallback` | 核心 | 接收咽喉：叠加影子、完成命令、吞包 |
| IOThunderboltFamily | `IOThunderboltConnectionManager::scan / rescan / wakeScan / earlyWakeScan` | 核心 | 确保苹果扫描前已完成 ICM 握手 |
| IOThunderboltFamily | `IOThunderboltController::poweredStart` | 核心 | 映射 NHI，探测 ICM |
| IOThunderboltFamily | `IOThunderboltController::lateSleep()`，macOS 26 上是 `lateSleep(bool)` | 核心 | 苹果控制器的睡眠流量结束后卸载 ICM |
| IOThunderboltFamily | `IOThunderboltController::systemWillShutdown` | 可选 | 关机、重启前发 `DRV_UNLOADS` |
| IOThunderboltFamily | `IOThunderboltEEPROM::setRouteString / setCapabilityOffset` | 可选 | 记录 DROM 位操作窗口 |
| IOThunderboltFamily | `IOThunderboltConnectionManager::createRootSwitch` | 可选 | ICM 还在枚举时重试 |
| IOThunderboltFamily | `IOThunderboltController::start` | 可选 | 提供固定的 Domain UUID |
| IOThunderboltFamily | `IOThunderboltConfigCommand::initWithController` | 可选 | 在 macOS 26 上保持 100 ms 的命令超时 |
| AppleThunderboltNHI | `AppleThunderboltNHIType3::lateSleep / signalGo2Sx / waitForOk2Go2Sx` | 全装或全不装 | ICM 卸载前压住 GO2SX |
| IOThunderboltFamily | `IOThunderboltPath::activateSynchronous / deactivateSynchronous` | 仅 `-tbxbridge` | 得到网络路径，交给 ICM |
| IOThunderboltFamily | `IOThunderboltTransmitQueue::enableE2EFlowControl` | 仅 `-tbxbridge` | 发送时不用端到端流量控制 |
| IOThunderboltFamily | `IOThunderboltTransmitCommand::bindToMapper`、`IOThunderboltReceiveCommand::bindToMapper`、`IOThunderboltTransmitQueue::copyMapper`、`IOThunderboltReceiveQueue::copyMapper`（都仅 macOS 26）、`IOThunderboltCommandQueue::dequeueCommand` | 仅 `-tbxbridge` | 省掉每帧的无用工作 |
| AppleThunderboltNHI | `AppleThunderboltNHIType3::sleep / enablePower` | 仅 `-tbxrtpc` | 得知苹果何时让控制器睡下，先卸载 ICM（第 12 节） |
| AppleUSBXHCIPCI | `AppleUSBXHCIAR::callAcpiRtpcMethod` | 仅 `-tbxrtpc` | 得知芯片的 USB 部分何时空闲（第 12 节） |
| 两者 | 扫描计数、`Controller::sleep`、NHI / HAL 睡眠各步 | 仅 `-tbxdiag` | 只记录，不改行为 |

只调用、不挂钩的苹果函数包括 `IOThunderboltControlPath::completeCommand`、收发命令的访问函数、`IOThunderboltConfigReadCommand`
的构造和 `submitSynchronous()`、`IOThunderboltConfigCommand::getTimeout()` / `setTimeout()`、
`IOThunderboltConnectionManager::startRescan()`、`getNHIPort()`、`getRootSwitch()` 和
`IOThunderboltPort::setBusyState()`。

## 3. 转译规则

### 读
原样发给硬件。回包回来时，范围内被影子化的 dword 会被覆盖，并重算 CRC。switch 空间的影子一律以 port 0 为键；
port 和 hop 空间的回包只有与在途请求对得上才覆盖（否则计入 `Reads Unattributed`）。

读回包和错误回包先校验 CRC。坏包原样交给苹果（计入 `RX CRC Errors`），由苹果拒收并重试；它既不会完成一次写，也不会因为叠加影子而得到正确的 CRC。
ICM 帧不校验，与 Linux 一致。

### 写
改写成同 route、同空间、同端口、同偏移、同长度的读（最多 60 dword）。读回包命中 pending 的写时：

- `hw` 是硬件当前值，`apple` 是苹果想写的值；
- 影子掩码 `mask = hw ^ apple`，也就是苹果真正改的那些位；
- 之后读到这个 dword 时返回 `(hw & ~mask) | (apple & mask)`：苹果改过的位显示它写的值，其余位跟随硬件；
- 用 `completeCommand(write, 0)` 完成写命令，效果和收到匹配的写回包完全一样，回包被吞掉。

`tbxshadow=1` 改为整个 dword 钉住。pending 2 s 后过期，苹果放弃的写不会误吞之后同地址的读回包。

### 自动解钉
苹果连续 32 次（`tbxunpin`）读到同一个被钉住的值、且相邻两次读间隔不到 2 s，说明它在轮询一个会自清零的命令位或状态位，
这个 dword 交还硬件。

### 例外
- **EEPROM 窗口。** `IOThunderboltEEPROM` 靠位操作一个寄存器来读设备 DROM，也就是能力偏移 + 4 处的 EEPROM 控制寄存器。
  默认只放行 switch 空间里对它的单 dword 写（`tbxwr=1`），与 Linux 在 ICM 模式下一样；否则系统信息里没有设备名。
  旁边的插拔事件掩码（能力偏移 + 1）和其他寄存器一样进影子，Linux 在 ICM 模式下也不碰它。设备断开、进入睡眠、
  苹果的 EEPROM 对象换到别的 route 时，窗口都会关闭；苹果每次读 DROM 前都会重新设置 route 和能力偏移。
- **隐藏主机适配器。** 启动时列出控制器上行桥后面的 PCI 设备。热插拔桥不存在的主机 PCIe 下行适配器（单口 JHL6340 上的适配器 7），
  在苹果读适配器类型时报告为未使用，苹果的 PCIe 上行适配器就不会等它。可用 `tbxhide=` 手动指定。

### 没有硬件效果的命令
Reset、CM override、prepare-to-sleep 改写成 route 0 的 1-dword 读，读回后按成功完成。

### 错误包
只有响应型错误才会清掉在途请求的 pending。异步通知（错误码 0x0c–0x0e 和 ≥ 0x20，即苹果交换机 listener 当作事件处理的那些）照常传递。

### 影子表
4096 项，开放寻址，由自旋锁保护。锁里不分配内存、不睡眠；删除留下墓碑，墓碑超过四分之一时，用预先分配的备用表原地重建。

## 4. ICM 通道与握手

ICM 命令不单独开环。一次性分配一个苹果的 `IOThunderboltConfigReadCommand` 作载体，用 `submitSynchronous()` 发出。发送钩子把帧换成
`ICM_CMD`（PDF 11）；`ICM_RESP`（PDF 12）回来时接收钩子完成载体。回包的命令码必须与当前请求一致，并用原子操作认领载体；
迟到的回包只计为 stray，不会完成错误的命令，也不会重复完成。

握手（照 Linux `icm_ar_*`，在苹果第一次扫描前和每次唤醒后执行）：

1. `FW_STS.ICM_EN` 必须置位；
2. 等 `NVM_AUTH_DONE`；
3. opmode 必须是 CM 模式（3）；
4. mailbox `ALLOW_ALL_DEVS`（`-tbxnoallowall` 跳过）；
5. `ICM_DRIVER_READY`，记录 ROM / RAM 版本和安全级别。

Linux 在这里还会复位两个物理口，TBICMBridge 刻意不做。

只有"不是 Alpine Ridge NHI"是最终结论。其余情况都在下次扫描时重新读取：NHI 读到全 1、`ICM_EN` 未置位、NVM 3 s 内没有完成认证、
opmode 不符（后两种的状态是 `unusable`）。如果见过 ICM 在运行、之后 `ICM_EN` 消失，状态同样是 `unusable`，苹果的写仍进影子。

### 命令超时
macOS 15 给控制命令每次 100 ms，macOS 26 只给 50 ms。加上 3 次重试，一条命令从等 400 ms 变成等 200 ms，而这里的所有行为都是按较长的时间测出来的。
ICM 掌控期间，超时低于 100 ms 的新命令会恢复成 100 ms（计入 `Command Timeouts Restored`）。苹果单独指定的超时在这之后才设置，不受影响。
连接管理器自己的读命令在探测到 ICM 之前就创建了，仍是 50 ms，由第 7 节的重试规则补上。

## 5. 事件

- **设备接入。** SL1 下若设备尚未批准、且 ICM 已就绪，发 `ICM_APPROVE_DEVICE`（`-tbxnoapprove` 跳过）。然后由工作线程在 250 ms 后调 `startRescan()`。
- **设备断开。** 事件一到就关闭该设备及其下游的 EEPROM 窗口，然后清掉所有非根 route 的影子，再 rescan。
- 事件环可存 8 个事件，满了丢最旧的。

## 6. 睡眠、唤醒与关机

1. 苹果控制器的 `lateSleep` 照常发睡眠流量（照常影子化并得到应答）。
2. `AppleThunderboltNHIType3::lateSleep` 调 `signalGo2Sx()`。ICM 处于加载状态时，TBICMBridge 先压住它（`GO2SX Deferred`）。
3. 控制器 `lateSleep` 之后，TBICMBridge 发 mailbox `SAVE_DEVS` 和 `DRV_UNLOADS`，清空影子表、EEPROM 窗口和还没处理的 ICM 事件。ICM 回到"没有驱动"的状态。
   此时苹果持有控制器的门锁，而进行中的握手要拿到这把锁才能结束，所以 TBICMBridge 最多等它 0.6 s，唤醒后再重新握手。
4. 被压住的 GO2SX 在苹果 `waitForOk2Go2Sx()` 之前发出；如果苹果跳过了等待，就在 `lateSleep` 返回时补发。
5. 唤醒时 `earlyWakeScan` / `wakeScan` 发现 ICM 已卸载，先重新握手。
6. 关机、重启时 `systemWillShutdown` 发 `DRV_UNLOADS`。此后不再握手、发 ICM 命令或 rescan。

`-tbxnodefer` 恢复苹果原来的顺序（先 GO2SX）。

## 7. 开机

### 根交换机重试
开机时接着设备，ICM 会应答 `DRIVER_READY`，但还在枚举设备，苹果第一次 `createRootSwitch()` 的读可能没有应答。ICM 活着而这次调用失败时，
TBICMBridge 至少重试 5 次，直到距第一次调用满 2.4 s，最多 16 次。一次调用在 macOS 15 上约 400 ms，在 macOS 26 上约 200 ms；
ICM 约需要 0.8 s。每次重试前，把 NHI 端口（由 `getNHIPort()` 取得，并确认是 `IOThunderboltPort`）设回 busy，和苹果第一次调用一样；
重试仍失败就设回空闲。`getRootSwitch()` 一返回交换机就停止重试。

### Domain UUID
`IOThunderboltLocalNode` 从控制器或其父节点取 `ThunderboltUUID`，取不到时苹果每次开机随机生成。如果没有 `ThunderboltUUID`
（例如 OpenCore `DeviceProperties` 没有注入），TBICMBridge 在苹果查找之前给 NHI 设一个：
`SHA-1(命名空间 || "TBICMBridge Thunderbolt Domain UUID" || system-id)` 的前 16 字节，按版本 5 UUID 设置版本位和变体位。输入取
`/efi/platform` 的 `system-id`，没有就用 `IOPlatformUUID`。每台机器固定，且无法反推出 SMBIOS UUID。`-tbxnouuid` 关闭。

### 兜底 kick
钩子装好 10 s 后（或唤醒 15 s 后）如果还没有扫描经过 TBICMBridge、ICM 也没有就绪，插件自己握手并调 `startRescan()`；每 10 s 重试，最多 3 次。

## 8. 安全措施

- 一律按符号名解析；转译路径不用结构体偏移。0.3.0 唯一的例外是命令队列的链表头（第 11 节）：只有所属函数的机器码吻合时才使用。0.4.0 在加了
  `-tbxrtpc` 时多用两个标志，属于苹果的空闲计时器（第 12 节），0.4.2 再加上这个计时器的时长，条件相同。
- 核心符号缺失、内存分配失败或挂钩失败：记一行日志，保持不启用。
- NHI 不是 Alpine Ridge、ICM 未启用或不在 CM 模式：不握手。只要 `ICM_EN` 置位，或本次开机见过它置位，就保持转译。
  除了 EEPROM 控制寄存器（第 3 节），苹果的写不会到达 ICM 管理的路由器。
- ICM 卸载期间不访问 MMIO；读到全 1 说明控制器已断电，不改变任何状态。
- 影子表、pending 和轨迹由自旋锁保护；mailbox、`IOSleep` 和 `submitSynchronous()` 只在 thread call 或苹果的扫描线程里调用。
- 不发布内核指针。内核 slide 只在 `-tbxdiag` 时发布。
- `-tbxoff` 和安全模式下插件不启动。

## 9. 开机注入链

| 步骤 | 发生在哪里 | 做了什么 |
|---|---|---|
| 1 | OpenCore | 按 `Kernel → Add` 的顺序把 Lilu 和 TBICMBridge 追加进内存中的内核集合；`MinKernel` / `MaxKernel` 限定 Darwin 23–25 |
| 2 | 加载 kext | `OSBundleRequired = Root`，依赖 Lilu，匹配 `IOResources`：在第一轮匹配中加载，排在 Lilu 之后 |
| 3 | `TBICMBridge_kern_start` | Lilu `requestAccess()`、`shouldLoad()`（检查 `-tbxoff`、内核版本、安全模式），登记 IOThunderboltFamily 和 AppleThunderboltNHI；此时还不打补丁 |
| 4 | 控制台启动 | Lilu 关闭登记；再晚的插件会得到 `TooLate` |
| 5 | Lilu 激活 | 按 bundle id 在已加载的内核集合里找到 IOThunderboltFamily 并读取符号；装上自己的 kext 加载监听 |
| 6 | IOThunderboltFamily 加载 | Lilu 核对二进制 UUID 后回调 TBICMBridge：解析符号、挂钩、置 `hooksReady`，这时 kext 还没开始运行 |
| 7 | 兜底一 | 如果 family 比 Lilu 激活还早加载，Lilu 会补处理已加载的 kext |
| 8 | 兜底二 | 第 7 节的兜底 kick |
| 9 | 常驻 | 插件自己的 IOService 一直驻留，被挂钩的代码不会被卸载 |

日志的预期顺序（`log show --last boot --predicate 'eventMessage CONTAINS "TBICMBridge"'`）：
`TBICMBridge starting` → `IOThunderboltFamily loaded` → `hooks installed (Darwin 25, lateSleep(bool))`（macOS 15 上是
`Darwin 24, lateSleep()`）→ `IOThunderboltController found` → `ICM firmware is running` → `[scan] ICM ready`。

## 10. IORegistry 状态

以 `TBICMBridge` 字典发布在 `IOThunderboltController` 上，每 5 s 一次（`-tbxdiag` 时 1 s），握手、ICM 事件、rescan 后立即发布。

| 键 | 含义 |
|---|---|
| `ICM State`、`FW Mode`、`Security Level`、`ICM ROM`、`ICM RAM` | 握手得到的 ICM 状态 |
| `Translating`、`Mode`、`Write Policy`、`Shadow Mode`、`Diagnostics` | 当前配置 |
| `TX by PDF`、`RX by PDF` | 按类型统计的包数 |
| `Writes Shadowed`、`Writes Passed`、`Reads Overlaid`、`Reads Unattributed`、`Requests Swallowed`、`Shadow Auto-Unpinned`、`Shadow Full`、`EEPROM Ops`、`TX Unmapped`、`RX CRC Errors` | 转译计数 |
| `ICM Commands`、`ICM Command Failures`、`ICM Events`、`ICM Stray Responses`、`Approvals`、`Rescans`、`Kicks` | ICM 通道计数 |
| `Hidden Adapters`、`PCI Devices Behind Upstream`、`Adapter Reads Hidden` | 适配器隐藏 |
| `GO2SX Deferred`、`Defer GO2SX` | 睡眠顺序 |
| `Root Switch Retries` | 开机重试 |
| `Command Timeouts Restored` | 恢复成 100 ms 的命令数：macOS 26 上大于 0，macOS 15 上为 0 |
| `Bridge`、`Bridge Peers`、`Bridge Path Up`、`Bridge Fast` | 网桥：是否开启、ICM 报告的电脑数、数据通道是否已批准、`tbxfast` |
| 其余 `Bridge …`（仅 `-tbxbridge`） | 网桥计数：事件、代答、UUID 转换、批准、拆除、通道重置、省掉的绑定和映射器查找 |
| `Auto Cut`、`Auto Cut Why`、`Auto Cuts`、`Chip Needs Cut`（仅 `-tbxrtpc`） | 芯片重置：状态、在等什么、开机以来的次数、是否需要做 |
| `Cut After Device`、`Cut Timer`、`Cut Off Time`（仅 `-tbxrtpc`） | 芯片重置：雷电设备拔掉后是否也做，以及两个时长（ms） |
| `Lanes`（仅 `-tbxbridge`） | 接口两条通道的变化记录 |
| `Log` | 最近 256 行生命周期日志 |
| `Trace` | 最近 1024 个包（仅 `-tbxdiag` / `-tbxdbg`），用 `tools/tbxtrace.py` 解码 |

## 11. 雷雳网桥

只在加了 `-tbxbridge` 时启用，代码在 `tbx_bridge.cpp`，文件开头的注释对下面每一点有更详细的说明。网络由苹果自己的驱动完成：
`IOThunderboltLocalNode` 应答对方，`IOThunderboltXDomainLink` 读取对方的属性，`AppleThunderboltIP` 登录并收发数据，它的端口本来就是
`bridge0` 的成员。ICM 掌控时行不通的地方和处理办法：

| 苹果的预期 | ICM 掌控时 | TBICMBridge |
|---|---|---|
| 对面的路由器属于另一台主机时，读它会得到错误 8（"loop"） | 不确定 ICM 会不会转发这种读 | 只对 ICM 报告的那个 route 代答 |
| 对方应答 UUID 请求 | ICM 的事件里已经有 UUID | 用事件的内容构造应答 |
| 本机只有一个 UUID | 对方认识的可能是 ICM 的 UUID，也可能是苹果的 Domain UUID | 做转换，并跟随对方使用的那一个 |
| 往配置空间写 hop 表就建好数据通道 | 写停在影子里 | 收发两条路径都激活后，用苹果的路径号和环号发送 `APPROVE_XDOMAIN`；拆除用邮箱命令 `DISCONNECT_PA` / `DISCONNECT_PB` |
| NHI 端口知道自己的编号和最大 HopID | NUC8 的 DROM 把适配器 5（即 NHI）标为停用，苹果从不读取它 | 上限取自 NHI 的环数，编号填路由器自己使用的那个 |
| 双方协商合并通道 | 通道归固件管 | 两边的请求都拒绝 |

**早已存在的连接。** 开机时已经接着另一台电脑的，对方可能以为自己还登录着，不再登录。插件在苹果开始工作之前，把那个接口的通道关开一次，
而且只在 ICM 报告接口上直接连着电脑时才做，接着的硬盘不会碰。关机再开机后，固件会标记这种连接（`link_info` 0x0301），重启后则不标记（0x0001），
所以开机时不要求有标记，唤醒时要求。真正关通道之前再核对一次：对方还是同一台，中间没有睡眠过；之后如果有通道打不开，就不使用这个连接。

**线程。** `AppleThunderboltIP` 在控制器的 command gate 里运行，而 ICM 命令也需要它。所以挂钩里只记下路径，50 ms 后由 thread call 批准；
拆除路径只用邮箱，当场完成。

**发送和接收。** 内核采样显示，苹果用一个线程发送，一直占满，每帧 2.5 µs，其中四分之一用于复制数据；用另一个线程接收，12.3 Gb/s 时有 85% 的时间在忙。
通道接通期间省掉下面几步（括号里是 `tbxfast` 的位）：

- `bindToMapper()`（发送是 1，接收是 4）只需把命令和 IOMMU 映射器绑定一次，它用"映射器为空"判断还没绑过。没有 IOMMU 时映射器永远为空，于是每帧都新建一个
  `IODMACommand`。现在已经有的就继续用，和 Mac 上一样。
- （2）一个发送队列由 16 个优先级队列组成，每帧要给它们各上两次锁。现在不上锁就能认出空队列。
- （8）每次绑定之前，队列都到注册表里查找映射器。查不到就记住这个队列没有，直到有路径接通或断开；查到的从不记。

接收方向保留端到端流量控制，避免对方发来的数据超过缓冲。

## 12. 芯片重置

仅 `-tbxrtpc`。`tbx_rtpc.cpp` 负责判断和带动苹果的驱动，`tbx_power.cpp` 负责 NUC8i5BEK 的供电开关。

**为什么需要。** 为一台 Linux 电脑执行过 `APPROVE_XDOMAIN` 之后，芯片会让下一个设备只在第二条通道上训练（ICM 报告 `link 2`）。
等待没有用，只让驱动空闲也没有用，断电才有用。反过来，雷电设备之后接上的 Linux 电脑，Mac 收不到它的数据：两条通道都通，路径已批准，hop 表项看起来也对，
它收得到我们的帧，它发的帧却一个都没有到。Linux 发送用 HopID 8，之前设备的 PCIe 路径用的也是 8；Windows 用 15，不受影响。原因很可能就在这里，但还没有证实。
同样断一次电就好。

**Mac 上的做法。** 用这颗芯片的 Mac 上，苹果的 NHI 驱动和芯片的 USB 控制器驱动在空闲后都会调用 ACPI 方法 `RTPC(0)`，平台随后断电；再次使用前调用 `RTPC(1)`。
NUC 没有这个方法，驱动也就走不到那一步。一轮重置把驱动带到那里，并替平台完成它那一半：

1. 检查所有条件（见下）。让芯片的 USB 端口睡眠，并启动苹果自己的 NHI 空闲计时器，这一轮里从 10 s 缩短到 2 s。
   时长是一个字段，苹果每次启动计时器时都重新读取；唤醒驱动之前先改回原值。
2. 计时器到点、苹果让 NHI 睡眠时，先卸载 ICM，和系统睡眠时一样。
3. 等芯片的所有 PCI 设备都到状态 0，这时 macOS 已经保存了它们的配置。
4. `\_SB.TBFP(0, 1)`：主板断电，约 0.1 s 后根端口的链路断开，但不会早于最后一个设备或电脑拔掉后 10 s：在那之前有别的东西让芯片继续供电。等 1 s。
5. `\_SB.TBFP(1, 1)`：等链路恢复，给固件 3 s 启动，直到芯片重新报出自己的 ID。
6. 这之后才唤醒驱动。macOS 恢复配置，ICM 握手和睡眠唤醒后一样。

**什么时候自动做。** 上次重置之后批准过某台电脑的路径（设了 `debug.tbxcutdevice=1` 时，接过雷电设备也算），并且接口空满 5 s。做一次就够。接口空着时系统睡眠也会让芯片复位，插件从链路控制器的一个寄存器看出来，
就不再重置。

**什么情况会阻止它。** 断电之前逐项检查：

- 接口上有东西：雷电设备、USB 设备、正在使用的显示输出，或者插头寄存器的读数不是空接口的样子。插着线时主板会自己给芯片供电，断电本来也不起作用。
- 没有 `TBFP` 或 `TINI`、固件设置指向别的根端口、供电引脚不是输出，或者读出来不是"开"。
- 苹果空闲计时器的代码和已知的不一样。
- 这一次睡眠没有先卸载 ICM，或者固件没有确认已经保存并卸载。否则固件重新启动后，插件不会再和它握手。
- 系统正要睡眠、重启或关机。已经在做的，先恢复供电和驱动，系统最多等 20 s。

**出错时。** 如果之后从链路控制器的寄存器看出 1 s 太短，就改用 3 s 再做一次。恢复供电后芯片没有应答，就什么都不唤醒：睡着的驱动不会去读一颗没有反应的芯片。一次重置失败，或者连续三轮没有走到断电那一步，自动功能就停用到下次开机。
