# 系统设置中的 Apple 账户与 iCloud

本轮针对导入的 macOS 26B131 桌面。原镜像包含 AppleIDSettings、AuthKit 与 iCloud 程序，原精简策略却向 PID 1 隐藏了用户和系统两个域的 `akd`。这会让 launchd 缺少原有服务，影响认证。已调整目录过滤，不改动系统镜像、Data 卷上的用户、密码或自动登录配置。新策略在下次启动桌面时生效，无需重新导入。

## 26B131 内建应用与服务

下表记录账户服务调整时的结果。后续扩展到 78 项接口的最新盘点见[应用依赖与系统服务兼容性](app-service-compatibility.zh-CN.md)。

扫描了系统应用、实用工具和 App Cryptex，共找到 66 个应用入口。288 个 ExtensionKit 扩展中有 52 个设置面板，内核的 `SettingsManifest` 也能从原始清单识别这 52 个面板。检出了 487 个 LaunchAgent 和 424 个 LaunchDaemon，另有一份 jetsam 内存配置。

| PID 1 目录过滤配置 | 基线 ffa5bd0 | 修改后 | 变化 |
|---|---:|---:|---|
| 标准 | 777 | 788 | +11 |
| 精简（导入桌面默认启用） | 728 | 743 | +15 |
| 精简且静态背景 | 727 | 742 | +15 |
| 精简且开启实验性 Apple 推送 | 无此选项 | 744 | 较精简多 1 项 |

表中只统计通过 `kernel/mac_launch_jobs.h` 过滤的任务。后续还受无线硬件配置、原版 plist 条件、会话域、内存预算及实际执行结果影响。没有将 66 个入口或 911 个任务标为运行成功。

| 功能 | 本轮恢复的任务 | 仍需验证 |
|---|---|---|
| 系统设置、网页登录 | 精简模式下的 `akd` 两个域和用户域 `swcd` | AuthKit 显示登录页、验证、重启后账户状态 |
| iCloud、云盘 | `cloudd` 两个域、`bird`、`syncdefaultsd` | 文件上传下载、文件提供程序、偏好同步 |
| 信息、身份服务 | `identityservicesd`、`imagent` | 身份注册、双重认证、消息送达 |
| 照片 | `photolibraryd`、`cloudphotod` | 本地图库和 iCloud 照片的独立读写 |
| App Store | `appstoreagent`、`appstorecomponentsd`、`amsengagementd`，精简模式另恢复系统 `appstored` | 商店页、账户、已购项目和下载 |
| Apple 推送 | 在 HSM 的「偏好设置 → Apple 推送服务（实验性）」单独启用 `apsd` | 网络注册、推送到达、进程是否反复退出 |

33 项选定的 Mach 服务端点均有清单声明和对应可执行文件。默认配置只隐藏其中的 `apsd`。它带有 `RunAtLoad` 和 `KeepAlive.PathState`，可能增加冷启动开销或反复崩溃，因此默认关闭。打开开关只允许原版守护进程加载。原有的查找设备、蓝牙与相机硬件、跨设备接力、部分语音与系统更新限制仍在。

905 个任务的程序可在声明路径找到。其余 6 个任务对应 5 个路径，两条 `cvmsCompAgent_arm64*` 共用 OpenGLES 的 `CVMCompiler`，另有 `bmehelper`、`BluetoothUIService`、`postupgraded`、`cups-lpd`。镜像内其他位置存在同名的 OpenGL 编译器和蓝牙应用入口，尚未验证它们的启动身份及接口，未做替换。`postupgraded` 只用于升级后启动，`cups-lpd` 默认禁用。`familycircled` 的 XML 头缺引号，盘点工具仅在内存中容错解析，报告保留警告。

## 对照 iDroid

- 参考 [账户与云服务 #1627](https://github.com/tiann/iDroid/pull/1627)、[商店 #1192](https://github.com/tiann/iDroid/pull/1192) 与 [imagent #4540](https://github.com/tiann/iDroid/pull/4540)。macOS 通过 LaunchAgents 和 LaunchDaemons 区分用户及系统域。保留各自的原版服务名和调度条件。26B131 的 `imagent` 声明 `com.apple.imagent.desktop.auth`，不假定它提供 iOS 同名的双重认证接口。上游也有[验证失败的报告](https://github.com/tiann/iDroid/issues/2377)。
- 参考 [DNSAgent #4766](https://github.com/tiann/iDroid/pull/4766) 和 iDroid 的 NECP 客户端实现。保留本项目已有的宿主 DNS、实际接口和路由心跳，按描述符跟踪客户端、数据流及未读更新，处理通配读取、重复描述符、fork 与 exec。当前通过一次性定时器触发重查，已获得 DNS 配置时等待约 15 秒，未获得时约 5 秒。尚未覆盖跨进程的 NECP 委托接管。
- 从 [#4767](https://github.com/tiann/iDroid/pull/4767) 适配了 persona 查询的名称、编号、类型组合过滤与错误码。保留现有身份和权限机制。Mach 消息及线程间的 voucher 传递、采纳仍未完整移植，跨服务的云盘操作需要重点验证。

## 复核

在 Linux 仓库根目录使用自有的只读恢复镜像、debugfs 及 C++20 编译器。脚本也支持 `--root`、`--app-cryptex` 和 `--os-cryptex` 指向已解包目录。

```sh
python3 -B tools/macos/audit_builtin_services.py --ext4 /path/to/full-restore-26B131.ext4 --json builtin.json
bash tests/host.sh
python3 -B -m unittest discover -s tools/macos -p 'test_*.py'
(cd tools/fwprep && go test ./...)
```

实机验收时，先保持推送关闭，记录桌面稳定性、系统设置能否打开 Apple 账户页、是否进入验证环节。若需对照，再单独打开推送并重启桌面，比较同一步骤。只有用户本人在原版界面完成验证、重启后账户仍可用，才能确认登录。云盘、照片和商店分别验证，不由登录结果推断。

可从「运行与日志 → 导出诊断日志」获取 ZIP，在本地运行 `python3 -B tools/macos/inspect_preview_log.py hsm-diagnostics-current.zip`。查看每次启动的 `apple_push_job_enabled`、`account_execs`、`account_fault_reports` 与 `process_outcomes`。新增账户事件只保留固定组件名、开关和数值状态。日志可能轮转或丢失，缺少启动记录不能单独判定服务不存在。请勿在排障材料中附上账号、密码、验证码或令牌。

## Pro S 合并版验证（2026-12-26）

使用 1.0.5 指定设备内测版覆盖安装并保留原有卷。启动日志确认 Apple 推送和扩展应用服务均关闭。系统设置中可以打开 Apple 账户登录页，显示电子邮件或电话号码输入框。未输入 Apple 账户凭据，双重认证、重启后凭据保持、iCloud 同步和商店功能均未验收。启动和图形对照见[实机记录](ohos-pros-graphics-architecture.md#内测版复核)。
