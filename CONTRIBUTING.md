# Contributing / 参与贡献

English | [简体中文](#简体中文)

Thanks for helping. The Lands Between was developed on a single machine, so reports from other Alpine Ridge
boards are the most valuable contribution. Issues and pull requests may be written in English or
Chinese.

## Reporting a problem

1. Check that your controller is supported (Alpine Ridge NHI `8086:1575`, `1577`, `15bf`, `15d2`,
   `15d9`) and that PCIe hot-plug already works through ACPI without TBICMBridge.
2. Boot with `-tbxdiag`, reproduce the problem, then run `tools/collect.sh`.
3. Open a [bug report](../../issues/new/choose) with your machine, macOS build, TBICMBridge and Lilu
   versions, boot-args, the steps, and the `TBICMBridge` dictionary from `ioreg`.
4. **Check the report before attaching it.** It contains hardware identifiers (controller UID,
   device UUIDs, Domain UUID) and your boot-args. Never post your SMBIOS serial number, MLB, ROM or
   system UUID.

Security-relevant problems (kernel memory corruption, information leaks) go through
[SECURITY.md](SECURITY.md), not public issues.

## Changing the code

Build with `./build.sh` (see the [README](README.md#build-from-source)). The design is described in
[docs/DESIGN.md](docs/DESIGN.md); please read [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) first, it
explains why things are done the way they are.

Rules that keep a kernel extension safe:

- **Take facts from Apple's binary.** A new hook or call needs the exact signature and return type
  from the disassembly of the macOS version you test on; say which version in the pull request.
- **Resolve by symbol name, never by fixed address.** Prefer Apple's exported accessors to structure
  offsets. If a required symbol is missing, the feature must switch itself off.
- **Fail safe.** Any unexpected state leaves the plugin in pass-through so macOS behaves as without it.
- **No blocking or allocation under a spin lock.** Mailbox access, `IOSleep` and `submitSynchronous()`
  only on thread calls or Apple's scan threads.
- **Complete every swallowed command exactly once.**
- **No kernel pointers or reversible hardware identifiers** in anything published to the IORegistry or
  the log.
- Keep diagnostics behind `-tbxdiag`; the default build logs only lifecycle events.
- C++17 kernel subset: no exceptions, no RTTI, no standard library.

## Testing a change

`./tests/run.sh` must pass. If you change what the plugin decides, add a check to `tests/tests.cpp`.

Run at least this matrix on real hardware and attach the `collect.sh` output of each step:

| Step | Expected |
|---|---|
| cold boot, no device | `ICM State = ready`, bus and port in System Information |
| hot-plug a device | device listed, `Generation` a positive number |
| unplug | device gone, `Generation` increases |
| sleep / wake with and without a device | `lateSleep` well under 1 s, `SAVE_DEVS 0x0 DRV_UNLOADS 0x0` in `Log` |
| reboot with the device attached | root switch created (retries allowed), device listed |

## Pull requests

- One topic per pull request; explain the observation that motivated it.
- Update `CHANGELOG.md` and `CHANGELOG.zh-CN.md` under an *Unreleased* heading.
- Update the English and Chinese documentation together.
- `./build.sh` and `./tests/run.sh` must pass, and the list of undefined symbols should not grow without a reason.
- By contributing you agree that your contribution is licensed under the project's
  [BSD 3-Clause License](LICENSE).

---

## 简体中文

感谢参与。The Lands Between 只在一台机器上开发过，所以来自其它 Alpine Ridge 主板的测试报告是最有价值的贡献。issue 和 Pull Request
用中文或英文都可以。

### 报告问题

1. 确认控制器在支持范围内（Alpine Ridge NHI `8086:1575`、`1577`、`15bf`、`15d2`、`15d9`），并且不装 TBICMBridge 时 PCIe 热插拔已经能通过 ACPI 正常工作。
2. 加 `-tbxdiag` 启动，复现问题，然后运行 `tools/collect.sh`。
3. 提交[问题报告](../../issues/new/choose)，写明机器、macOS 版本号、TBICMBridge 和 Lilu 版本、boot-args、操作步骤，以及 `ioreg` 里的 `TBICMBridge` 字典。
4. **附报告前先检查一遍。** 报告里有硬件标识（控制器 UID、设备 UUID、Domain UUID）和你的 boot-args。不要公开你的 SMBIOS 序列号、MLB、ROM 或系统 UUID。

涉及安全的问题（内核内存损坏、信息泄露）请按 [SECURITY.md](SECURITY.md#简体中文) 私下报告，不要发公开 issue。

### 修改代码

用 `./build.sh` 编译（见 [README](README.zh-CN.md#从源码编译)）。设计见 [docs/DESIGN.zh-CN.md](docs/DESIGN.zh-CN.md)；动手前请先读
[docs/DEVELOPMENT.zh-CN.md](docs/DEVELOPMENT.zh-CN.md)，里面解释了每样东西为什么这样做。

保证内核扩展安全的规则：

- **事实取自苹果的二进制。** 新增钩子或调用，要从你测试的 macOS 版本的反汇编里确认准确的签名和返回类型，并在 PR 里写明版本。
- **按符号名解析，不用固定地址。** 能用苹果导出的访问函数就不要用结构体偏移。所需符号缺失时，该功能必须自动关闭。
- **出错就退回。** 任何意外状态都让插件保持透传，macOS 的表现和没装它一样。
- **自旋锁里不阻塞、不分配内存。** mailbox、`IOSleep` 和 `submitSynchronous()` 只在 thread call 或苹果的扫描线程里调用。
- **每个被吞掉的命令恰好完成一次。**
- 发布到 IORegistry 或日志里的内容**不能有内核指针，也不能有可反推的硬件标识**。
- 诊断功能放在 `-tbxdiag` 后面；默认只记录生命周期事件。
- C++17 内核子集：不用异常、RTTI 和标准库。

### 测试改动

`./tests/run.sh` 必须通过。如果改动影响插件的判断，请在 `tests/tests.cpp` 里加一项检查。

至少在真机上跑完下面这些，并附上每一步的 `collect.sh` 输出：

| 步骤 | 预期 |
|---|---|
| 不接设备冷启动 | `ICM State = ready`，系统信息里有总线和端口 |
| 热插入设备 | 设备列出，`Generation` 是正数 |
| 拔出 | 设备消失，`Generation` 增加 |
| 接设备和不接设备各睡眠唤醒一次 | `lateSleep` 远低于 1 s，`Log` 里有 `SAVE_DEVS 0x0 DRV_UNLOADS 0x0` |
| 接着设备重启 | 建出根交换机（允许重试），设备列出 |

### Pull Request

- 一个 PR 只做一件事，说明促成它的观察。
- 在 `CHANGELOG.md` 和 `CHANGELOG.zh-CN.md` 的 *Unreleased* 下记录改动。
- 中英文文档一起更新。
- `./build.sh` 和 `./tests/run.sh` 必须通过，外部符号列表不要无故增加。
- 提交贡献即表示你同意按本项目的 [BSD 3-Clause 许可](LICENSE) 授权你的贡献。
