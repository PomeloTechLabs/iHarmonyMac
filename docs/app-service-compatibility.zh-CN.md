# 应用依赖与系统服务兼容性

适用于导入 macOS 26B131 的 Finder 桌面。基线是[账户与 iCloud 兼容性](apple-account-compatibility.zh-CN.md)中的账户服务版本。这里的“可见”指 PID 1 枚举启动任务时，内核保留了对应的原版清单。它不保证进程能启动、客户端能连通或账户能通过验证。

后续版本的[内建应用逐项记录](builtin-apps-26B131.zh-CN.md)补充活动监视器、地图、国际象棋、电话、FaceTime 与蓝牙文件交换的服务处理，以及 Safari 内存预留检查。下文保留早期版本的验证范围。

## 1.0.7 R20 的 DNS 服务

在 26B131 上，libc、Network.framework 和浏览器可能从不同入口请求同一域名。旧版宿主的 DNS-SD 流套接字可成功返回地址，但不覆盖 `com.apple.dnssd.service` 的 XPC 调用。对照 [iDroid 的服务交接](https://github.com/tiann/iDroid/blob/bd5541f4/tools/fwprep/macos.go)和[查询协议](https://github.com/tiann/iDroid/blob/bd5541f4/guest/dns/idroid-dns.c)，HSM 复用原有网络助手及鸿蒙默认解析器，继续由 NetworkKit 与原生 configd 判断联网状态。没有外部 DNS 服务器、常驻新进程或 QUIC 改动。

* [启动视图](../kernel/mac_dns_jobs.h)在 124 项启动调整完成后，核对缓存、mDNSResponder 清单、原版 HSM 网络服务清单和助手能力。只转移域名查询的 Mach 服务，原进程保留控制、日志和套接字声明。两个清单都准备成功才发布新缓存和读取视图。任意输入不符、暂存失败、单次软件更新试验生效时使用原服务。应用文件目录放置 `macos-native-dnssd` 可在重启会话后恢复原归属。
* [网络助手](../guest/desktop_dnssd.inc)只实现 getaddrinfo 和 stop。每个连接单独跟踪请求，取消、断开或重用请求号后不回送旧结果。全局最多 48 个未完成的解析。返回真实的 A、AAAA 记录，不提供 HTTPS 服务绑定记录。不会把 .local 的多播查询交给宿主单播 DNS。未验收 Bonjour、AirDrop、VPN 分域解析和切网中的未完成请求。
* 仅网络助手可使用新增系统查询，宿主按地址族各最多返回 16 个去重结果。程序包校验核对助手和两个内核库的版本标记，拒绝带有自动公网探测的构建。原厂系统文件与用户卷上的服务清单不需要改写。

## 1.0.7 R18 网络客户端移交

对照 [iDroid 的 NECP 来宾用例](https://github.com/tiann/iDroid/blob/bd5541f42cf08de3fe15bb90cbbb7b70874c1626/tests/guest/necpclaim.c)，[桌面网络入口](../kernel/bsd_net.cpp)现在解析参数 210 并处理动作 19。指定其他进程需要有效的来宾 root 身份或原程序的 socket-delegate 权限。接收者必须与来宾进程唯一标识一致。普通路径继续使用 HSM 的路由、硬件状态和 DNS 心跳。没有为 Safari 添加进程名例外。

[共享记录](../kernel/mac_necp.h)只保存跨进程移交所需的参数、流标识和已读状态。每个会话最多 32 份待接管记录及合计 1024 条待移交流，接管后回到接收方的描述符。空间不足时保留源客户端。跨进程接管时，源进程在下一次操作或原有链路轮询时撤掉旧通知。最后一个本地别名关闭、覆盖、执行新映像关闭描述符或创建者退出时撤销未接管的记录。已接管的客户端由接收方管理。

[Linux 集成测试](../tests/integration/mac_socket_handlers.cpp)运行实际 Darwin 分派与真实 fork、timerfd 和共享映射，模拟来宾身份及签名查询。覆盖权限拒绝、不可访问的输出页、重复接管、错误接收方、满表后重试、流和未读结果、跨 fork 别名、关闭和退出回收。不能由这些测试推断某个原生应用已调用该接口。桌面探针仍只统计类别和数量，不记录参数。实机与缓存布局的关系另见[内建应用记录](builtin-apps-26B131.zh-CN.md)。

## 1.0.7 R17 原生更新服务对照

R16 的 Safari 空窗口中，接口 6 的查询和无端口回复计数都达到 512。为单独验证该差异，增加一次性诊断构建。普通包、普通桌面诊断包仍保持原来 124 项按需清单，内存预算和 WebContent 排队规则不变。默认不会放开原生更新服务。

* 试验包需同时指定 CMake 的 `-DMINE_DESKTOP_PROBE=ON -DMINE_UPDATE_LOOKUP_TRIAL=ON`。主机和运行库都必须使用相同的选项。[真实入口](../harmony/entry/src/main/cpp/ohos_entry.cpp)只在导入的精简桌面启动前请求一次。应用私有目录中的 `.hsm-r17-update-lookup-used` 用排他创建记录已尝试，放在会话缓存和来宾卷之外。HSM 重启、会话缓存清理、准备失败和 OOM 都不会重新授权。删除应用数据会一起清掉标记，诊断包仅供本机对照。
* [原始清单和缓存](../kernel/mac_update_trial.inc)须匹配 26B131。已有 124 项完整生效后才处理 `com.apple.softwareupdated.plist`。只从两处去掉这一个任务的 `LaunchEvents`，保留服务身份、程序及三个原生接口。额外一项校验失败时保留 124 项基线，目录也不会显示该任务。精简模式下仍隐藏 `mobile.softwareupdated` 和 `suhelperd`。试验可能触发 macOS 自己的更新检查，HSM 不发起更新操作。
* 继续使用下节的镜像和上游目录。用 `python3 -B tools/macos/generate_launch_events.py --ext4 "$IMAGE" --idroid "$IDROID" --update-trial --output "$OUT/trial.inc"` 生成，再与 `kernel/mac_update_trial.inc` 逐字节比较。运行 `python3 -B tests/check_launch_snapshots.py --ext4 "$IMAGE" --update-lookup-trial`。168 次隔离回放包含首次启用、入口中断、二次启动、原件损坏、软链接和清空临时缓存。默认配置另跑 157 次。未启用时五组 4,555 项可见性判断与 R16 相同，启用时只有四种精简配置分别多一项。
* 用 `python3 -B tools/macos/verify_preview.py "$PACKAGE" --desktop-probe --update-lookup-trial` 检查试验包。校验工具从 SDK 或 PATH 查找 llvm-objdump，再检查两份打包后的 ARM64 库中 `IHarmonyChild` 是否调用一次 `claim_update_trial` 且之后还有进入内核的调用。首个候选错误地将调用放在仅调试模式执行的另一个桌面分支，设备日志为 `claimed=0 active=0`。仅核对函数存在和直接调用函数的主机测试漏掉了这个问题。新版校验已用首包做失败对照。
* 运行时以 `macOS update lookup trial claimed=1 active=1` 和 `event manifests opened=125` 验证启用。在同包新会话复核 `claimed=0 active=0`、`opened=124` 和访达交互。查询、发送权、服务应答和网页正文分开判读，见[设备记录](builtin-apps-26B131.zh-CN.md)。

## 1.0.7 R16 的原生按需启动

这一轮只调整 26B131 精简桌面的启动条件。按 [iDroid 的目录和缓存对照](idroid-macos-architecture.zh-CN.md)筛出 198 项带 Mach 服务的差异，从中选取 124 项。它们在 HSM 中可见、程序存在、独立清单与缓存匹配，在上游两份视图均保留且没有评审所列的五种自动启动条件。只去掉这批任务的 `LaunchEvents`，保留 342 条 Mach 服务声明、程序、运行身份、会话及其他字段。客户端仍可通过原生 launchd 请求服务。没有为 Safari 添加替代实现或新的进程放行规则。

* 新增处理 103 个 LaunchAgent 和 21 个 LaunchDaemon，包括 webprivacyd、Safari.SafeBrowsing.Service 和 biometrickitd。沿用原来的三个设置依赖及其 43 条接口声明。WiFiAgent、powerd、Finder、Dock、Apple 账户与推送保持既有策略。
* 精简桌面仍可见 758 项，其中 752 项找到程序。按原评审的五种条件统计，带触发条件的任务由 373 项降到 249 项。上述 198 项中尚余 74 项。数字只反映清单，不能推算进程减少量。客户端请求、其他唤醒机制和退出后重启仍可能拉起服务。事件驱动的后台功能也可能延迟，尚未逐项验证首次应答和重试。
* [生成工具](../tools/macos/generate_launch_events.py)固定 26B131 缓存和 iDroid `e3aeb396` 的准备代码摘要。[生成表](../kernel/mac_launch_events.inc)只含路径、摘要及编辑位置。运行时不依赖上游仓库或 Python。[处理函数](../kernel/mac_launch_events.h)支持 85 份 XML、39 份二进制清单及二进制汇总缓存。
* [启动准备](../kernel/system_jobs.cpp)在 PID 1 前完成。宿主的私有会话目录按处理后摘要保存只读副本，复用时重新校验，不改导入镜像和用户卷。原来的三个设置依赖及缓存仍持有四个描述符，新增清单按需打开，所有子进程无需各自继承 124 个描述符。路径查询与打开核对同一份文件身份。
* 任一新增原件不匹配、目录不可用或只读副本校验失败，整批退回只有三个设置依赖的视图，原清单与缓存同步保留事件。原四份基础文件也无法准备时，沿用之前的隐藏策略。标准模式、无桌面和独立 XPC 试验不启用这批改动。

### 复现与回退

在 Linux 使用用户提供的 26B131 原始恢复镜像和检出到 `e3aeb396eed1347de1facd94cec3c09043c2ce0e` 的 iDroid 源码目录。需要 C++20、Clang、OpenSSL 开发文件及 debugfs。以下命令在仓库根目录运行，`IMAGE` 指向完整 ext4，`IDROID` 指向上游目录。也可将各命令的 `--ext4 "$IMAGE"` 换成 `--root` 加已提取系统根目录。

```sh
OUT=$(mktemp -d)
python3 -B tools/macos/generate_launch_events.py --ext4 "$IMAGE" --idroid "$IDROID" --output "$OUT/plan.inc"
cmp "$OUT/plan.inc" kernel/mac_launch_events.inc
python3 -B tools/macos/audit_builtin_services.py --ext4 "$IMAGE" --json "$OUT/audit.json"
python3 -B tests/check_launch_snapshots.py --ext4 "$IMAGE"
python3 -B -m unittest discover -s tools/macos -p 'test_*.py'
```

生成结果逐字节一致。[审计](../tools/macos/audit_builtin_services.py)调用 C++ 实现，再独立解析两份视图的完整属性树，82 项依赖检查无新增问题。五种配置下的 4,555 个回退可见性判断和 R14 一致。[隔离测试](../tests/check_launch_snapshots.py)使用 Linux 上的摘要适配器和模拟 PID 1，运行鸿蒙分支的实际文件处理代码。在临时副本上跑过 157 次独立进程，涵盖冷启动、复用、各份清单逐项截断、缺失、软链接、缓存损坏、只读映射、跨 fork 继承及退出清理。测试原件字节保持一致。

### Pro S 核验与下一项服务差异

两次启动都看到了 `macOS launchd event projections=124`、`Settings on-demand providers=3` 和 `launchd open=0/1/2/3`。仅诊断包的 `macOS launchd event manifests opened=124` 统计 PID 1 首次成功打开的不同新增文件，忽略仅查询路径的打开。前两类准备日志单独出现时，不能证明 launchd 已打开清单。[访达和 Safari 实测](builtin-apps-26B131.zh-CN.md)仍记录到网页导航触发宿主终止。

Safari 空窗口期间，接口 6 的查询和无端口回复采样都达到 512。它对应 `com.apple.softwareupdated`。[上游说明](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L703-L715)提到即使静态本地页也会反复查询。HSM [精简策略](../kernel/mac_local_services.h)隐藏了三个固件更新任务，系统镜像由宿主管理。

另在一次性源码目录中，只将 `com.apple.softwareupdated.plist` 纳入上述清单，并令其目录可见性依赖整批准备成功。五种配置里仅四个精简变体各多一个任务，标准模式不变。单独清单和缓存都保留 `com.apple.softwareupdated`、`com.apple.softwareupdated.OSUpdate` 和 `com.apple.sumaccontroller`。总计 125 项、345 条声明，158 次隔离回放通过，回退时该任务仍隐藏，未放开 mobile.softwareupdated 或 suhelperd。**这项对照未进入 R16，未运行更新服务。** 真实服务可能发起更新检查。后续验证需要区分查询取得端口、服务首答、重试是否停止和网页正文是否显示。当前证据无法将系统终止归因于查询失败。

## 1.0.7 R15 的启动依赖和网页进程

沿用 [iDroid 对照评审](idroid-macos-architecture.zh-CN.md)的接口优先方案。PID 1 启动前确定同一份 [LaunchProfile](../kernel/mac_launch_jobs.h)，原始清单、目录枚举和汇总缓存共用同一项按需策略。[四份只读副本](../kernel/system_jobs.cpp)全数成功后才发布，一份失败就关闭已准备的描述符。26B131 的五组可见性逐项核对了 4555 项，结果与 R14 相同。没有额外放行更新、推送或账户任务。

* [线程工作目录](../kernel/path.cpp)区分相对路径、目录句柄与绝对路径，覆盖线程退出、fork 和 exec。文件端口写回失败会释放刚创建的权利。主机复核了连续 256 次错误写回、128 个在用权利、池满和释放后复用。
* [批量网络调用](../kernel/bsd_net.cpp)支持 Darwin 的 `sendmsg_x` 和 `recvmsg_x`。固定本次调用的消息头和向量，最多处理 256 条，首条之后不再阻塞，返回完成的消息数和各条的字节数。真实 UDP 回环测试无法证明 Safari 可以完成 HTTPS 导航。
* [桌面重试](../kernel/preview_login.h)只在 Finder 和 Dock 已就绪、没有活动 GUI 客户端或网页、宿主和来宾采样都有效、普通位置与内存有余量时考虑。首次拒绝须在输入后 2 秒内，第一次独立重试须在首次拒绝后 9 至 15 秒。保留 96 MiB，沿用已有服务位置，不增加总数。两轮诊断未见该分支命中。

### Pro S 容量与错峰试验

R15b 起，本地技术预览模式下，宿主总内存在 20 GiB 至不足 28 GiB 时，[来宾容量](../kernel/mac_host_memory.h)按 4 GiB 投影。commpage、sysctl、HOST_BASIC_INFO 和虚拟内存页数使用同一个比例。这会影响 macOS 报告的内存和依赖容量的应用决策。实际映射、宿主压力采样与鸿蒙应用组上限保持原值。Pro S 实测启动日志为 `visibleMiB=4096 hostMiB=23876`、`ceilingMiB=5120 extraSlots=0`，其中 5120 是 HSM 的内部预算参数，不能用作鸿蒙终止阈值。

只有一个明确归属的 GUI 客户端和一个刚启动的同组页面，且采样完整、有启动预留和余量时，才会[错开第二个 WebContent](../kernel/mac_pressure.h)。时间以首个页面的出生时刻为准，六秒后可释放，首个页面退出可提前复查。网络、GPU 和首个页面不走此分支。等待中的代理仍参与采样，原十秒超时有效。

R15c 在[进程表锁内](../kernel/proc.cpp)检查已挂起的第二个页面，防止同组后续 WebContent 趁其尚无启动时间而先行进入。向 launchd 返回暂忙，由原生服务重试，不延长计时。其他组、旧式等待、已退出或已放行的代理均不触发。用 `python3 tests/check_preview_admission.py` 回放排队 133 毫秒后再次请求、不同归属、提前结束、测量缺失、释放和超时。[实机第二次导航](builtin-apps-26B131.zh-CN.md)已观察到同组等待，随后仍有鸿蒙内存终止事件，网页正文未通过验收。

### R15 诊断复核

用下文 R13 的构建方式开启独立诊断，再把单次会话的日志通过标准输入交给 `python3 tools/macos/summarize_desktop_probe.py`。普通包保持探针关闭。汇总工具只接受六类严格匹配的数字行，保留各分类的采样行数和最大计数，不导出原始行。新增的 `admission` 区分初始位置、备用位置、拒绝与任务创建失败，`fileport` 按错误码记录权利池占用，`service` 区分请求、应答和丢弃的一次性回复权。不能把普通后台服务被限流、查询没有端口或缺少采样直接归因于 Safari。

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
