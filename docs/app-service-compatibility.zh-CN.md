# 应用依赖与系统服务兼容性

适用于导入 macOS 26B131 的 Finder 桌面。基线是[账户与 iCloud 兼容性](apple-account-compatibility.zh-CN.md)中的账户服务版本。这里的“可见”指 PID 1 枚举启动任务时，内核保留了对应的原版清单。它不保证进程能启动、客户端能连通或账户能通过验证。

后续版本的[内建应用逐项记录](builtin-apps-26B131.zh-CN.md)补充活动监视器、地图、国际象棋、电话、FaceTime 与蓝牙文件交换的服务处理，以及 Safari 内存预留检查。下文保留早期版本的验证范围。

## 1.0.7 R12 的系统设置按需启动

按 [iDroid #1846](https://github.com/tiann/iDroid/pull/1846) 的思路，精简桌面在启动前核对用户导入的 26B131 清单。旧版 Pro S 日志中，系统设置反复查找 `com.apple.assistant.settings` 和 `com.apple.assistant.analytics`。这两项由 `assistantd` 提供，不能据此断定 Apple 账户登录卡住的原因。

| 任务 | 所在目录 | 保留的 Mach 接口数 |
| --- | --- | ---: |
| `assistantd` | LaunchAgents | 31 |
| `intelligenceplatformd` | LaunchAgents | 11 |
| `contextstored` | LaunchDaemons | 1 |

[只读副本](../kernel/mac_launch_demand.h)同时覆盖三份独立清单和 `/System/Library/xpc/launchd.plist`。只从三个任务的字典里去掉 `LaunchEvents`，保留原有程序、会话、身份和 Mach 服务。它们没有启用 `KeepAlive` 或 `RunAtLoad`。开机时其他客户也可能发起请求。没有修改系统卷、用户卷、Apple 推送开关、[R11 身份服务](apple-account-compatibility.zh-CN.md)或进程预算。

四份文件都要通过原始及处理后 SHA-256 校验，并且能创建未链接的只读文件。任意一步失败就关闭整组副本，沿用 R11 的隐藏策略。其他固件要重新核对内容和偏移。标准模式和独立的 XPC 试验保持原策略。

### R12 离线复核

下文的 `audit_builtin_services.py` 会执行实际 C++ 处理函数，分别解析原件和副本，比较完整的属性列表。只有校验成功，`local_settings_on_demand_mach_services` 才列出三个任务。911 项任务逐项对照 R11，标准模式仍有 804 项可见。精简、静态背景、开启推送和开启扩展服务四种配置分别从 755、754、756、759 增至 758、757、759、762。回退时五种配置全部与 R11 一致。

Linux 主机另用 OpenSSL 适配摘要接口，模拟调用者为 PID 1，直接运行鸿蒙分支的 `system_jobs.cpp`。20 次独立进程检查包括正常启用、关闭两项配置中的任一项，以及四个文件逐个改动、截断、缺失和替换为软链接。验证了读取偏移独立、只读映射、拒绝写入、子进程继承和失败后无残余副本。测试未启动实际的 macOS。

### 待实机复核

冷启动后可核对 `macOS Settings on-demand providers=3` 和 `launchd open` 的首次打开记录。索引 0、1、2 对应表中顺序，3 指启动缓存。打开文件只能确认读取路径，还要验证原生查询返回、面板连续切换、退出重开和桌面稳定性。Apple 账户由用户在本机另行验证。无需在日志中提供账户信息。

## R13 的离线诊断

在隔离构建目录为 CMake 指定 `-DMINE_DESKTOP_PROBE=ON`，用 `tools/macos/verify_preview.py --desktop-probe` 检查该诊断 APP 或 HAP。默认构建关闭这一项，普通包校验会拒绝两份原生库中任意一份混入诊断标记。无需启用 Apple 推送、系统更新或账户等待探针。

只读观察使用 [13 个固定接口](../kernel/mac_desktop_probe.h)，在 26B131 各自只有一个提供方。日志仅含数字。角色 1 至 5 分别是系统设置、Siri 设置面板、Safari、WebKit 网络和普通网页内容进程。每项取前四次和后续的 2 的整数次幂。采样值是各进程内的计数下界，不能相加当作请求总数。

| 日志 | 判读 |
| --- | --- |
| `macOS compat lookup` | 接口 1 至 5 属于三个设置依赖，6 至 10 属于更新服务，11 至 13 对应网页隐私、安全浏览和设备策略。阶段 0 表示看见请求，1 表示匹配的回复携带有效发送权，2 表示回复没有端口或描述符，3 表示其他回复。收到权利后仍须确认服务应答。 |
| `macOS compat delegated` | 在已有网络监视器复制完成的 ADD 参数中发现非零委托字段。尚不能证明注册成功。 |
| `macOS compat necp` | 操作 1 注册，4、16、26 读取路径，8 读取代理，9 读取接口，17 添加流，19 接管。成功和失败分别计数，错误码是来宾 Darwin 值。 |

只匹配发给 PID 1 的短内联查询，使用一次性回复端口、任务身份、端口代次和序号核对返回。进程切换、重用、歧义或记录被覆盖都可能漏记。探针不改变调度和网络返回值。Linux 主机用真实 Mach 消息和网络系统调用分发器复核了两种回复端口位置、有无服务端口、过期回复及接管失败后的原客户端归属。模拟的操作 19 返回 Darwin 45。还没有 R13 实机导航样本。

下一次设备测试先看系统设置与通用页连续切换，再分别测 Safari 本地静态页、公开 HTTPS 页和多标签退出重开。按阶段对照上述数字事件、正文显示和宿主存活情况。日志不包含网址、网络标识或账户信息。

## 早期版本的默认行为

| 应用场景 | 精简模式下新放行的原版任务 | 验证目标 |
| --- | --- | --- |
| Safari、应用内嵌网页 | `webprivacyd` | WebKit 导航时的隐私查询 |
| 企业单点登录 | `GSSCred` | 原版 GSS 凭据服务可被找到，沿用原有权限 |
| 快捷指令、App Intents | `linkd`、`siriactionsd`、`siriappintentsd` | 查询已注册动作，创建动作引用 |
| 音乐、播客、播放器 | `AMPArtworkAgent`、`intelligentroutingd` | 查询封面与媒体路由建议 |
| 游戏及启动服务 | `GameController.gamecontrolleragentd`、`GameController.gamecontrollerd`、`GamePolicyAgent`、`gamepolicyd` | 查询控制器和游戏策略。尚未接入实体手柄 |

这 11 个任务在该镜像中均无启用的 `RunAtLoad` 或 `KeepAlive`，仍可受原版事件、定时任务或客户端请求触发。标准配置本来就保留了前两项，本次还让它与精简模式一样保留日历、用户通知、专注模式和用户活动。服务可见性变更不写入系统清单。

对照了 [iDroid 的 launchd 策略](https://github.com/tiann/iDroid/blob/3b16fdf46175/tools/fwprep/launchd.go)中 App Intents、媒体控制、GamePolicy 的依赖，以及 26B131 的实际提供方和启动条件。两份既有桌面日志 `pros-atomic-jobs` 和 `pros-desktop-jobs` 中，按失败查询的端点反查提供方，`gamepolicyd` 依次有 28、44 条，`linkd` 有 23、50 条，`dasd` 有 13、12 条。它们是修复前的排查依据，尚无新版实机对照数据。

## 扩展应用服务

HSM 的「偏好设置 → 扩展应用服务（实验性）」默认关闭。切换后在下次启动桌面时生效。与 Apple 推送开关独立，无需重新导入卷。

| 原版服务 | 作用 | 默认关闭的原因 |
| --- | --- | --- |
| `dasd-OSX.plist`，标签 `com.apple.dasd` | 为 URLSession、文件提供程序、商店等提供后台任务调度 | 登录时启动并保持运行，也可能触发其他后台任务 |
| `revisiond` | 文稿版本服务，标准配置已可见 | 启动后常驻，尚缺完整的版本追踪与原子替换 |
| `mediaremoted` | 本地媒体控制及播放状态 | 非正常退出时可能重启 |
| `notificationcenterui.plist`，标签 `com.apple.notificationcenterui.agent` | 通知中心主界面 | 保持运行，可能拉起其他界面组件 |

通过 `inspect_preview_log.py` 查看每次会话的 `extended_app_services_enabled` 和 `apple_push_job_enabled`。缺少事件表示状态未知。若出现启动反复或明显内存压力，可关闭扩展服务后再次启动桌面。

## 运行库和系统调用

- 为只导入通用 Objective-C 消息和 Block 符号的 ARM64 插件补齐 27 个回调方法的识别，涉及通知、文件选择、FileProvider、NSWorkspace、照片、影音和屏幕捕获。仍按原有 ABI 选择逻辑加载已有桥接库，权限由原版流程决定。
- 桌面配置支持受限的本地流套接字。非沙箱桌面用户和 root 可使用来宾临时目录，包括 `/private/var/folders/<2位>/<30位>/T`。固定桌面用户还可在自己的 Application Support 子目录使用。沙箱应用仅新增已确认属于当前进程的容器 Data 子目录。解析后按来宾根目录逐级固定路径，保留同名冲突。未开放宿主共享、任意系统监听、应用组目录、通用描述符传递或桌面路径数据报。
- 旧日志中 `ssh-agent` 的 `SecureSocketWithKey` 监听绑定返回 47。仅允许 PID 1 在 `/var/run/com.apple.launchd.<10位字母数字>/Listeners` 绑定。连接方须为未沙箱化的桌面用户，父目录须归该用户所有且权限为 0700。尚未验证真实 SSH 会话。
- 按 [iDroid 套接字实现](https://github.com/tiann/iDroid/blob/3b16fdf46175/kernel/bsd_net.cpp)补充 `LOCAL_PEERPID` 和 `SO_NREAD`。返回映射后的存活来宾进程号，无法映射时报错。部分 Linux 内核在读走 2 个字节后仍将 5 字节报文计为 5，针对 256 KiB 以内的流队列用非阻塞窥读校正，较大的队列仍使用内核估计值。
- 按 iDroid [#985](https://github.com/tiann/iDroid/pull/985) 和 [#3239](https://github.com/tiann/iDroid/pull/3239) 实现 `openbyid_np` 的只读子集。仅接受现有挂载卷的根目录或路径缓存可确认的文件和目录，复核卷标识、文件 ID、权限与物理路径。拒绝写入、截断、特殊设备及链接。冷缓存或跨进程文稿可能返回 `ENOENT`。事件打开仍是只读句柄。

## 离线复核

用 Linux 本地文件系统运行 `bash tests/host.sh`。其中两项集成测试使用独立的临时根目录、真实文件和进程间套接字。进程表映射、来宾身份和部分无关回调由测试提供。来宾端探针 `tools/macos/local_socket_probe.c` 在精简桌面使用 `--stream`，完整配置还可测数据报。

```sh
python3 -B -m unittest discover -s tools/macos -p 'test_*.py'
python3 -B tools/macos/audit_builtin_services.py --ext4 full-restore-26B131.ext4 --json builtins.json
```

镜像中识别出 66 个应用、52 个设置面板和 911 个启动任务。905 个任务在清单路径找到程序，剩余 6 个任务的情况见[账户服务记录](apple-account-compatibility.zh-CN.md)。下表的 78 项按域、提供方、端点分别检查。全部有声明和可执行入口。

| 配置 | 上轮可见任务 | 本轮可见任务 | 通过清单与可见性检查 |
| --- | ---: | ---: | ---: |
| 标准 | 788 | 801 | 69 / 78 |
| 精简 | 743 | 754 | 68 / 78 |
| 精简、静态背景 | 742 | 753 | 68 / 78 |
| 精简、开启 Apple 推送 | 744 | 755 | 69 / 78 |
| 精简、开启扩展应用服务 | 无 | 758 | 73 / 78 |

Quick Look、FileProvider 和文件协调已在上述配置中可见。精简模式下 10 项受限检查包括扩展开关的 5 项、独立推送开关的 1 项、分享服务的 3 项及小组件的 1 项。`sharingd` 涉及跨设备服务且常驻，`chronod` 涉及小组件及后台刷新，两者继续隐藏。蓝牙配对、相机与麦克风采集、AirDrop 及完整文稿版本历史仍未验证或未接入。

实机复核时宜分开测试默认配置和扩展配置，保持同一卷及图形设置。先检查重复打开应用、选择文件、预览和关闭，再用临时文稿检查保存、重开和版本菜单，最后检查媒体控制、快捷指令与通知中心。Apple 账户登录与 iCloud 同步须另行验证，日志中不要附上账号、令牌或验证码。
