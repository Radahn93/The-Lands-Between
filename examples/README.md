# Examples / 示例

English | [简体中文](#简体中文)

| File | What it is |
|---|---|
| [`MyWatch/MyWatch.cpp`](MyWatch/MyWatch.cpp) | A small kext that only watches one Apple function: the starting point for your own. How to build it: [docs/METHOD.md](../docs/METHOD.md#4-your-own-kext-from-this-repository). Not started on hardware yet. |
| [`Kernel-Add-snippet.plist`](Kernel-Add-snippet.plist) | The one `Kernel → Add` entry TBICMBridge needs. Put it right after `Lilu.kext`. |
| [`NUC8i5BEK/config.plist`](NUC8i5BEK/config.plist) | The complete OpenCore `config.plist` of the test machine (Intel NUC8i5BEK, SMBIOS `Macmini8,1`) as used with macOS 15.8.3, for reference. |

About `NUC8i5BEK/config.plist`:

- **SMBIOS identifiers are placeholders.** `SystemSerialNumber`, `MLB`, `SystemUUID` and `ROM` carry
  OpenCore's sample values. Generate your own (for example with `macserial` from the OpenCore
  utilities) before booting with it; never share yours.
- The ACPI tables, kexts and drivers it references are **not** part of this repository.
- **It is a macOS 15 configuration.** Only the TBICMBridge entry has been updated for 0.2.4 and macOS 26. Wi-Fi,
  audio and USB need other kexts on macOS 26, which this file does not contain.
- The parts that matter for TBICMBridge:
  - `Kernel → Add`: `Lilu.kext` first, `TBICMBridge.kext` right after it.
  - `ACPI → Add`: `SSDT-NUC8-TBT.aml` plus the `_E40 → XE40` patch in `ACPI → Patch`. Together they give
    the Thunderbolt root port ACPI hot-plug, which still handles PCIe hot-plug; the ICM keeps building
    the tunnels.
  - `ACPI → Patch`: `RP05.PXSX _RMV → XRMV` (the Thunderbolt bridge is not shown as ejectable).
- Everything else (graphics, audio, Wi-Fi, USB map, power management) is specific to this machine and
  unrelated to TBICMBridge.

---

## 简体中文

| 文件 | 说明 |
|---|---|
| [`MyWatch/MyWatch.cpp`](MyWatch/MyWatch.cpp) | 一个只观察苹果某个函数的小 kext，写自己的 kext 可以从它开始。编译方法见 [docs/METHOD.zh-CN.md](../docs/METHOD.zh-CN.md#4-从这个仓库做出你自己的-kext)。还没有在真机上启动过。 |
| [`Kernel-Add-snippet.plist`](Kernel-Add-snippet.plist) | TBICMBridge 需要的那一条 `Kernel → Add`，放在 `Lilu.kext` 之后。 |
| [`NUC8i5BEK/config.plist`](NUC8i5BEK/config.plist) | 测试机（Intel NUC8i5BEK，SMBIOS `Macmini8,1`）在 macOS 15.8.3 上使用的完整 OpenCore `config.plist`，供参考。 |

关于 `NUC8i5BEK/config.plist`：

- **SMBIOS 标识是占位值。** `SystemSerialNumber`、`MLB`、`SystemUUID`、`ROM` 用的是 OpenCore 示例里的值。
  使用前请自己生成（例如用 OpenCore 工具里的 `macserial`），也不要公开你自己的值。
- 其中引用的 ACPI 表、kext 和驱动**不**包含在本仓库里。
- **这是 macOS 15 的配置。** 只有 TBICMBridge 那一条按 0.2.4 和 macOS 26 更新过。macOS 26 上的无线、声卡和 USB 需要换用别的 kext，
  这份文件里没有。
- 和 TBICMBridge 有关的部分：
  - `Kernel → Add`：先 `Lilu.kext`，紧接着 `TBICMBridge.kext`。
  - `ACPI → Add` 里的 `SSDT-NUC8-TBT.aml`，加上 `ACPI → Patch` 里的 `_E40 → XE40`：两者一起让雷电根端口走 ACPI 热插拔。
    PCIe 热插拔仍由它处理，隧道仍由 ICM 建立。
  - `ACPI → Patch` 里的 `RP05.PXSX _RMV → XRMV`：雷电桥不显示为可推出。
- 其余部分（显卡、声卡、Wi-Fi、USB 定制、电源管理）是这台机器自己的配置，与 TBICMBridge 无关。
