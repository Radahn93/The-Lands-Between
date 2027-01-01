# Security Policy / 安全策略

English | [简体中文](#简体中文)

The Lands Between ships a kernel extension, TBICMBridge, that runs inside the macOS kernel. A bug in it can crash the machine or expose kernel memory, so
security reports are taken seriously.

## Supported versions

| Version | Supported |
|---|---|
| 0.4.x, 0.3.x, 0.2.x | yes |
| 0.1.0 | no, please update to 0.4.2 |
| 0.1.0-pre.* | no (internal test builds) |

## What counts as a security issue

- Memory corruption, out-of-bounds access or use-after-free in the kext.
- Writes reaching the hardware when they should have been shadowed.
- Kernel pointers, the kernel slide (outside `-tbxdiag`) or reversible hardware identifiers appearing in
  the IORegistry or the log.
- Anything that lets an unprivileged user influence the plugin's behaviour.

## Reporting

Please **do not open a public issue**. Use GitHub's private vulnerability reporting
(*Security* tab → *Report a vulnerability*) and include the macOS build, TBICMBridge version, steps
to reproduce and, if possible, a panic log. Remove serial numbers and other identifiers first.

You should receive an answer within 14 days. A fix is released as a new 0.2.x version and credited in
the CHANGELOG unless you prefer otherwise.

---

## 简体中文

The Lands Between 提供的 TBICMBridge 是一个运行在 macOS 内核里的扩展。它的错误可能导致死机或泄露内核内存，所以我们认真对待安全报告。

### 支持的版本

| 版本 | 是否支持 |
|---|---|
| 0.4.x、0.3.x、0.2.x | 是 |
| 0.1.0 | 否，请升级到 0.4.2 |
| 0.1.0-pre.* | 否（内部测试构建） |

### 哪些算安全问题

- kext 里的内存损坏、越界访问或释放后使用。
- 本该影子化的写到达了硬件。
- IORegistry 或日志里出现内核指针、内核 slide（`-tbxdiag` 之外）或可反推的硬件标识。
- 任何能让非特权用户影响插件行为的途径。

### 如何报告

请**不要发公开 issue**。使用 GitHub 的私密漏洞报告（*Security* 页 → *Report a vulnerability*），写明 macOS 版本号、TBICMBridge 版本、
复现步骤，可能的话附上 panic 日志。提交前请删掉序列号等标识。

一般会在 14 天内回复。修复会作为新的 0.2.x 版本发布，并在更新日志中致谢（除非你不希望署名）。
