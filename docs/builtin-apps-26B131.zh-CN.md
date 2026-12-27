# Pro S 内建应用兼容性记录

## 1.0.7 R14 离线候选

保留 [R12 设置依赖和 R13 的独立诊断选项](app-service-compatibility.zh-CN.md)。普通包关闭设置与网络探针以及账户等待探针。未在 Pro S 覆盖，下面 R11 的实机结果只对应当时的候选。

来宾执行 `exec` 时，iKernel 在当前宿主进程切换程序映像，宿主不会代为清除带 `FD_CLOEXEC` 的文件。参考 [iDroid #5351](https://github.com/tiann/iDroid/pull/5351)，[文件记录](../kernel/mac_pipe.h)扩展到通过来宾普通打开、按 ID 打开、复制或设置标志取得的普通文件。执行清理时再次检查文件类型、设备、inode 和当前标志，并跳过运行库保留的描述符。关闭、清除标记、显式继承和成功替换目标时撤销旧记录。未扫描宿主其他文件。

Linux 主机运行了 256 轮成对打开与清理、按 ID 打开、父子进程继承、同一文件号和 inode 的宿主重开，以及成功和失败的 `dup2` 测试。原始 26B131 的四份只读副本也复核了来宾打开的副本可关、保留描述符不受影响。此次沿用现有 0 至 1023 的记录范围，未引入上游的全表扫描，也没有覆盖并发打开中途发生 fork、任意类型的特殊设备、终端会话同步和线程身份传递。

实机仍需复核计算器、文本编辑、活动监视器和终端逐一切换、退出并重开。另看 Safari 正文和系统设置切换，不能从离线文件测试推算实际应用容量或 OOM 改善。

## 1.0.7 R11 启动与重开

2026-12-27，Pro S，26B131，原用户卷、默认分辨率、Vulkan 直显。Apple 推送、扩展应用服务和空闲服务换页均关闭。未调整 OOM 策略、窗口保护线或网页进程预算。

首份 R11 候选依次从程序坞启动活动监视器、计算器、文本编辑和终端。再依次切到文本编辑、活动监视器、终端和计算器，核对前台菜单。保持另外三个应用打开，依次用应用菜单退出一个，再点程序坞重新打开。下表记录首次采到该进程消失、首次采到替代进程的时刻，相对于采样器启动，不能用两列相减计算启动耗时。

| 应用 | 启动和切换时的菜单 | 首次缺席（秒） | 重新出现（秒） | 重开后的结果 |
| --- | --- | ---: | ---: | --- |
| 计算器 | 正确 | 191.7 | 201.8 | 新进程，菜单正确 |
| 文本编辑 | 正确 | 251.9 | 261.7 | 新进程，菜单正确 |
| 活动监视器 | 正确 | 306.4 | 316.4 | 新进程，菜单正确，sysmond 持续运行 |
| 终端 | 正确 | 376.3 | 386.3 | 新进程，菜单正确 |

在 88 次前台采样中，宿主、WindowServer、Dock、Finder 和身份服务的进程号与启动时间保持不变。没有测试文档保存、终端命令或多轮耐久。后续网络调整未改动 iKernel 运行库。最终候选单独复核了计算器启动、退出和访达切换，未在最终包上重复四项全套操作。

另有一次重启停在 launchd，观察到一个已退出未回收的进程。正常停止会话后从工作空间再次启动恢复。最终候选另见程序坞已出现但访达菜单空白，启动并退出计算器后切到访达恢复。未确认原因。

### Safari 分步复测

| 构建 | 实际观察 | 后续 |
| --- | --- | --- |
| R10，换页关闭 | 普通窗口能操作文件菜单，首末两次 Safari 采样相隔约 100 秒，未确认提交网址 | 会话终止，工作空间确认内存退出 |
| 首份 R11 | 普通窗口提交 `example.com`，Safari 显示“未接入互联网”。鸿蒙随后可解析并 ping 通该域名 | 约 124 秒内持续采到 Safari，随后确认内存退出 |
| R11 网络诊断 | 从访达启动，Safari 和网络进程所在的采样路径中有真实网卡、源地址匹配、DNS 和联网标志 | HDC 断开后重新连接时已无宿主，未能关联退出原因 |
| R11 最终候选 | 见 Safari 前台菜单及三个短名相同的 WebKit 进程。未能确认导航或正文 | 会话终止，重新启动后未匹配到内存终止事件，原因未定 |

`com.apple.WebKi` 是多个 WebKit 辅助进程共有的短名称，不能作为网页数量。早期恢复的标签数也不能替代网页正文和交互验收。尚未确认本次[网络交接调整](host-hardware-compatibility.zh-CN.md)能恢复导航。身份服务和商店代理的使用范围见[账户记录](apple-account-compatibility.zh-CN.md)。

## 2026-12-27 多开候选复查

[第六版候选](ohos-desktop-memory-108.zh-CN.md)保留 Safari 声明的 `com.apple.dmd.policy` 提供者。与 1.0.7 基线相比，标准配置的 911 项任务可见性无变动，四种本地配置只新增隐藏三个任务。66 个内建应用均有可执行主程序和 ARM64 切片，52 个设置面板可识别。

| 本地精简模式下的静态检查 | 合计 | 符合条件 | 隐藏 | 可见但有问题 | 未匹配 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 按功能选择的端点 | 149 | 120 | 27 | 2 | 0 |
| 应用 XML 声明的查询 | 1145 | 587 | 314 | 17 | 227 |

在五种配置下逐项复核上述结果，均与 1.0.7 基线一致。服务可见性只说明启动清单和程序满足静态条件，不能推断界面可用性。以下窗口记录来自较早的版本。

## 2026-12-26 实机抽查

适用范围为 HSM 1.0.5、macOS 26B131 和 Pro S。2026-12-26 的八批启动取自同一诊断包 `suit1`。后续单项复测、离线服务检查和性能对照分开计数。**最终候选 `compat26b` 尚未完成实机复测。**

| 检查 | 结果 |
| --- | --- |
| 系统应用及实用工具 | 检出 66 个，包括 18 个实用工具与 App Cryptex 中的 Safari。主程序均有执行位及 ARM64 切片。另找到 9 个一级内嵌 XPC 程序、geod、login、zsh 及 BluetoothUIService 的实际程序。 |
| Pro S 八批启动 | 发起 93 次，取得完整采样 85 次，覆盖 65 个应用。35 个至少一次有普通窗口，17 个进入过前台但没有普通窗口，7 个仅观测到进程存活，6 个未见存活。每个应用只计入到达的最高一档。 |
| 中断 | Safari 两次均在返回进程号后、窗口采样前整包退出。两次上一项 VoiceOver Utility 都未及时退出。还观察到一次启动系统信息时整包退出，后两次系统信息有窗。未取得与原宿主 PID 匹配的明确终止原因。 |
| 原版服务清单 | 487 个 LaunchAgent、424 个 LaunchDaemon，905 个找到可执行程序。6 个未解析到，涉及两个 CVMCompiler 任务、bmehelper、BluetoothUIService、postupgraded 和 cups-lpd。待核对卷映射和链接。 |
| 按功能选择的服务 | 最终代码的 local 策略下，共 149 项。121 项可见且文件和清单检查符合，26 项隐藏，另有 campo 条件启动和 BluetoothUIService 程序路径异常。只有 23 项匹配内核专门调度路径，其余可走原版调度。 |
| 程序声明的查询 | 61 个程序读到 XML 权限槽，43 个声明了全局 Mach 查询。按应用去重的 1145 项中 588 项符合静态条件、313 项隐藏、17 项有条件或文件问题、227 项未匹配全局提供者。未解码 DER。可能存在私有、隐式或别名服务。此统计与功能检查有重叠。 |

## 本轮改动与验收条件

- **活动监视器**。基线启动后约一秒退出。补充 `host_processor_info`、`HOST_CPU_LOAD_INFO` 和 `sysmond` 按需调度后，在 Pro S 看到进程列表、CPU 总体曲线及内存汇总。旧候选中各进程的 CPU 时间、线程和内存仍为零。后续版本复用各进程已有的 3.5 至 4.5 秒错峰自报，仅在近 12 秒有统计请求时额外读取自身的 CPU 和线程信息。仅接受 6 秒内且原授权、来宾 PID、执行版本、宿主 PID 与启动时间仍一致的样本。数值包含运行时开销，私有内存为估计值。下轮需验证进程新增与退出、至少两次刷新和 CPU、内存切换。缺失计数器保留零值。
- **地图**。恢复 CoreLocationAgent 与 Maps.mapssyncd 清单可见性。分次观察到 CoreLocationAgent、geod、mapssyncd、geoanalyticsd 执行，仍缺地图首窗。一次冷启动中同步服务调度比队列工作早约 1 ms，约 10 秒后重试时同次启动的三个名额已满。候选对指定服务唯一、新鲜且通道为空的握手只复检一次，锁外等 1 ms 后重验任务、端口、代次、会话及排队工作。用户域 kvsd 另有请求记录，未给予额外启动名额。下轮从新会话先开地图，再测活动监视器之后打开地图。分别查首窗、瓦片、缩放和定位授权。
- **国际象棋、FaceTime、电话**。把 GamePolicyAgent、gamed 和 CallHistoryPluginHelper 的指定端点限于对应的原版客户端。保留每次启动的共享上限、普通槽位和内存检查。没有新增推送、通话控制、摄像头、麦克风或定位权限。国际象棋观察到过 gamed 获得槽位，未确认棋盘可交互。
- **Safari**。一次中断前，新进程已预留 678444 KiB，超过当时 640 MiB 余量，translationd 仍启动。现为该服务按未测量任务预留 96 MiB，检查原始用量、在途预留和宿主余量。边界用例已通过。尚不能据此确定退出原因。优先单独启动 Safari 观察 60 秒，再对照 VoiceOver Utility 后启动、确认前一项退出后启动和原 60 至 65 号顺序。同步记录宿主 PID、退出原因、进程组去重 PSS、内存压力与页面进程。
- **蓝牙文件交换**。在原版卷核对了缺失的根路径、Info.plist 中的可执行文件名、Bundle ID 和实际文件执行位。仅当 `/System/Library/CoreServices/BluetoothUIService.app/BluetoothUIService` 不存在时，桌面执行解析才改用同一包的 `Contents/MacOS/BluetoothUIService`，继续执行路径和权限检查。静态统计仍列出清单原有异常。未获得硬件访问或传输结果。
- **无线网络**。见[宿主硬件](host-hardware-compatibility.zh-CN.md)。只读连接详情位于鸿蒙应用的会话设置和运行配置中。来宾 Wi-Fi 面板未验证能显示网络名称。测试不得改变宿主网络。
- **性能**。见[同轨迹拖动对照](ohos-pros-graphics-architecture.md)。结合应用启动复测时沿用 Vulkan、1920×1280 和 8 ms 输入，分开统计首次出窗、交互、图形回退与内存峰值。调度探针和批量启动助手已从交付候选中移除。

## 候选包与采样版本

| 用途 | Pro S 内测 HAP 的 SHA-256 | 验证情况 |
| --- | --- | --- |
| 八批窗口抽查 suit1 | `3e433d73c70d5cdcaff496b2167df01b7bed9f972bd1536fc7140d926fee4001` | 批测用，包含测试代码 |
| 单项诊断 app5 | `f3969f1b74ea7fee786e24e378b6515d13c514f9d76ab1b183c6ba27a818a27e` | 核对过指定设备签名和安装后五项权限。活动监视器获授权后仍未取得其他进程的统计数据 |
| 合并候选 compat26b | `1f073d30b8e437dbe4c19942f6ec66bde6ce557554e421882ee57ef4849a2717` | 离线验签及升级检查通过，沿用上行 Profile。进程自报、握手复检、翻译预算和蓝牙兼容路径需同包复测 |

## 如何复核

使用本地原版系统镜像，运行下列只读检查。报告保留每个应用的服务来源、候选提供者、五套过滤结果和可执行文件状态。工具不会启动应用或读取用户数据卷。运行态字段保留为 `unverified`。

```bash
python3 -B tools/macos/audit_builtin_apps.py --ext4 /path/to/full-restore-26B131.ext4 --json builtin-apps.json
python3 -B -m unittest discover -s tools/macos
bash tests/host.sh
```

## 逐项窗口采样

每次打开从步骤 1 开始，至同一批次、同一宿主及记录进程的下一次步骤 1 截止。同一应用按顺序出现唯一的步骤 4 和 5 才计为有效。Maps、Activity Monitor、Safari 计划等待 13 秒，其余应用 6 秒。只统计屏幕上属于该进程、普通层、非透明且至少 80×60 的窗口。无窗可能是工具即时退出或启动较慢。该检查不验证交互或服务功能。

“上一项仍存活”表示上一轮采样约 1.5 秒后的退出检查仍见上一应用存活。NSWorkspace 错误字段为错误码取负后的低 12 位，进程字段也只保留低 12 位，4095 不作为已确认的进程号。服务列沿用原版静态抽查，省略 com.apple. 前缀。隐藏和条件标记描述配置，不能推断实际调用或启动结果。

| 编号 | 应用 | 有效/尝试 | 采样判定 | 记录说明 | 关联服务 | 功能边界 |
|---:|---|---:|---|---|---|---|
| 0 | App Store | 1/1 | 0 窗，前台，存活 | — | ak.auth.xpc、appstoreagent.xpc、appstored.xpc | 浏览和下载需要网络，购买需 Apple 账户。 |
| 1 | Apps | 1/1 | 0 窗，非前台，未见存活 | 进程字段 4095，上一项仍存活 | dock.launchpad、lsd.open | 检查启动台能否显示并打开另一个应用。 |
| 2 | Automator | 1/1 | 2 窗，前台，存活 | — | coreservices.appleevents、tccd | 运行工作流时可能需要自动化授权。 |
| 3 | Books | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | iBooks.BookDataStoreService、ibooks.BLService | 检查本地书库。商店下载另需网络，部分内容需要账户。 |
| 4 | Calculator | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | pasteboard.1、ManagedSettingsAgent（隐藏） | 检查复制计算结果。受管理设置属于可选策略查询。 |
| 5 | Calendar | 2/2 | run1 1 窗，前台，存活<br>run2 0 窗，非前台，存活 | — | CalendarAgent、communicationtrustd.service | 检查日历数据库和邀请。远程日历需配置账户。 |
| 6 | Chess | 3/3 | 0 窗，前台，存活 | run2 上一项仍存活 | windowserver、GamePolicyAgent.daemon、gamed | 检查本地对弈。联机需 Game Center 账户。 |
| 7 | Clock | 2/3 | 1 窗，前台，存活 | run1 缺步骤 4、5，上一项仍存活<br>run2 上一项仍存活<br>run3 上一项仍存活 | MobileTimer.timerserver、MobileTimer.alarmserver | 检查计时器和闹钟。后台提醒需另测。 |
| 8 | Contacts | 2/2 | 1 窗，前台，存活 | — | contactsd.persistence、AddressBook.abd | 检查本地联系人。同步需配置账户。 |
| 9 | Dictionary | 1/2 | 1 窗，前台，存活 | run2 缺步骤 4、5 | mobileassetd | 检查已下载的词典。新增词典需联网。 |
| 10 | FaceTime | 1/1 | 0 窗，非前台，存活 | — | callkit.service（隐藏）、CallHistoryPluginHelper、cameracaptured（隐藏）、audio.coreaudiod | 通话需激活服务、网络、麦克风，视频另需摄像头。 |
| 11 | FindMy | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | findmy.findmylocate.locationservice（隐藏）、findmymacd（隐藏）、CoreLocation.agent | 查找功能需账户、网络、定位授权及兼容设备。 |
| 12 | Font Book | 1/1 | 1 窗，前台，存活 | — | ATS.FontValidator、FontWorker | 检查字体预览和验证。 |
| 13 | Freeform | 1/1 | 0 窗，前台，存活 | — | synapse.DocumentWorkflowsService、cloudd | 检查本地白板及链接。协作需 iCloud。 |
| 14 | Games | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | gamed、GameController.gamecontrollerd.app | Game Center 需 Apple 账户，手柄需输入桥接。 |
| 15 | Home | 1/1 | 0 窗，非前台，未见存活 | — | homekit.xpc | HomeKit 需账户及已配对的配件。 |
| 16 | Image Capture | 1/1 | 1 窗，前台，存活 | — | icdd（隐藏） | 采集需连接扫描仪或相机。 |
| 17 | Image Playground | 1/1 | 0 窗，非前台，存活 | — | imageplaygroundd.onDemandImageRequesterService、modelmanager（隐藏） | 生成需受支持的硬件、地区及已安装的模型。 |
| 18 | Journal | 2/2 | 1 窗，前台，存活 | run3 上一项仍存活 | modelmanager（隐藏）、cloudd | 检查本地条目。模型建议和云同步是附加功能。 |
| 19 | Mail | 2/2 | 0 窗，前台，存活 | — | email.maild、accountsd.accountmanager | 更新邮箱需账户和网络。 |
| 20 | Maps | 2/2 | 0 窗，前台，存活 | 上一项仍存活 | CoreLocation.agent、locationd.desktop.registration、frontboard.systemappservices、geoanalyticsd、kvsd、Maps.MapsSync.cache、Maps.MapsSync.service、Maps.MapsSync.store、Maps.MapsSync.xpc | 地图数据需联网。定位需授权和硬件支持，个人同步可选。 |
| 21 | Messages | 2/2 | 0 窗，前台，存活 | 上一项仍存活 | imagent.desktop.auth、identityservicesd.nsxpc.auth、apsd（隐藏） | 需账户激活和网络，推送需另测。 |
| 22 | Mission Control | 2/2 | 0 窗，非前台，未见存活 | 进程字段 4095，上一项仍存活 | dock.spaces、windowserver | 检查空间和窗口切换，需要 Dock 正常工作。 |
| 23 | Music | 1/2 | 0 窗，前台，存活 | run3 缺步骤 4、5 | amp.library、amp.SystemPlayer、audio.coreaudiod、mediaremoted.xpc（隐藏） | 检查本地播放。流媒体需账户、网络和内容授权。 |
| 24 | News | 1/1 | 0 窗，前台，存活 | 上一项仍存活 | newsd.feed | 订阅源需要联网及受支持地区，部分内容需订阅。 |
| 25 | Notes | 1/1 | 2 窗，前台，存活 | 上一项仍存活 | synapse.DocumentWorkflowsService、notes.exchangenotesd、cloudd | 检查本地笔记和链接。Exchange、iCloud 同步可选。 |
| 26 | Passwords | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | securityd.xpc、CoreAuthentication.agent | 钥匙串需用户认证。同步需账户。 |
| 27 | Phone | 1/1 | 0 窗，非前台，存活 | — | callkit.service（隐藏）、CallHistoryPluginHelper、callhistoryd.service | 通话需兼容并已配对的手机和网络。 |
| 28 | Photo Booth | 1/1 | 0 窗，前台，存活 | 上一项仍存活 | cameracaptured（隐藏）、tccd | 采集需摄像头及授权。 |
| 29 | Photos | 1/1 | 0 窗，前台，存活 | 上一项仍存活 | photos.service、cloudphotod | 检查本地图库。iCloud 照片另测。 |
| 30 | Podcasts | 1/2 | 2 窗，前台，存活 | test3 缺步骤 4、5，上一项仍存活 | audio.coreaudiod、mediaremoted.xpc（隐藏）、nsurlsessiond | 检查音频和远程控制。订阅源需联网。 |
| 31 | Preview | 1/1 | 0 窗，前台，存活 | 上一项仍存活 | synapse.DocumentWorkflowsService、FileCoordination、revisiond（隐藏） | 检查打开文档和添加链接。版本历史可选。 |
| 32 | QuickTime Player | 1/1 | 0 窗，非前台，存活 | — | audio.coreaudiod、replayd（隐藏）、tccd | 检查播放。录屏需单独授权。 |
| 33 | Reminders | 1/1 | 0 窗，非前台，存活 | 上一项仍存活 | remindd、usernotifications.coreservice | 检查本地提醒及通知。同步需账户。 |
| 34 | Shortcuts | 1/1 | 2 窗，前台，存活 | 上一项仍存活 | linkd.registry、siriactionsd.xpc | 自动化动作可能需要分别授权。 |
| 35 | Siri AI | 1/1 | 0 窗，非前台，未见存活 | NSWorkspace 报错（字段 3840），上一项仍存活 | campo（条件）、modelmanager（隐藏）、assistant.client（隐藏） | 需对应功能开关、受支持语言及模型。远程请求需联网。 |
| 36 | Siri | 2/2 | 0 窗，非前台，存活 | — | siri.invoke（隐藏）、assistant.client（隐藏） | 语音输入需麦克风及授权。需配置 Siri。 |
| 37 | Stickies | 2/2 | 2 窗，前台，存活 | 上一项仍存活 | pasteboard.1、applespell | 检查粘贴和拼写检查。 |
| 38 | Stocks | 2/2 | 2 窗，前台，存活 | — | nsurlsessiond、newsd.feed | 行情及新闻需联网，可能受地区限制。 |
| 39 | System Settings | 1/2 | 1 窗，前台，存活 | recover05 缺步骤 4、5，上一项仍存活<br>recover06 上一项仍存活 | pluginkit.pkd、linkd.registry、ak.auth.xpc | 检查设置扩展发现。账户与硬件面板需分别验证。 |
| 40 | TV | 1/1 | 0 窗，前台，存活 | — | watchlistd.xpc、audio.coreaudiod、mediaremoted.xpc（隐藏） | 检查待播列表和媒体控制。流媒体需账户、网络和内容授权。 |
| 41 | TextEdit | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | FileCoordination、revisiond（隐藏） | 检查本地文档打开与保存。版本历史可选。 |
| 42 | Time Machine | 1/1 | 0 窗，非前台，未见存活 | 进程字段 4095 | backupd.session.xpc（隐藏） | 需已配置的备份目标。 |
| 43 | Tips | 1/1 | 1 窗，前台，存活 | — | tipsd、helpd | 检查提示与帮助。在线内容需网络。 |
| 44 | VoiceMemos | 1/1 | 0 窗，前台，存活 | — | voicememod.xpc、audio.coreaudiod、tccd | 录音需麦克风及授权。 |
| 45 | Weather | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | weatherd.weatherkit、CoreLocation.agent | 预报需网络，当前位置需定位授权。 |
| 46 | iPhone Mirroring | 1/1 | 1 窗，前台，存活 | — | ensemble、RemoteDisplay（隐藏）、mediacontinuitykit.coex | 需配对的兼容 iPhone、账户及无线硬件。 |
| 47 | Activity Monitor | 1/1 | 1 窗，前台，存活 | — | sysmond | 检查进程列表和采样，需内核任务统计。 |
| 48 | AirPort Utility | 1/1 | 1 窗，前台，存活 | — | corewlan-xpc | 需无线网络及 AirPort 基站。 |
| 49 | Audio MIDI Setup | 1/1 | 1 窗，前台，存活 | — | audio.coreaudiod、midiserver | 枚举需真实或虚拟音频和 MIDI 设备。 |
| 50 | Bluetooth File Exchange | 1/1 | 0 窗，前台，存活 | — | bluetooth.xpc、BluetoothUIService（条件） | 需蓝牙控制器和对端设备。界面辅助程序的路径另有异常。 |
| 51 | ColorSync Utility | 1/1 | 1 窗，前台，存活 | — | colorsyncd | 检查 ICC 配置文件与显示器支持。 |
| 52 | Console | 1/1 | 1 窗，前台，存活 | — | logd.realtime、diagnosticd | 日志访问受权限限制。 |
| 53 | Digital Color Meter | 1/1 | 0 窗，前台，存活 | — | CoreDisplay.master、tccd | 需读取屏幕像素。 |
| 54 | Disk Utility | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | storagekitd、DiskArbitration.diskarbitrationd | 卷检查需要受支持的虚拟磁盘。未测试写入。 |
| 55 | Grapher | 1/1 | 1 窗，前台，存活 | — | windowserver、pasteboard.1 | 检查本地图形绘制和复制。 |
| 56 | Magnifier | 1/1 | 0 窗，前台，存活 | — | cameracaptured（隐藏）、accessibility.AXVisualSupportAgent | 采集需摄像头和辅助功能支持。 |
| 57 | Migration Assistant | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | installandsetup.systemmigrationd.SelectSource | 需迁移源、管理员权限及受支持目标。未执行迁移。 |
| 58 | Print Center | 1/1 | 0 窗，非前台，存活 | — | printtool.agent、printtool.daemon | 需已配置的打印机及打印队列。 |
| 59 | Screen Sharing | 1/1 | 1 窗，前台，存活 | 上一项仍存活 | screensharing.agent（隐藏）、RFBEventHelper、screensharing.server（隐藏） | 需远端设备及授权。接收端和发起端分开验证。 |
| 60 | Screenshot | 3/3 | 0 窗，非前台，未见存活 | 进程字段 4095 | screencaptureui、windowserver | 截图和录制需窗口服务及相应权限。 |
| 61 | Script Editor | 3/3 | 1 窗，前台，存活 | — | coreservices.appleevents、tccd | 跨应用控制需自动化授权。 |
| 62 | System Information | 2/3 | 1 窗，前台，存活 | recover06 缺步骤 4、5，未见打开回调 | systemprofiler | 硬件清单取决于虚拟设备支持。 |
| 63 | Terminal | 2/2 | 1 窗，前台，存活 | — | pasteboard.1 | 需伪终端和登录 shell。粘贴板可选。 |
| 64 | VoiceOver Utility | 2/2 | recover10 0 窗，非前台，存活<br>last10 0 窗，前台，存活 | — | VoiceOver.startup、speech.synthesis.ScreenReaderPort、audio.coreaudiod | 语音反馈需辅助功能、语音资源及音频。 |
| 65 | Safari | 0/2 | 未完成 | 缺步骤 4、5，上一项仍存活 | Safari.History.Service、Safari.SafeBrowsing.Service、webprivacyd | 浏览需 WebKit 子进程、网络和 TLS。历史与安全浏览另测。 |

完整采样中有 44 次出现窗口。1 次打开回调报错，37 次启动前上一项仍存活。重复采样结果不同的应用包括 Calendar、VoiceOver Utility。
未归入任何启动段的步骤 4 和 5 各有 1、1 条，均未计入。逐次记录及来源行号见 [逐次采样 CSV](builtin-app-attempts-26B131.csv)。
