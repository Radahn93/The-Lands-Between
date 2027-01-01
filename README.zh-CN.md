# The Lands Between（交界地）

[English](README.md) | 简体中文

[![License: BSD-3-Clause](https://img.shields.io/badge/license-BSD--3--Clause-blue.svg)](LICENSE)
![macOS 14、15 和 26，x86_64](https://img.shields.io/badge/macOS-14%20%2F%2015%20%2F%2026%20x86__64-lightgrey.svg)
![Lilu plugin](https://img.shields.io/badge/Lilu-plugin-orange.svg)
![Status: experimental](https://img.shields.io/badge/status-experimental-yellow.svg)

**The Lands Between（交界地）** 是 **TBICMBridge** 的家。TBICMBridge 是一个 Lilu 插件：让 macOS 自带的雷电驱动跑在
Intel Alpine Ridge 控制器上，同时控制器的固件连接管理器（ICM）继续掌控硬件。

> [!WARNING]
> 实验性的内核扩展，只在一台机器上开发和测试过。它在运行时挂钩苹果的内核代码。试用前请先把能用的 EFI 备份到 U 盘。

**0.4.2 的变化**（[更新日志](CHANGELOG.zh-CN.md)）：

- **等待更短：** 拔掉另一台电脑后约 15 s 接口就能再用，以前约 23 s。
- **给 Linux 用的新开关：** 雷电设备用过之后直接接 Linux 电脑，网络只通一个方向。中间[重置一次](#从雷电设备换到-linux-电脑)就好，默认关闭。

**0.4.0 起：**

- **修复：** 接过 Linux 电脑之后，下一个雷电设备只走一条通道，还可能反复掉线。现在插件会自动[重置芯片](#接过电脑后重置芯片)，不用睡眠，也不用重启。
  需要启动参数 `-tbxrtpc`，目前只适用于 NUC8i5BEK。
- [雷雳网桥](#雷雳网桥)转为正式功能，仍然要加启动参数 `-tbxbridge` 才启用。
- **已知限制：** *对方*电脑重启之前要先拔线，否则网络不会恢复。

## 目录

- [名字的由来](#名字的由来)
- [问题所在](#问题所在)
- [解决思路](#解决思路)
- [方向由人来定](#方向由人来定)
- [研发思路](#研发思路)
- [当前状态](#当前状态)
- [雷雳网桥](#雷雳网桥)
- [接过电脑后重置芯片](#接过电脑后重置芯片)
- [速度](#速度)
- [要求与限制](#要求与限制)
- [安装](#安装)
- [启动参数](#启动参数)
- [诊断](#诊断)
- [从源码编译](#从源码编译)
- [目录结构](#目录结构)
- [参与贡献](#参与贡献)
- [致谢](#致谢)
- [许可](#许可)

## 名字的由来

在《艾尔登法环》（Elden Ring）里，交界地是整个故事展开的主舞台。这个名字正好说明了本项目做的事：它站在两位统治者的交界处。
一边是苹果的 IOThunderboltFamily，它认为自己是连接管理器；另一边是 Intel 的 ICM 固件，真正掌控着硬件。谁也不推翻谁，
TBICMBridge 站在两者之间的交界地上做转译，让双方都继续相信自己说了算。

项目名叫 The Lands Between（交界地）。里面的 kext 保留技术名称 **TBICMBridge**（Thunderbolt ICM Bridge，雷电 ICM 桥），
这样启动参数（`-tbx…`）、IORegistry 键名和 OpenCore 里的条目都保持简短、稳定。

## 问题所在

真 Mac 的雷电控制器不启用固件连接管理，macOS 自己就是连接管理器。多数 PC（Intel NUC、很多台式机主板）上，
Alpine Ridge 开机后由 Intel 的 ICM 固件掌控。macOS 发出第一个控制包后一直收不到回音，系统信息就显示
"雷雳/USB4：未载入驱动程序"。PCIe 设备照样能用，因为隧道是 ICM 建的，但 macOS 看不到总线、端口和设备。

## 解决思路

两边都不替换。ICM 继续做真正的工作（建隧道、管理链路），苹果的 IOThunderboltFamily 继续以为自己是连接管理器。
TBICMBridge 夹在两者之间的控制通道上，**只做转译**：

| 苹果的 IOThunderboltFamily | TBICMBridge 的处理 |
|---|---|
| 读路由器、适配器配置空间 | 原样交给硬件 |
| 写配置空间（路径、跳表、适配器使能、TMU、链路控制器……） | 不让写到达硬件，把苹果改动的位记进影子，苹果读回时看到自己写的值 |
| 发 Reset、CM override、Prepare-to-sleep | 自己按成功完成 |
| 等插拔事件 | 把 ICM 的设备接入、断开事件转成苹果的 rescan |
| 不认识 ICM | 替它完成握手（`DRIVER_READY`），睡眠和关机前卸载 ICM |

```mermaid
flowchart LR
    A["苹果 IOThunderboltFamily<br/>（软件连接管理器）"] -->|控制包| TX["TBICMBridge<br/>发送钩子"]
    TX -->|"读、改成读的写、<br/>ICM 命令"| NHI["NHI ring 0"]
    NHI --> ICM["Intel ICM 固件<br/>（真正的连接管理器）"]
    ICM --> NHI
    NHI -->|"回包、ICM 事件"| RX["TBICMBridge<br/>接收钩子"]
    RX -->|"叠加影子的读数据、<br/>已完成的写、rescan"| A
```

隧道仍由 ICM 负责，PCIe 热插拔仍走你现有的 ACPI 热插拔配置。

## 方向由人来定

这个项目要做成什么样，以及几个决定成败的想法，来自 [Radahn93](https://github.com/Radahn93)：机器是 Radahn93 的，每一次真机测试也是 Radahn93 做的。

| Radahn93 定下的方向 | 后来变成了什么 |
|---|---|
| **让两个管理者并存。** 不停用 ICM 固件，也不让苹果的软件管理器接管。挂住苹果驱动收发控制包的函数：读交给硬件，写记进影子，隧道仍由 ICM 建，ICM 的插拔事件翻译给苹果。两方共用一条通道，不能互相干扰 | 整个 kext：上面的[解决思路](#解决思路)，以及能看到每一个包的两个钩子。ICM 命令借苹果自己的命令对象发送，双方排同一个队 |
| **下一个目标是两台电脑直接联网，** 后来又追问速度上不去是不是驱动的原因 | 沿用同一个思路、用苹果自己的驱动做成[雷雳网桥](#雷雳网桥)。发送方向的原因确实在驱动：11.9 提高到 15.3 Gb/s（UDP） |
| **给控制器断电，但先让苹果的驱动自己停下来。** 在 Mac 上，苹果的驱动停好后会主动调用 ACPI 方法 `RTPC`，意思是"我用完了，可以断电"。NUC 没有这个方法，就由交界地补上这一环，再趁这个空档断电。只在 Mac 这一端解决，不动对方电脑 | [芯片重置](#接过电脑后重置芯片)：交界地让苹果的驱动走到调用 `RTPC` 的那一步，确认全都停好了才断电，供电恢复后再唤醒它们 |
| **先证明重启能治好故障，** 再为它写代码 | 这项对照测试说明，芯片需要的只是重新启动一次 |
| **只对雷电协议生效。** 同一个接口上接着 USB 设备或显示器时，绝不能断电 | 芯片重置里最严格的一条规则。Radahn93 还发现用过 USB 硬盘之后故障仍在，所以现在等硬盘拔掉后会补做重置 |

Claude 把这些方向做成驱动：在苹果的二进制里找到对应的函数，弄清协议，编写代码、测试和文档，并做审计。"只做转译"的思路最早借鉴自 nullmoth 的 nvidia-macos-driver。

## 研发思路

整个项目按"证据优先"的方式推进：先找准苹果驱动停在哪一步，看苹果的二进制而不是靠猜，改动尽量少，每次只让硬件验证一个假设。
完整过程和每一轮测试见 [docs/DEVELOPMENT.zh-CN.md](docs/DEVELOPMENT.zh-CN.md)。

1. **先找准停在哪里。** 苹果的驱动都加载了，控制器对象也在，但从来没有建出路由器对象；NHI 统计是发出 8 个包、收到 0 个。
   这 8 个包是苹果第一次读根路由器头部和它的重试。Linux 的 ICM 驱动说明了原因：ICM 要先收到 `DRIVER_READY`
   才会回应主机，而苹果的驱动从来不发这条命令。
2. **看苹果的代码，不靠猜。** 从 macOS 11 起，这些驱动只存在于启动内核集合（KC）里。
   [`tools/kcextract.py`](tools/kcextract.py) 把单个 kext 从 KC 里抽出来，还原链式 fixup 并挂上内核符号，
   反汇编工具里就能看到带 9,251 个 C++ 符号的 IOThunderboltFamily。本项目用到的每个挂钩点、包字段和函数签名都出自这份代码。
3. **挂在最窄的地方。** 苹果所有的控制流量都经过 `IOThunderboltControlPath::checkPacketUnderSizeLimit`（帧组好之后、入队之前）
   和 `IOThunderboltControlPath::rxCommandCallback`。两个钩子就能看到每一个包，苹果驱动的其余部分原样运行。
4. **改动最少，出错就退回。** 读保持真实。写改成同地址的读，再加按位的影子。ICM 命令借苹果自己的命令对象发送，
   和苹果的流量一起排队，而不是去抢收发环。转译部分不用结构体偏移，所有苹果函数按符号名解析；缺任何一样，插件就保持透传，
   macOS 的行为和没装它时一样。
5. **每轮测试只验证一个假设，证据由驱动自己提供。** 计数、生命周期日志和可选的包轨迹都发布在 IORegistry 里，
   [`tools/collect.sh`](tools/collect.sh) 一次收集一轮。每一轮确认或否定一个假设，并带来一处修复，例如：
   写回包里的端口是应答方的端口，不是请求的端口；苹果在等一个单口控制器上根本不存在的 PCI 桥；
   苹果在 ICM 卸载之前就发了 GO2SX；开机时 ICM 还在忙着处理已经接好的设备。
6. **对照二进制审计。** 0.1.0 之前审计了两轮：逐个核对包装函数的签名与苹果代码一致，把固定偏移换成苹果的访问函数，
   去掉所有用户可读输出里的内核指针，并让推导出的 Domain UUID 无法反推。发布后又审计了一轮，发现仍有一个寄存器的写会到达硬件，
   0.2.4 已修复。

技术参考（挂钩表、转译规则、睡眠时序、开机注入链）见 [docs/DESIGN.zh-CN.md](docs/DESIGN.zh-CN.md)。

## 当前状态

| | |
|---|---|
| 机器 | Intel NUC8i5BEK（Bean Canyon），SMBIOS `Macmini8,1` |
| 控制器 | Alpine Ridge C 2C / JHL6340（NHI `8086:15d9`） |
| 系统 | 0.2.4、0.3.0、0.3.2、0.4.0 和 0.4.2 用 macOS 26.7.5（25G450），0.1.0 用 15.8.3（24H241）。两者的 IOThunderboltFamily 都是 9.3.3，AppleThunderboltNHI 都是 7.2.81，但二进制不同 |
| 引导 | OpenCore + Lilu 1.7.2（[示例配置](examples/README.md#简体中文)） |
| 设备 | 三星 Portable SSD X5（雷电 3） |
| 另一台电脑 | 一台带雷电 3 的笔记本，装 Windows 10（0.3.0、0.4.0、0.4.1）或 Ubuntu、Linux 7.0（0.3.1、0.3.2、0.4.0 到 0.4.2） |

[芯片重置](#接过电脑后重置芯片)，2026-12-31 和 2027-01-01 在 macOS 26.7.5 上验证，启动参数是 `-tbxbridge -tbxrtpc`。除 0.4.2 外都是途中的内部构建
（0.4.0 的机器码和 0.3.11 相同）。"故障"指 X5 只走第二条通道：

| 测试 | 构建 | 结果 |
|---|---|---|
| 接过 Ubuntu 后插 X5（出现故障），手动重置，再插 X5 | 0.3.8 | 恢复，2 次中的 2 次：两条通道都通，不掉线 |
| 拔掉 Ubuntu，什么都不做 | 0.3.9 | 5 s 后开始重置，拔掉后 23 s 接口可用，X5 正常 |
| 同上，时间缩短后 | 0.4.1、0.4.2 | 拔掉后 15 s 接口可用，X5 正常，3 次中的 3 次 |
| 拔掉 X5 后接 Ubuntu，中间不重置 | 0.4.1 | 两条通道都通，但网络只通一个方向，2 次中的 2 次 |
| 同上，中间重置一次 | 0.4.2 | 网络双向都通（1 次） |
| 拔掉 X5，新开关关闭 / 打开 | 0.4.2 | 关闭：不重置；打开：5 s 后重置，15 s 后接口可用，X5 正常 |
| 拔掉 Ubuntu 后 4 s，重置之前就插上 X5 | 0.3.9 | 出现故障；拔掉 X5 后 5 s 自动补做重置，再插正常 |
| 断电途中插入 X5 | 0.3.9 | 正常 |
| 重置途中让 Mac 睡眠再唤醒、让 Mac 重启 | 0.3.9 | 正常；睡眠会等 4.4 s |
| 重置之后再接上 Ubuntu | 0.3.10 | 网络恢复：发送 12.9 到 13.3 Gb/s，接收 10.1 到 10.2 Gb/s |
| 接过 Ubuntu 后插 USB 固态硬盘 | 0.3.11 | 插着时不重置；拔掉 5 s 后自动重置，X5 正常 |
| 拔掉 Windows 10 | 0.3.11、0.4.1 | 都按预期重置，7 次中的 7 次 |

没有测过：接口上接着显示器时的重置、这台 NUC 以外的主板、26.7.5 以外的 macOS，以及重置之后睡眠几小时。0.4.2 的时间缩短后，没有重复测过：重置途中让 Mac 睡眠或重启，
以及对方电脑连着线重启过的情况。

在 macOS 26.7.5 上验证过 0.3.2，以及它之前的内部构建 0.3.1，测试时都加了 `-tbxbridge`：

| 测试 | 构建 | 结果 |
|---|---|---|
| 接着 Ubuntu 笔记本重启 | 0.3.2 | 开机约 16 s 后自动接通 |
| 拔掉 Ubuntu 笔记本再插 | 0.3.1 | 插上后 2.4 s 接通 |
| 与 Ubuntu 笔记本之间的收发速度 | 0.3.2 | 见[速度](#速度) |
| 冷启动后插入 X5，这次开机没有接过别的电脑 | 0.3.2 | 正常，40 Gb/s |
| X5 每次读写 8 GiB，校验 4 GiB | 0.3.2 | 写 2116、读 2719 MB/s；校验一致 |

下面对着 Windows 的测试没有用 0.3.2 重做。

在 macOS 26.7.5 上验证过 0.3.0，测试时都加了 `-tbxbridge`。"测试构建"是同一天较早的构建，之后的改动只涉及发送速度和重启：

| 测试 | 构建 | 结果 |
|---|---|---|
| 接上 Windows 电脑，拔掉再插 | 0.3.0 | 插上后 0.55 s 接通 |
| 接着 Windows 重启 | 0.3.0 | 开机约 9 s 后自动接通 |
| 接着 Windows 冷启动 | 测试构建 | 同上 |
| 接着 Windows 睡眠唤醒 | 0.3.0 | 唤醒后约 1.5 s 恢复 |
| X5 插入、推出、再插入 | 0.3.0 | 正常，40 Gb/s |
| X5 读写 8 GB，校验 4 GiB | 0.3.0 | 写 2130、读 2604 MB/s，与 0.2.4 相同；校验一致 |
| X5 睡眠唤醒、冷启动 | 测试构建 | 正常 |

ICM 命令失败和 CRC 错误都是 0 次。没有测过：0.3.0 及之后的版本不加 `-tbxbridge` 的真机运行和 macOS 15 真机运行、持续几小时的传输。

在 macOS 26.7.5 上验证过 0.2.4，以及它之前的内部构建 0.2.3（0.2.4 只改了建根交换机的重试时长）：

| 测试 | 构建 | 结果 |
|---|---|---|
| 接着 X5 冷启动 | 0.2.3、0.2.4 | 设备列出；第 4 次重试建出根交换机，约在 `DRIVER_READY` 之后 0.8 s |
| 不接设备开机 | 0.2.3、0.2.4 | `ICM State = ready`，总线正常显示 |
| 热插入和拔出 | 0.2.3 | 设备正常出现和消失 |
| 不接设备、接着 X5 各睡眠唤醒 | 0.2.3 | ICM 都正常卸载，唤醒后设备恢复，之后拔出也正常 |

全程 ICM 命令失败 0 次，CRC 错误 0 次。

在 macOS 15.8.3 上验证过的是 0.1.0。**0.2.4 及之后的版本没有在 macOS 15 真机上运行过**，在那里只有[用户态测试](#从源码编译)覆盖：

- 系统信息显示雷电总线（厂商、设备名、UID、固件版本、端口）和接入的设备。
- 热插拔（包括睡眠醒来后再插拔），每次变化后苹果的 `Generation` 都能归位。
- 接着设备和不接设备的睡眠、唤醒，`lateSleep` 约 0.2 s。
- 接着设备重启（ICM 还在枚举时自动重试建根交换机）。
- Domain UUID 由本机推导，多次重启保持一致。

### 截图

不装 TBICMBridge 时，这一页显示"雷雳/USB4：未载入驱动程序"。装上 0.1.0、接着三星 Portable SSD X5 时：

![系统信息：雷电总线和接入的三星 Portable SSD X5](docs/images/system-information-device.png)

不接设备时：

![系统信息：雷电总线，没有接入设备](docs/images/system-information-no-device.png)

截图里的 UID、Domain UUID 和电脑名称已遮挡。

## 雷雳网桥

加启动参数 `-tbxbridge` 后，用雷电线直连的两台电脑可以通过 macOS 自带的**雷雳网桥**（`bridge0`）互相访问。不加就没有任何变化，只接硬盘的人可以不加。
网络本身由苹果的驱动完成，插件只补上 ICM 掌控时缺的几件事：找到对方、对方用来识别本机的 UUID，以及只有固件才能建立的数据通道。
原理见 [docs/DESIGN.zh-CN.md](docs/DESIGN.zh-CN.md#11-雷雳网桥)。

对着**一台笔记本**测过。装 Windows 10 和装 Ubuntu 时都测了：连接、拔掉再插、Mac 重启。Mac 的睡眠和冷启动是对着 Windows 10 测的。
没有测过另一台 Mac，以及同时接两台电脑。

**对方电脑重启之前，先拔掉线，等它回到桌面再插上。** 如果连着线重启，网络不会恢复：

| 对方电脑 | 现象 | 怎么恢复 |
|---|---|---|
| Ubuntu（Linux 7.0） | 约 2 s 后连回来，但只走第二条通道 | 加了 `-tbxrtpc`：拔掉，等约 40 s 让[芯片重置](#接过电脑后重置芯片)完成，再插上。没加：拔着线重启 Mac |
| Windows 10 | 链路还在，但 Windows 不再登录 | 只拔插没有用：拔着线把 Windows 再重启一次，然后插上 |

**对方是 Linux 电脑时，请把 `-tbxrtpc` 也加上。** 否则下一个雷电设备可能只走一条通道，见[接过电脑后重置芯片](#接过电脑后重置芯片)。
如果接它之前用过雷电设备，还要看[从雷电设备换到 Linux 电脑](#从雷电设备换到-linux-电脑)。

**大包。** macOS 在网桥上默认用 1500 字节的包，Windows → Mac 因此只有 2 Gb/s；Windows 用的是 65522。让 Mac 每次开机自动调大：

```bash
sudo sh tools/bridge-mtu.sh install      # 只装一个 LaunchDaemon，把 MTU 设成 65518；用 uninstall 卸载
```

设好之后，发给对方约 10 到 14 Gb/s，从对方接收约 8 到 12 Gb/s，见[速度](#速度)。

已知缺点：发送方向关掉了苹果的端到端流量控制，因为开着时只有约 0.6 Gb/s。对方来不及收时就会丢包：4 条连接同时发给 Windows 电脑时，
有时会有一两条停住几秒，带宽由其余连接用掉。

工具：`tools/peer.py` 显示连接进行到哪一步；`tools/speed.py` 测速，对方只需要 `curl`。

## 接过电脑后重置芯片

0.4.0 起提供，在 `-tbxbridge` 之外再加启动参数 `-tbxrtpc` 打开。**目前只适用于 NUC8i5BEK。**

**问题。** 固件为一台 Linux 电脑建立过网络路径之后，芯片会让下一个雷电设备只走第二条通道：三星 X5 因此只有一条通道，还可能反复掉线。
对着 Ubuntu 每次都会出现，0.3.2 也有这个问题；接过 Windows 之后没有出现。等待没有用，接口空着重启 Mac 才能恢复。芯片为什么会这样，还不知道。

**插件的做法。** 对方电脑拔掉、接口空满 5 s 后，先让苹果的驱动进入空闲状态，再给芯片断电 1 s，然后全部恢复，不用睡眠，也不用重启。
拔掉后约 15 s 接口可以再用（0.4.0 是 23 s）。如果对方电脑连着线重启过，0.4.0 要约 40 s，0.4.2 还没有测过。插早了的设备不会被打扰，
等它拔掉后再补做重置。万一 1 s 太短、芯片没有重新启动，插件会自己发现，改用 3 s 再做一次。

**什么时候不动作。**

- 接口上插着任何东西时绝不断电，不管是雷电设备、USB 还是显示器。用过 USB 或显示器的，等拔掉后再做。
- 只接过雷电设备时不做，除非你要求（见下）：只有批准过网络路径的电脑才算。
- 固件里的方法、设置、供电引脚或者苹果的驱动和已知的不一样时，绝不断电，只在日志里说明。
- 有一次重置失败，就停用到下次重启 Mac。

**在你自己的机器上使用之前**，先备份 EFI，加上启动参数，再查一下供电开关能不能用：

```bash
sudo python3 tools/rtpc.py look
```

`python3 tools/rtpc.py status` 显示重置进行到哪一步；`sudo python3 tools/rtpc.py off` 临时关闭，重启 Mac 后恢复；长期关闭用启动参数 `-tbxnoautocut`。
原理见 [docs/DESIGN.zh-CN.md](docs/DESIGN.zh-CN.md#12-芯片重置)。

### 从雷电设备换到 Linux 电脑

**问题。** 这是同一类故障反过来的样子。用过雷电设备之后，中间没有重置芯片、也没有重启 Mac，就接上 Linux 电脑：两条通道都通，网络也能连上，
但只通一个方向，Linux 收得到 Mac 发的，Mac 收不到 Linux 发的。先用 X5 再接 Ubuntu，试了两次都是这样。这是在 0.4.1 上发现的，0.4.0 的网桥代码相同。
Windows 不受影响。

**怎么办。** 中间重置一次就好。需要它的人很少，而每次拔掉设备都要多等约 15 s，所以做成开关，**默认关闭**（0.4.2 起，需要 `-tbxbridge -tbxrtpc`）：

```bash
sudo python3 tools/rtpc.py device on
```

然后拔掉设备，等约 15 s，再接 Linux 电脑。设备插着时或者已经拔掉后再打开都可以。重启 Mac 后恢复关闭，也可以用 `device off` 提前关掉。
插件没法等电脑插上之后再自己决定：插着线时主板会给芯片供电，Mac 这边断不了电。

## 速度

都在 NUC8i5BEK、macOS 26.7.5 上实测。同一项每次测会差百分之几，不同日期测的差得更多，所以小的差别不说明问题。

**两台电脑之间**（[雷雳网桥](#雷雳网桥)）：`iperf3`，单通道 20 Gb/s，Mac 的 MTU 是 65518。两列里的对方是同一台笔记本。

| Gb/s | Windows 10 22H2（内部版本 19045），0.3.0 | Ubuntu（Linux 7.0），0.3.2 |
|---|---|---|
| Mac → 笔记本，1 条连接 | — | 13.4 和 14.1 |
| Mac → 笔记本，4 条连接 | 10 到 12.6 | 13.5 和 13.7 |
| Mac → 笔记本，4 条连接，`-w 512K` | — | 14.1 和 14.2 |
| Mac 实际送出，UDP 不限速 | 约 15 | 14.1 到 15.3 |
| 笔记本 → Mac，1 条连接 | — | 12.1 |
| 笔记本 → Mac，`-P 4 -w 4M -l 1M` | 8.25 | 12.3（0.3.1） |

两列的差别主要来自对方的系统，不是插件版本：较早的一次用 0.3.1 对着 Ubuntu 测，前三行是 14.6、14.1、15.3 Gb/s，从笔记本接收（1 条连接）是
12.4 Gb/s。对着 Windows 的速度在 0.3.0 之后没有重测。

Windows 偏慢的原因，目前查到这些：

- **Windows → Mac：** 瓶颈在 Windows 那一侧。同一台笔记本换成 Ubuntu，用同样的命令能发 12.3 Gb/s。途中没有丢包；用 0.3.0 的测试构建
  记录过一次，Mac 去取新数据时有一半的次数是空的，也就是在等对方。
- **Mac → Windows：** Mac 发给两边一样快，UDP 都是约 15 Gb/s。用 TCP 时，10 秒内约有 1 万个包要重传，对着 Ubuntu 最多 402 个。发送方向没有流量控制，
  推测是 Windows 那一侧来不及收，包具体丢在哪里还没有查到。
- **还不知道**具体是 Windows 的哪个环节。那台 Windows 是日常使用的系统，还开着别的程序，Ubuntu 则是从 U 盘全新启动的，所以换一台 Windows 电脑可能会更快。

**0.3.2 带来的变化**，对着 Ubuntu 在同一次测试里比较。UDP 和接收是一边传数据一边切换（每项 3 秒，两轮），TCP 发送是每项 10 秒、各两次。
测试用的构建就是 0.3.2，只多一个可以实时切换的开关。
"—"表示没有测：

| | 苹果的做法（`tbxfast=0`） | 0.3.1 的发送方式（`tbxfast=7`） | 0.3.2 |
|---|---|---|---|
| 发送，UDP 不限速 | 10.9 Gb/s | 13.3 Gb/s | **14.7 Gb/s** |
| 发送，1 条 TCP 连接 | — | 12.9 Gb/s | **13.8 Gb/s** |
| 发送，4 条 TCP 连接 | — | 13.4 Gb/s | 13.6 Gb/s |
| 发送，4 条 TCP 连接，`-w 512K` | — | 14.1 Gb/s | 14.2 Gb/s |
| 接收，1 条 TCP 连接 | 11.8 Gb/s | — | 12.1 Gb/s |
| 接收时内核占用的 CPU（以一个核心为 100%） | 141% | — | **99%** |

也就是说，发送在 UDP 和单条连接时变快，4 条连接时的差别在误差之内；接收没有变快，但少用约三成 CPU。

**存储**：三星 Portable SSD X5，1 MiB 的块，每次 8 GiB。队列深度 8 是三次的平均，队列深度 1 只测了一次：

| MB/s | 0.2.4 | 0.3.0 | 0.3.2 |
|---|---|---|---|
| 写，队列深度 8 | 2100 | 2130 | 2116 |
| 读，队列深度 8 | 2642 | 2604 | 2719 |
| 写，队列深度 1 | 1334 | 1322 | 1239 |
| 读，队列深度 1 | 1983 | 1981 | 1901 |

插件不经手硬盘的数据，这几个版本也都没有针对存储做改动。

## 要求与限制

- 只支持 Alpine Ridge NHI：`8086:1575`、`1577`、`15bf`、`15d2`、`15d9`。Titan Ridge 的 `DRIVER_READY` 格式不同，
  会被拒绝（插件保持透传）。
- macOS 14 Sonoma、15 Sequoia 和 26 Tahoe（Darwin 23–25），只测过 15.8.3 和 26.7.5（见[当前状态](#当前状态)）。其它版本上 Lilu 不会启动插件，除非加 `-tbxbeta`。
- ICM 安全级别 0 或 1（SL1 下自动批准设备）。SL2（secure connect）、SL3 没有实现。
- 机器上的 PCIe 热插拔要先能通过 ACPI 正常工作，TBICMBridge 不替代它。
- 没测过：dock、hub、菊花链、接在 Alpine Ridge 主机上的雷电 4 hub、DisplayPort 隧道。串在 dock 后面的设备可能需要把
  "隐藏适配器"的处理扩展到每一级，欢迎提供日志。
- 雷雳网桥要加启动参数 `-tbxbridge`（[说明](#雷雳网桥)）；两台电脑之间不能合并双通道，所以线路是 20 Gb/s。
- [芯片重置](#接过电脑后重置芯片)是针对 NUC8i5BEK 的固件做的，只在 macOS 26.7.5 上测过。
- 不支持：目标磁盘模式。

## 安装

1. 把能用的 EFI 备份到 U 盘。
2. 从 Releases 页面下载 `TBICMBridge-<版本>-RELEASE.zip`（或者[自己编译](#从源码编译)），把 `TBICMBridge.kext` 放进
   `EFI/OC/Kexts/`。
3. `config.plist` → `Kernel` → `Add` 里，**紧跟在 Lilu 之后**加一项
   （[`examples/Kernel-Add-snippet.plist`](examples/Kernel-Add-snippet.plist)）：
   `BundlePath = TBICMBridge.kext`，`ExecutablePath = Contents/MacOS/TBICMBridge`，`PlistPath = Contents/Info.plist`，
   `MinKernel = 23.0.0`，`MaxKernel = 25.99.99`，`Enabled = true`。
4. 重启，打开系统信息 → 雷雳/USB4。

从 0.1.0 升级：替换 kext，并把 `MaxKernel` 改成 `25.99.99`，否则 OpenCore 在 macOS 26 上不会加载它。

不删 kext 也能关掉它：boot-args 加 `-tbxoff`，或者开机按住 Shift 进安全模式（安全模式下插件不启动）。
要卸载，删掉 `Kernel → Add` 里那一项和 kext 即可。

## 启动参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `-tbxoff` | — | 完全不启动（Lilu 机制） |
| `-tbxdiag` | 关 | 诊断：纯日志钩子、逐个写的日志、IORegistry 里的包轨迹 |
| `-tbxdbg` | 关 | 每个控制包都打到内核日志（量很大） |
| `tbxmode=0` | 1 | 0：只计数和记录，不改任何东西，也不握手 |
| `tbxwr=` | 1 | 0：所有写都进影子；1：放行 EEPROM 控制寄存器（设备名要靠它）；2：所有写都放行（**仅诊断用**） |
| `tbxshadow=` | 0 | 0：只钉住苹果改过的位；1：整个 dword 钉住 |
| `tbxunpin=` | 32 | 被钉住的 dword 在短时间内被连续读 N 次后交还硬件（0 = 永不） |
| `tbxhide=` | 自动 | 要报告为"未启用"的主机 PCIe 下行适配器位掩码（`0x80` = 适配器 7） |
| `-tbxnorescan` | — | 收到 ICM 事件不 rescan |
| `-tbxnoapprove` | — | SL1 下不自动批准设备 |
| `-tbxnoallowall` | — | 不发 mailbox `ALLOW_ALL_DEVS` |
| `-tbxnodefer` | — | 保持苹果原来的睡眠顺序（先 GO2SX 后卸载 ICM） |
| `-tbxnouuid` | — | 不推导固定的 Domain UUID |
| `-tbxbridge` | 关 | 与另一台电脑的雷雳网桥。下面五项只在加了它时有意义 |
| `-tbxnoretrain` | — | 开机或唤醒时已经接着另一台电脑的，不把通道关开一次 |
| `-tbxtxe2e` | — | 发送时保留苹果的端到端流量控制（对着测试用的 PC 非常慢） |
| `tbxfast=` | 15 | 每帧省掉的工作，把要的数字相加：1 = 发送时重建 DMA 对象，2 = 给空队列上锁，4 = 接收时重建 DMA 对象，8 = 查找 IOMMU；0 = 按苹果的做法 |
| `-tbxrtpc` | 关 | 接过电脑后[重置芯片](#接过电脑后重置芯片)（仅 NUC8i5BEK） |
| `-tbxnoautocut` | — | 加了 `-tbxrtpc` 时：不自动重置，只在手动要求时做 |

## 诊断

插件的所有状态都发布在控制器上：

```bash
ioreg -l -r -c IOThunderboltController | grep -A60 '"TBICMBridge"'
```

`ICM State` 应为 `ready`。`Log` 里是最近 256 行生命周期日志（握手、ICM 事件、睡眠、根交换机重试）。完整报告用
`tools/collect.sh`；加了 `-tbxdiag` 时还会解码控制包轨迹。报告里有硬件标识，公开发出前请先看一遍。

## 从源码编译

需要 Xcode 或 Command Line Tools，以及 git。

```bash
./build.sh            # 第一次会把 acidanthera/MacKernelSDK 和 Lilu 1.7.2 克隆到 ./deps
./build.sh debug      # 同上，打开 Lilu 的 DBGLOG
```

产物在 `build/TBICMBridge.kext`。`DEPS_DIR=`、`BUILD_DIR=` 可以指定依赖和输出目录。脚本会检查 Info.plist 的版本号规则，
并列出所有外部符号。每次 push 由 GitHub Actions 自动编译；推送 `v*` 标签时自动把 zip 附到 Release 上
（[`.github/workflows/build.yml`](.github/workflows/build.yml)）。

```bash
./tests/run.sh                                      # 373 项用户态检查，不加载 kext
python3 tools/check26.py <kext 二进制> <BootKC> <Lilu 二进制>   # 对照内核集合核对符号
```

测试用真实的转译和 ICM 源码，内核、固件和苹果驱动都是模拟的：它说明插件怎样判断，不说明硬件怎样反应。`check26.py`
确认插件要找的每个苹果函数在那个 macOS 版本里都存在。三个参数都可以省略，默认值见文件开头。

## 目录结构

```
TBICMBridge/          kext 源码
  kern_tbx.cpp          Lilu 入口、符号解析、挂钩、启动参数
  tbx_xlate.cpp         发送/接收转译、影子表、包轨迹
  tbx_icm.cpp           NHI MMIO、ICM mailbox 和命令、事件、睡眠、IORegistry 状态
  tbx_bridge.cpp        雷雳网桥（-tbxbridge）
  tbx_rtpc.cpp          芯片重置：让苹果的驱动空闲下来再恢复（-tbxrtpc）
  tbx_power.cpp         芯片重置：NUC8i5BEK 的供电开关
  tbx.hpp, tbx_protocol.hpp   状态定义和雷电 / ICM 协议定义
  Info.plist
build.sh              命令行编译（不需要 Xcode 工程）
tests/                用户态检查（run.sh）
tools/                collect.sh（收集报告）、tbxtrace.py（轨迹解码）、kcextract.py / kcinfo.py（内核集合工具）、
                      check26.py（对照某个 macOS 版本核对符号）
                      网桥：peer.py（状态）、speed.py（测速）、bridge-mtu.sh（每次开机设置大包）、
                      xdtrace.py / ringtrace.py / cpuprofile.py（苹果的跟踪点、收发环占用、内核采样，需要 sudo）
                      芯片重置：rtpc.py（状态、开关、手动执行、设备拔掉后也做）
docs/                 METHOD（做成你自己的 kext）、DEVELOPMENT（研发过程）、DESIGN（技术参考），中英两版
examples/             MyWatch（写自己的 kext 的起点）、OpenCore 配置片段和测试机的 config.plist（已去掉机器标识）
```

## 参与贡献

欢迎提交问题报告、其它 Alpine Ridge 机器的日志和 Pull Request，中文或英文都可以。请先阅读
[CONTRIBUTING.md](CONTRIBUTING.md#简体中文)。安全问题请按 [SECURITY.md](SECURITY.md#简体中文) 私下报告，不要发公开 issue。
本项目遵守[行为准则](CODE_OF_CONDUCT.md#简体中文)。

## 致谢

- 由 [Radahn93](https://github.com/Radahn93) 与 Anthropic 的 AI 模型 Claude 合作完成：Radahn93 确定方向，提出在两个管理者之间做转译、给控制器断电的方案，
  并在真机上测试每一个版本（[详情](#方向由人来定)）；Claude 负责逆向分析、编写代码和文档，以及代码审计。
- acidanthera 的 [Lilu](https://github.com/acidanthera/Lilu) 和 [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK)。
- Linux `drivers/thunderbolt` 的 ICM 驱动和 `drivers/net/thunderbolt`，作为协议参考（没有复制代码）。
- [OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4)：对照过它在同款 NUC 上的联网说明（没有复制代码）。
- "只做转译"的思路受 nullmoth 的 nvidia-macos-driver 启发。

## 许可

BSD 3-Clause，见 [LICENSE](LICENSE)。

与 Apple、Intel 无关，也未获其认可。Apple、macOS、Thunderbolt 是其各自所有者的商标。风险自负。

项目名致敬《艾尔登法环》。本项目与 FromSoftware、Bandai Namco 无关，也未获其认可；Elden Ring 是其各自所有者的商标。
