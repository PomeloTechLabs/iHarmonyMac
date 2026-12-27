# 系统设置中的 Apple 账户与 iCloud

**1.0.7 R11 的原生身份服务已能持续运行，Apple 账户登录尚未通过实机验收。** 默认精简桌面已恢复身份服务，Apple 推送仍默认关闭。详情见[启动复测](#r11-启动复测)。

## R11 启动复测

26B131 的 `identityservicesd` 在注册服务前请求自己的 `identityservicesd:mds` 目录引用。请求失败会以退出码 1 结束。此前[目录规则](../kernel/mac_cache_dir.h)只识别 `nsurlsessiond` 和 `networkserviceproxy` 的同类请求，即使身份服务已能访问自己的缓存目录也会收到 `ENOTSUP`。服务被隐藏时，调用者也无法找到提供方。

R11 恢复原版 LaunchAgent，并分别识别以下两组请求。App Store 代理也有在这一步失败后结束的启动分支，未验证它与系统设置登录之间存在直接依赖。

| 原始程序 | 用户缓存目录下的相对路径 | 引用类别 |
| --- | --- | --- |
| `/System/Library/PrivateFrameworks/IDS.framework/identityservicesd.app/Contents/MacOS/identityservicesd` | `com.apple.identityservicesd/mds` | `identityservicesd:mds` |
| `/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstoreagent` | `com.apple.appstoreagent/mds` | `appstoreagent:mds` |

[目录引用](../kernel/proc.cpp)仍仅供同一进程映像使用一次，要求用户缓存目录和服务目录已存在、属主正确、权限合规。首次创建前允许缺少末级 `mds`。消费引用时重新核对父目录及已存在的末级目录，拒绝跨服务、目录替换和符号链接。[主机集成测试](../tests/integration/mac_cache_dir.cpp)使用实际路径解析和 Darwin 属主属性检查这些边界。未修改证书、密钥、认证结果或宿主权限。

对照 R10 和 R11，26B131 的 911 个任务中，只有精简、精简静态背景和精简扩展配置恢复 `com.apple.identityservicesd.plist`，可见任务分别从 754、753、758 增至 755、754、759。标准和推送配置仍为 804、756。

Pro S 保留原卷覆盖测试。首份 R11 候选和最终候选的 iKernel 运行库一致。首份候选上，身份服务在 88 次桌面采样中保持同一进程号和启动时间，首末相隔约 435 秒。其间完成四个应用的启动、切换与重开。最终候选在重新进入桌面后也观察到身份服务。未证实历史上每次退出都来自该请求。服务在运行无法说明已完成身份验证、重启后凭据保持、iCloud 同步或商店下载。

## 早期 1.0.7 候选的登录面板

导入的 macOS 26B131 镜像包含 AppleIDSettings、AuthKit 与 iCloud 程序，原精简策略却向 PID 1 隐藏了用户和系统两个域的 `akd`。这会让 launchd 缺少原有服务，影响认证。已调整目录过滤，不改动系统镜像、Data 卷上的用户、密码或自动登录配置。新策略在下次启动桌面时生效，无需重新导入。

- 首次打开系统设置时，原先的扩展发现策略可能在前五秒让 AppleIDSettings 收到 `EAGAIN`。现在单独允许这个面板尽早响应。普通进程名额、内存预算和压力检查仍然生效。
- 原生设置窗口和 Apple 账户面板可能有不同的资源组。只有前台窗口和对应面板的服务请求通过进程身份、资源组、压力与名额检查，才能优先运行 SetStoreUpdateService。系统设置位于前台时，launchd 还可以按需调度 `akd`、`appleaccountd`、`AuthKitUIMacService`、`appleidsetupd` 和 `cdpd`。仍使用 macOS 自己的验证流程，推送默认关闭。
- 诊断解析器的 `account_gate_samples` 和 `account_gate_counts` 分别给出服务调度样本及其汇总。拒绝事件只采样记录，获得名额以后还要确认进程实际执行。这里看不到 Apple 账户、密码、验证码或认证结果。

Pro S 第一份 1.0.7 候选上，原版账户页显示输入框，可以点入并切回通用设置。`akd` 已启动，`cdpd` 在一次预算不足后重试成功。账户持有人反馈，输入邮箱或手机号点“继续”后系统设置无法切换，尚未进入密码验证。此时系统设置和 AppleIDSettings 仍在运行。`amsaccountsd` 反复未能获得名额，记录中的 `bound=0` 不能证明它由当前窗口直接请求，也不能据此判断 Apple 服务器的认证结果。

第二份候选针对这一步增加了有条件的调度。在系统设置位于前台、同一用户和内存压力组中存在原版 AppleIDSettings 时，允许 launchd 正在请求的 `amsaccountsd`、`adid`、`ctkd`、`followupd` 使用普通进程名额。逐次按 96 MiB 计入待启动预算，并给窗口保留 128 MiB 余量。不会主动拉起服务或改变认证。只有账户持有人在设备上完成操作才能复核“继续”后的响应，认证期间不要录屏或采集输入。

第二份候选仍卡在“继续”。现场 170 个任务有 169 个有效样本，一个由 launchd 创建的 xpcproxy 停在首次执行的第 4 阶段，采样过期。系统设置位于前台时，`cdpd`、`followupd`、`amsaccountsd` 均曾被拒。单个过期样本足以让该分配路径一直失败。

第三份候选仅在该任务仍是同一次启动的非窗口、非网页 xpcproxy，且最后测量不超过 32 MiB 时，保留未知任务原有扣费并额外预留 128 MiB。其余样本和宿主压力检查不变。普通位置不足时，只有同组账户面板可在少于 180 个任务时使用界面辅助进程的空位，且必须再保留 6 个空位和 128 MiB。未修改全局预算。

**第三份候选（`1b03eb3`）在 Pro S 登录验收失败。** 账户持有人最初反馈点“继续”后无法切换“通用”。在同一会话中，稍后可以输入密码，但提交后等待数分钟仍卡住。观察到 `AppleIDSettings`、`akd`、`appleaccountd`、`cdpd`、`amsaccountsd`、`adid`、`ctkd`、`followupd` 和 `coreauthd` 运行，采样时 175 个任务的内存数据均有效。两次 `ctkd` 获得辅助名额时没有过期样本。无法从这些记录判断服务器是否收到请求或是否接受了凭据。

另有一处可独立复现的 HTTPS 崩溃。Pro S 上，原生 curl 在 DNS 工作线程退出后访问失去映射的共享库数据页，收到信号 11。鸿蒙 SDK 的 pthread 退出路径会停用并释放线程备用信号栈。此前退出发生在 iKernel 的备用栈上。现在[工作线程](../kernel/threads.cpp)先完成来宾清理，再返回宿主线程栈并恢复鸿蒙的备用栈。没有改动证书校验或增加固定延迟。修复后在同一用户卷连续六次访问 `https://idmsa.apple.com` 成功。此测试没有提交账户信息，也没有检验登录结果。

## 26B131 内建应用与服务

下表记录账户服务调整时的结果。后续 78 项接口的盘点见[应用依赖与系统服务兼容性](app-service-compatibility.zh-CN.md)。第三份候选之后的 82 项检查见下文。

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

- [#1627 的设备复测](https://github.com/tiann/iDroid/pull/1627#issuecomment-7687895023)记录了与“继续”无反应相似的症状。iOS 和 iPadOS 恢复 14 个任务，更新旧禁用项和启动缓存，保留 Mach 服务，移除自动启动条件。测试者随后能看到验证结果，仍报告验证失败。[#4540](https://github.com/tiann/iDroid/pull/4540) 后续恢复了 `imagent`。[#2377](https://github.com/tiann/iDroid/issues/2377#issuecomment-8032083442) 中仍有验证失败反馈。不同平台、不同阶段的症状须分开判断。
- [macOS 实验 #4490](https://github.com/tiann/iDroid/pull/4490) 保留账户和商店服务，同时调整软件密钥包的用户和锁定状态。下游设备曾在重启后显示账户，后续仍提示重新连接 iCloud，商店下载也未完成。该 PR 已关闭且未合并。26B131 的 `appleaccountd`、`amsaccountsd`、`commerce`、`amsengagementd` 和两个域的 `cloudd` 在 HSM 精简模式本来就可见。`apsd` 仍为可选项。此轮未改密钥存储或认证结果。
- [#3438](https://github.com/tiann/iDroid/pull/3438) 针对 macOS 本地密码授权窗口。上游记录到 `coreauthd` 查询 `com.apple.biometrickitd` 时服务不存在，导致无法取得 LocalAuthentication 上下文。HSM 第三份候选也隐藏了该任务，当前没有证据表明这次“继续”卡住正好在等待这一服务。
- macOS 通过 LaunchAgents 和 LaunchDaemons 区分用户及系统域。26B131 的 `imagent` 声明 `com.apple.imagent.desktop.auth`，不假定它提供 iOS 同名的双重认证接口。[商店 #1192](https://github.com/tiann/iDroid/pull/1192) 的登录和下载也要单独验证。
- 参考 [DNSAgent #4766](https://github.com/tiann/iDroid/pull/4766) 和 iDroid 的 NECP 客户端实现。保留本项目已有的宿主 DNS、实际接口和路由心跳，按描述符跟踪客户端、数据流及未读更新，处理通配读取、重复描述符、fork 与 exec。当前通过一次性定时器触发重查，已获得 DNS 配置时等待约 15 秒，未获得时约 5 秒。尚未覆盖跨进程的 NECP 委托接管。
- 从 [#4767](https://github.com/tiann/iDroid/pull/4767) 适配了 persona 查询的名称、编号、类型组合过滤与错误码。保留现有身份和权限机制。Mach 消息及[线程间的 voucher 传递与采纳](https://github.com/tiann/iDroid/pull/4815)仍未完整移植，上游报告涉及 `bird`、`fileproviderd` 和 `accountsd` 的通知，尚未证实与本次卡住有关。

### 第三份候选之后的本地授权修正

精简桌面在 PID 1 枚举目录时保留 `com.apple.biometrickitd.plist`。原版任务有 Mach 服务和硬件匹配事件，没有启用 `RunAtLoad` 或 `KeepAlive`。不预启动、不添加 Touch ID 设备，不改变本地密码验证或 Apple 账户验证。系统卷和用户卷无需重写。

将 `1b03eb3` 和修正后的过滤代码分别用于同一份 26B131 恢复镜像的 911 个任务，只有这个系统域任务的可见性不同。标准配置仍为 804 个，精简配置从 757 增至 758 个。新增用户域与系统域的 CoreAuthentication、系统域 BiometricKit、用户域 commerce 四项检查。82 项中均能找到声明及对应程序，精简配置下 72 项可见，含 17 项账户、3 项本地授权、6 项商店检查。此处只检查静态清单。

实机复核时，先在无 Apple 账户输入的本地授权窗口检查服务请求。诊断中 `account_gate_samples` 的 `biometrickitd` 对应编号 10，仅观察正常名额分配，不能借用前台账户辅助名额。再用 `account_execs`、`account_fault_reports` 和 `process_outcomes` 区分执行、故障和退出。两个域的 `coreauthd` 同名，需结合各自的服务注册情况判断。只有原生 Apple 账户页可继续响应、完成验证且重启后可用，才能通过登录验收。

### Pro S 无输入复测

恢复 BiometricKit 后的第一份诊断包中，`biometrickitd` 已正常启动。用户只打开 Apple 账户页就出现转圈或无法切换，无须输入账户。原生 `AppleIDSettings` 的一次 Mach 等待持续至少 461 秒，`amsaccountsd` 的另一次等待持续至少 431 秒。前者早约 24 秒。两个设置资源组各自的 SetStoreUpdateService 后来均已获准，不能把其他组的拒绝次数算在它们身上。

媒体账户进程执行后不久，`com.apple.amsengagementd` 首次被拒，约 43 毫秒后出现上述媒体账户等待。此后至少 16 次未分到名额。第 16 次采样有 177 个任务，全部有有效样本。采样没有找到已安装的单次回复权，时间先后不足以确定两个等待的原因。

第二份诊断包曾在前台给 `amsengagementd` 一次额外启动机会。实机确认它执行了，但面板和媒体账户的两条请求都仍排队超过 70 秒，用户依然无法切换页面。早期样本显示接收权仍排在 launchd 管理的端口中。会话随后退出，未确定退出原因。此项额外名额已撤回。

同一轮的 `familycircled` 首次启动被拒，约 79 毫秒后面板开始等待。第三份诊断包曾尝试为它补一次名额，现场没有确认它实际获准。用户仍无法切换。新增的端口诊断直接定位到另一个服务，已撤回家庭共享的试验分配。当前方案没有提高全局任务数、放宽内存检查或增加常驻进程。

### 身份服务等待

Pro S 上 `AppleIDSettings`、`appleaccountd`、`amsaccountsd` 三个进程的同步请求均排在 `identityservicesd` 的端口上。采样为 `dest=1 queued=1 carrier=30 transit=1 job=17 registered=1`。面板和账户后台分别等待至少 40 秒。同期有对 SetStoreUpdateService、cdpd 等服务的较短等待，获准后没有继续出现同样的长等待。单凭启动时间无法区分这些服务。

原生身份服务在默认配置下启动后以退出码 1 结束，稍后再次实际执行约 224 毫秒后又以同一状态退出。已获授权临时开启推送做对照。`apsd` 成功运行，身份服务执行约 176 毫秒后仍以退出码 1 结束。已关闭推送并停止该次会话。这个结果不能说明退出的内部原因。该服务自带 `KeepAlive.SuccessfulExit=false`，无条件反复补名额可能导致持续重启。

从 `f669946` 到 R10，精简桌面在关闭推送时临时隐藏反复退出的用户域服务，让 macOS 处理服务不可用的结果。标准和手动开启推送的配置仍可见。R11 已撤销这项临时处理。无需为了登录开启推送。

另一次启动时 Finder 在桌面服务框架的 `TNode::GetNodeFromPath` 处发生信号 11，重启原会话后恢复。启动卷节点的初始化结果有待进一步检查。仅凭这次崩溃或会话消失不能判定为内存不足。

本地诊断选项 `MINE_ACCOUNT_WAITS` 默认关闭。开启时按预设编号记录 launchd 请求和部分 Mach 单端口等待。等待样本只检查端口和权利元数据，先核对端口是否已复用，再检查当前接收者及队列中是否还保留对应的回复权或接收权。单个队列最多检查 8 条消息，每条最多检查 16 个内联描述符。没有记录不代表没有等待。不会从消息体中提取输入内容，日志不包含端口号或任意进程名称。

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
