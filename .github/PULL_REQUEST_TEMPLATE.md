## What and why / 改了什么、为什么

<!-- The observation that motivated this change. / 促成这次改动的观察。 -->

## Tested on / 测试环境

- Machine / 机器:
- Controller NHI ID / 控制器 NHI ID:
- macOS build / macOS 版本号:

## Checklist / 检查项

- [ ] `./build.sh` and `./tests/run.sh` pass; no unexplained new undefined symbols / 编译和测试通过，没有无故新增的外部符号
- [ ] New hooks or calls verified against Apple's binary (signature, return type) / 新的钩子或调用已对照苹果二进制核对签名和返回类型
- [ ] Tested: cold boot, hot-plug, unplug, sleep / wake, reboot with a device / 已测：冷启动、热插拔、拔出、睡眠唤醒、接着设备重启
- [ ] No kernel pointers or reversible identifiers published / 没有发布内核指针或可反推的标识
- [ ] `CHANGELOG.md`, `CHANGELOG.zh-CN.md` and both languages of the docs updated / 中英文更新日志和文档已同步更新
