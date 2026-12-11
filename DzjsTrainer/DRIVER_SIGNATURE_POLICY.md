# 驱动签名与允许列表

这份文档说明程序如何判断驱动是否可以加载，以及内核驱动守卫的作用范围。构建和签名流程见[开发者说明](../DEVELOPMENT.md#驱动)。

## 用户态加载检查

主程序在请求服务控制管理器启动驱动前调用 `WinVerifyTrust`。先检查内嵌 Authenticode 签名；仅使用目录签名的驱动，则检查系统已安装的 Windows 签名目录。

通常需要同时满足：

1. Windows 确认该文件或目录成员的证书链有效。
2. 签名叶证书的简单显示名称与 `DriverPublisherAllowlist.h` 中的条目完全一致，仅忽略大小写。

比较不会统一标点或空格。`VMware, Inc` 和 `VMware, Inc.` 是两个条目；多出句点或尾部空格的名称不能借此通过。允许列表数量以源码为准。

两个 JiYu 私有测试驱动发布者有一项例外：名称精确匹配时，允许 `CERT_E_UNTRUSTEDROOT`，以支持私有根测试证书。缺少签名、摘要错误、证书过期或其他信任错误仍会被拒绝；第三方发布者必须通过完整的信任检查。

检查覆盖新建服务、`MLoadKernelDriver` 打开的现有服务，以及 `XTryReuseInstalledDriver` 复用路径。被拒绝时记录信任状态、可获取的发布者、服务名和路径，不调用 `StartService`。正式内嵌驱动还涉及构建生成的发布者 pin，换证书后要重新生成并验证。

`DriverPublisherTests` 检查名称匹配，策略探针使用正式验证逻辑检查给定文件：

```powershell
DriverPublisherTests\Release\DriverSignaturePolicyProbe.exe C:\Windows\System32\drivers\disk.sys
```

这层检查只约束 Dzjs Trainer 自己启动的驱动。系统级准入仍由 Windows 代码完整性策略或 WDAC 决定；通过本程序检查不保证 Windows 一定允许加载。

## 内核驱动守卫

守卫用于检查启用后加载的内核映像，作为阻止相关驱动重新加载的补充。它需要主驱动成功加载、配置完成并进入启用状态。

### 允许列表如何生成

连接后，`DriverGuard.cpp` 依次检查候选驱动：

1. Windows 受保护驱动位置。
2. 静态发布者表。
3. 动态注册表发布者列表 `HKLM\SOFTWARE\DzjsTrainer\DriverPublisherAllowlist`。
4. 文件 MD5 列表 `HKLM\SOFTWARE\DzjsTrainer\DriverMd5Allowlist`。

发布者路径仍需通过对应签名检查。未满足条件的候选不会加入列表。通过的文件以「小写文件名 + SHA-256」发送给驱动，配置 IOCTL 为 `CTL_DRIVER_GUARD_CONFIG`；快速首阶段完成后启用守卫。

### 加载时如何处理

`DriverGuard64.c` 在映像加载通知回调中、`DriverEntry` 执行前检查内核映像。名称命中但磁盘文件 SHA-256 与记录不符时，按未列入允许列表处理。

对于需要阻止的驱动，实现通过 MDL 别名改写内存中的 `DriverEntry`，使其返回 `STATUS_ACCESS_DENIED`（`0xC0000022`）。写入的 8 字节为 `48 C7 C0 22 00 00 C0 C3`，对应 `mov rax, 0FFFFFFFFC0000022h; ret`，不修改磁盘文件，也不直接修改只读 PTE。阻止记录通过 `JDRV_EVENT_TYPE_DRIVER_BLOCKED` 上报，原因位于 `reserved`。

通过 `CTL_DRIVER_GUARD_QUERY` 可查询启用状态、条目数和拦截统计。使用 `CTL_DRIVER_GUARD_CONFIG` 的 `JDRV_GUARD_ACTION_DISARM` 停用；`CLEAR` 也会停用。

只有内核查询成功、`armed=1` 且至少有一个允许条目时，运行日志才报告 `interception=effective` 和 `whitelist=effective`。日志同时记录各信任路径接受及拒绝的数量。

## 已知边界

- 守卫不处理启用前已经加载的驱动，不是启动阶段的准入机制。
- 内存改写受 HVCI 等内核保护约束。签名可加载和守卫改写可执行是两项不同条件，需要在目标系统验证，不能根据签名状态推断全部兼容。
- 其他目录的驱动即使使用允许的同名文件，也需要通过 SHA-256 检查；文件无法读取并计算哈希时，当前实现为避免破坏正常 PnP 加载而放行。
- 发布者名称和注册表允许项只是当前策略的组成部分，不能单独证明驱动安全。调整列表后应同时检查加载日志和内核查询结果。
