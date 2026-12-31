# 更新日志 — The Lands Between（交界地）

[English](CHANGELOG.md) | 简体中文

本项目的重要改动都记在这里，版本号即 TBICMBridge kext 的版本号。格式参照 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号遵循
[语义化版本](https://semver.org/lang/zh-CN/)。

`0.1.0` 是第一个正式版。之前的版本统一记为 `0.1.0-pre.N` 预览版：它们是在测试机上开发时的内部测试构建，
没有作为下载发布过。0.2.2 和 0.2.3 也是内部构建，改动并入 0.2.4；0.3.1 同样，并入 0.3.2。每一步的思路和依据见 [docs/DEVELOPMENT.zh-CN.md](docs/DEVELOPMENT.zh-CN.md)。

## 未发布

kext 本身没有改动。

### 新增
- [docs/METHOD.zh-CN.md](docs/METHOD.zh-CN.md)：本项目的研究方法，写成一份指南，供大家在别的硬件上做出自己的 kext。
- [`examples/MyWatch`](examples/MyWatch/MyWatch.cpp)：一个只观察、不改动的小 kext，作为起点。能编译，还没有在真机上启动过。

### 修复
- `tools/kcextract.py` 处理 macOS 26 的 IOThunderboltFamily 时会报错退出，因为它的文件头里放不下另外两个段。现在文件头移到代码前面，
  地址不变；macOS 15.8.3 的输出和以前相同。

## 0.3.2 — 2026-12-30

发送更快，接收更省 CPU，并修复一次独立审查在网桥代码里发现的问题。改动都只与 `-tbxbridge` 有关。包含内部构建 0.3.1。

### 新增
- 在没有 IOMMU 的机器上，每帧再省掉两步（仅 macOS 26）：重建接收缓冲的 DMA 对象，以及收发两个方向到注册表里查找 IOMMU。
  对着 Ubuntu 实时对比：

  | | 苹果的做法 | 0.3.1 的发送方式 | 0.3.2 |
  |---|---|---|---|
  | 发送，UDP 不限速 | 10.9 Gb/s | 13.3 Gb/s | 14.7 Gb/s |
  | 发送，1 条 TCP 连接 | — | 12.9 Gb/s | 13.8 Gb/s |
  | 发送，4 条 TCP 连接 | — | 13.4 Gb/s | 13.6 Gb/s |
  | 接收，1 条 TCP 连接 | 11.8 Gb/s | — | 12.1 Gb/s |
  | 接收时内核占用的 CPU（以一个核心为 100%） | 141% | — | 99% |

  完整数据见 [README](README.zh-CN.md#速度)。
- `tbxfast=` 增加两位（4 和 8），默认值现在是 15。
- IORegistry 计数 `Bridge Fast RX Binds`、`Bridge Fast TX Mapper`、`Bridge Fast RX Mapper`。
- `tests/` 新增 20 项检查，共 191 项。

### 修复（0.3.1）
- 开机时报告的电脑，如果在通道重置之前就拔走了，重置的标记会留着，可能用在后来插上的设备上。现在对方一离开就取消，真正关通道之前再核对一次。
- 通道关掉后打不开时，原连接仍被使用。现在不再使用，5 s 后让固件重新报告一次。
- 拆除旧路径分两步，中间可能批准了新路径，随后被第二步拆掉。
- 同一台电脑换了接口后，旧接口迟到的断开消息会把新接口的连接拆掉。
- ICM 没有掌控时，加了 `-tbxbridge` 也会关掉端到端流量控制。
- 太短、没有指明是谁的断开消息，可能清掉所有对方。现在忽略。

### 测试
- 在 macOS 26.7.5 真机上，加 `-tbxbridge`，用一台装 Ubuntu 的笔记本和三星 X5 测过（X5 速度不变，校验一致）。对着 Windows 的测试没有重做。
  没有在 macOS 15 真机上运行过；新省掉的两步所涉及的函数在那里不存在，所以不启用。详情见 [README](README.zh-CN.md#当前状态)。

## 0.3.0 — 2026-12-28

与另一台电脑的雷雳网桥，实验功能，默认关闭。不加新的启动参数 `-tbxbridge` 时，设计上与 0.2.4 行为相同。

### 新增
- `-tbxbridge`：ICM 掌控时也能用 macOS 自带的雷雳网桥。插件用 ICM 的事件回答苹果对另一台电脑的查找，在本机的两个 UUID 之间转换，
  用苹果选定的路径号发送 `APPROVE_XDOMAIN`，并通过 ICM 邮箱拆除路径。对着一台 Windows 10 电脑测过。
- 开机时已经接着另一台电脑的，把通道关开一次，让双方重新登录；唤醒时只在固件报告它自己建过连接时才这样做。`-tbxnoretrain` 可关闭。
- 发送更快。苹果只用一个线程发送，在没有 IOMMU 的机器上，它每帧做的两件事是白做的：重建这一帧的 DMA 对象，以及给 16 个队列逐个上锁，
  而其中只有一个在用。省掉之后，Mac 实际送出的速度从 12.3 提高到 15.3 Gb/s（`tbxfast=0` 恢复苹果的做法）。
- `tools/bridge-mtu.sh`（每次开机设置大包）、`tools/peer.py`、`tools/speed.py`，以及三个分析工具，用于苹果的跟踪点和内核采样。
- `tests/` 新增 126 项检查，共 171 项。

### 改动
- 网络的发送环关掉端到端流量控制（`-tbxtxe2e` 可保留）。开着时只有约 75 MB/s 能到达 PC。代价是对方来不及收时会丢包。

### 测试
- 在 macOS 26.7.5 真机上，用一台 Windows 10 电脑和三星 X5 测过，都加了 `-tbxbridge`。没有在 macOS 15 真机上运行过。
  详情和实测数据见 [README](README.zh-CN.md#雷雳网桥实验)。

## 0.2.4 — 2026-12-23

支持 macOS 26，并修复第三轮对照苹果二进制的审计中发现的问题。

### 新增
- 支持 macOS 26 Tahoe（Darwin 25），对照 26.7.5（25G450）核对：
  - `IOThunderboltController::lateSleep()` 变成了 `lateSleep(bool)`，按系统里存在的形式挂钩。
  - 控制命令的默认超时从每次 100 ms 降到 50 ms。ICM 掌控期间恢复成 100 ms；苹果单独指定的超时不动。
- `tests/`：45 项用户态检查，覆盖转译和 ICM 代码。
- `tools/check26.py`：对照内核集合核对插件需要的符号。
- IORegistry 计数 `RX CRC Errors`、`Command Timeouts Restored`；ICM 状态 `unusable`（ICM 在掌控，但暂时不能用，写仍进影子）。

### 改动
- 建根交换机改为按时间重试，不再固定 5 次：至少 5 次，直到满 2.4 s，最多 16 次。在 macOS 15 上仍是 5 次。

### 修复
- **苹果对插拔事件寄存器的写到达了硬件。** EEPROM 窗口放行了 8 个寄存器，而 `enablePlugEvents()` 正好会写其中一个（能力偏移 + 1）。
  测试机上每次睡眠唤醒会漏过两次写，没有发现由此引起的故障。现在只放行 EEPROM 控制寄存器（能力偏移 + 4，1 个 dword）。
- 设备拔出后和睡眠期间，EEPROM 窗口仍然开着。现在这两种情况都会关闭；苹果的 EEPROM 对象换到别的 route 时也会关闭。
- CRC 错误的读回包和错误回包会被采用，叠加影子时还可能给它补上正确的 CRC。现在原样交给苹果，由苹果拒收并重试。
- 短暂的状态会被记住到下次开机：NHI 读到全 1、NVM 认证超时、`ICM_EN` 未置位。现在下次扫描时重新读取；本次开机只要见过 ICM 在运行，
  就不会再让苹果的写直通硬件。
- 对上一条 ICM 命令的迟到回包，可能把当前命令完成掉。现在先核对命令码再接受。
- 睡眠或关机前排队的任务，之后仍可能发 ICM 命令。
- 握手进行中进入睡眠时可能卡死。现在最多等 0.6 s。

### 测试
- 只在 macOS 26.7.5 真机上测过；0.2.4 没有在 macOS 15 真机上运行过。详见 [README](README.zh-CN.md#当前状态)。

## 0.1.0 — 2026-12-17

第一个正式版。

### 功能
- 在苹果 IOThunderboltFamily（软件连接管理器）和 Alpine Ridge 上的 Intel ICM 固件之间做转译：读交给硬件，
  写记进影子，Reset / CM override / Prepare-to-sleep 在本地完成，ICM 的设备事件触发苹果的 rescan。
- 在苹果第一次扫描之前完成 ICM 握手（`DRIVER_READY`）；SL1 下自动批准设备。
- 睡眠和关机前卸载 ICM（`SAVE_DEVS` + `DRV_UNLOADS`）；苹果的 GO2SX 等 ICM 卸载完再发。
- 没有 PCI 桥的主机 PCIe 下行适配器报告为未启用。
- 开机时接着设备、ICM 还在枚举时，自动重试建根交换机。
- 固件没有提供时，由本机推导一个固定的雷电 Domain UUID。
- 在 IORegistry 发布状态、计数和生命周期日志；可选诊断（`-tbxdiag`）。

### 相对 0.1.0-pre.9 的改动
- 根交换机重试改用苹果的 `IOThunderboltConnectionManager::getNHIPort()` / `getRootSwitch()` 访问函数，
  并检查对象类型，不再读固定的字段偏移。所需符号缺任何一个就不重试。
- `IOThunderboltEEPROM::setCapabilityOffset` 的包装改为 `void`，与苹果的函数一致。
- 安全模式下不再启动，开机按住 Shift 就能绕开插件。
- 诊断关闭时每 5 s 发布一次状态（`-tbxdiag` 时 1 s）。

### 相对 0.1.0-pre.9 的修复
- `probeIcm()` 与 ICM 握手使用同一把锁。
- 诊断用的隧道日志从正确的偏移读取 client 扫描计数（只影响 `-tbxdiag`）。

### 相对 0.1.0-pre.9 的安全改进
- Domain UUID 改为 system-id 的 SHA-1 名字型 UUID（版本 5 格式）。之前的异或推导可以反推出 SMBIOS 系统 UUID。
  用过预览版的机器上，Domain UUID 会变一次。
- 发布的日志里不再有内核指针；内核 slide 只在 `-tbxdiag` 时发布。

## 0.1.0-pre.9 — 2026-12-16

### 改动
- 诊断默认关闭，`-tbxdiag` 打开（旧的 `-tbxnodiag` 仍可用）。
- 包轨迹只在 `-tbxdiag` 或 `-tbxdbg` 时记录和发布；逐个写的日志只在诊断打开时记录。

### 修复
- 苹果的同步提交超时之后，迟到的 ICM 回包可能把载体命令再完成一次。现在回包用原子操作认领载体。
- 只有 ICM 活着（`DRIVER_READY` 有应答）时才重试建根交换机，ICM 已卸载或没有应答时不重试。
- 影子表项被复用或重写时清零读时间戳，自动解钉的计数不再被旧值带偏。
- 纯监视模式（`tbxmode=0`）下睡眠后不再布置兜底定时器。
- `poweredStart` 时 NHI 映射不可用会记一行日志，不再静默忽略。

## 0.1.0-pre.8 — 2026-12-16

### 新增
- 开机时接着设备、ICM 还在枚举时，`createRootSwitch()` 最多重试 5 次，间隔约 0.8 s。
- 没有 `ThunderboltUUID` 属性时，由本机推导固定的 Domain UUID（`-tbxnouuid` 关闭）。

## 0.1.0-pre.7 — 2026-12-15

### 新增
- 没有 PCI 桥的主机 PCIe 下行适配器（单口 JHL6340 上的适配器 7）报告为未启用，苹果的 PCIe 上行适配器不再一直等它
  （`tbxhide=` 可手动指定）。
- GO2SX 等 ICM 卸载完再发（`-tbxnodefer` 恢复苹果原来的顺序）。

### 修复
- 接着设备时苹果的 `Generation` 卡在 -1；现在系统信息能列出设备。
- 睡眠入口：`lateSleep` 从 11.1 s 降到 0.16 s。

## 0.1.0-pre.6 — 2026-12-15

### 新增
- 在苹果扫描计数和 NHI / HAL 睡眠流程上加只记录的钩子。
- 睡眠 mailbox 命令前后记录 `FW_STS` / `INMAIL` / `OUTMAIL` 原始值。

### 改动
- 自动解钉只统计间隔 2 s 以内的连续读。
- 生命周期日志扩到 256 行。

## 0.1.0-pre.5 — 2026-12-15

### 修复
- EEPROM 放行窗口限定在 switch 配置空间。

### 改动
- 包轨迹扩到 1024 条；EEPROM 位操作只计数，不进轨迹。
- 每个被影子化的写都记录硬件原值、苹果写的值和掩码。

## 0.1.0-pre.4 — 2026-12-15

### 修复
- 写回包认不出来：回包里的 port 是应答方的上行端口，不是请求的端口。地址比较改为忽略 port 字段，并以唯一的在途请求为准。
- 读回包叠加影子时，使用在途读请求的端口。

## 0.1.0-pre.3 — 2026-12-15

### 新增
- IORegistry 状态定期重新发布，新增生命周期日志 `Log`，缓存固件状态寄存器的值。

## 0.1.0-pre.2 — 2026-12-15

### 修复
- `OSBundleCompatibleVersion` 大于 `CFBundleVersion`，内核拒绝加载。`build.sh` 现在会检查这条规则。
- 代码审查修复：初始化只做一次；ICM 不在 CM 模式时也保持转译；异步错误包不再清掉待完成的写；ICM 卸载时不读 MMIO；
  影子表回收墓碑；开机和睡眠后按 ICM 状态重试握手。

## 0.1.0-pre.1 — 2026-12-15

### 新增
- 第一版实现：发送 / 接收咽喉钩子、按位掩码的写影子和自动解钉、EEPROM 放行窗口、借苹果载体命令发送 ICM 命令、
  `DRIVER_READY` 握手、ICM 事件 → rescan、睡眠和关机时卸载 ICM、兜底 kick。
