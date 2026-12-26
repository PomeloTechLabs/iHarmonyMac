# 应用依赖与系统服务兼容性

适用于导入 macOS 26B131 的 Finder 桌面。基线是[账户与 iCloud 兼容性](apple-account-compatibility.zh-CN.md)中的账户服务版本。这里的“可见”指 PID 1 枚举启动任务时，内核保留了对应的原版清单。它不保证进程能启动、客户端能连通或账户能通过验证。

后续版本的[内建应用逐项记录](builtin-apps-26B131.zh-CN.md)补充活动监视器、地图、国际象棋、电话、FaceTime 与蓝牙文件交换的服务处理，以及 Safari 内存预留检查。下文保留早期版本的验证范围。

## 默认行为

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
