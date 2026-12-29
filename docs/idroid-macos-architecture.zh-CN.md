# HSM 与 iDroid 的 macOS 兼容性评审

2026-12-29 · 26B131 · HarmonyOS HSM 1.0.7 · 源码和未签名内测候选 R75 · Pro S 实测 R75

实机结果见[服务启动与 DNS 交接](app-service-compatibility.zh-CN.md)及 [Pro S 首次导航](builtin-apps-26B131.zh-CN.md)。原评审的 198 项触发条件差异已处理 124 项。下文保留 [R14 复核基线](idroid-macos-26B131.json)，[R39 清单差异](idroid-macos-launch-26B131-r39.json)单列。

## R75 的压力通知与后台服务

参照 [iDroid e4d1fbb7 的内存控制](https://github.com/tiann/iDroid/blob/e4d1fbb728fe6088b3da46c5a767616730c32046/kernel/proc.cpp#L2678-L2746)，[来宾查询](../kernel/ipc.cpp)共享同一份有效期两秒的压力采样。无效读数不覆盖新鲜样本，也不刷新旧时间戳。压力下将来宾可用比例提示限制在 20% 以内，显式严重通知时至多 11%，更低的实测值照常返回。相应的 sysctl、单独的比例查询及任务通知按同一压力等级解释。精确可用字节仍参考宿主 MemAvailable 和调用进程 RSS，未把提示比例换算成硬额度。MemFree 不再用作 MemAvailable 缺失时的替代值。

[服务活动计时](../kernel/mac_memory_priority.h)从首次跟踪或最后一个忙碌标记解除时开始。本人和外部忙碌标记都能阻止空闲提示，重复登记和清除启动标志保留原始空闲时间。普通服务至少空闲 60 秒，延迟标记有效时至少 120 秒。启动、关机、保护性断言、交互应用及未声明 IdleExit 的服务仍受保护。此处仅允许已订阅的服务自行清理缓存，未启用自动退出或主动换页。

[网页进程池提示](../kernel/mac_pressure.h)在 Pro S 的提前提醒分支允许每 40 个进程有一个未知样本。先扣除所有缺失项的估算量，预留不能触发提示。当有缺项时，必须通过[进程账本](../kernel/mac_task_memory.h)核实唯一图形客户端及至少两个稳定的内容进程，匹配 PID、启动时间、exec 代次、内容进程的出生时间及最近 6 秒的匿名页记录。重复提示沿用冷却期。R74 的 181/182 和 181/185 两组总量在构造的有效归属条件下通过回放，无法从旧日志恢复当时完整的客户端身份。R75 实机有 7 次已订阅的提前提示，7 次缺项均为零。未验证真机命中带缺项的路径。

整批通过 35 个 C++ 单测、29 组集成、3 个脚本、143 个 Python 测试、Go、9 组 Node、2 个 ETS 和 25 个 ARM64 源文件检查。压力采样、内存状态和进程优先级各重复 12 轮 UBSan，压力采样同时启用 ASan。未签名包相对 R74 只改变两个原生运行库，签名后 59 个原有条目逐一相同。上机后补充的只读主机采样工具另跑 13 项内存工具测试，与打包时的测试有重叠。分派入口与 [R74 清单](idroid-macos-dispatch-r74.json)一致。

本次未改变启动门槛、WebKit 预热、GPU 路径或 launchd 清单。最后一次 WebContent 请求的账本为 3744832 KiB，折合 3657.1 MiB，181 个进程全部测得，已有 3 个同属内容进程，最新一个已超过 3 秒。此时[普通重叠保护](../kernel/proc.cpp)在 181 个进程时要求达到 3968 MiB，[本地紧张状态下的重检](../kernel/mac_pressure.h)在新进程超过 3 秒后也要求 3968 MiB。日志为 `delay=0 recheck=1 room=1 navigation=0`。这只确认请求通过了该处判断，未确认新进程完成启动或哪一次分配触发了系统终止。

## R74 的内存回收、进程切换和服务启动

这一批合并成一个包验证。原有 [IPC 观察线程](../kernel/ipc.cpp)在采样到期时优先处理通知，忙时最多保留一次回收机会。在同一队列仍有效、压力持续且通知已处理完时补做一次。压力通道断开或压力解除会取消补做，无需新增轮询、线程或延后下一次采样。

每个受管[回收队列](../kernel/mac_reclaim.h)按注册顺序分配代次。旧映像的线程拿到锁后会复核退出标记，不能在 exec 后登记、刷新或记账到新映像。批量同步刷新部分完成后出错，已完成的字节留给下一次成功的记账调用，只结算一次。[后台回收](../kernel/vm.cpp)只处理能证明仍属于本进程的私有可写匿名映射。在映射锁内再次检查变更序号与范围。遇到竞争、映射已被替换或归属不明，保留队头给应用同步处理。撤销映射成功后才更新地址位图与分配游标。

参照 [iDroid e4d1fbb7](https://github.com/tiann/iDroid/commit/e4d1fbb728fe6088b3da46c5a767616730c32046)补上 [PSFA_FILEPORT_DUP2](../kernel/mac_spawn_files.h)。服务可以接收调用方通过 Mach 文件端口交给它的套接字。父进程只解析发送权并记录代次，子进程取出描述符、确认完成才让父进程返回。沿用 HSM 的[描述符队列](../kernel/mac_fileport.h)、路由套接字身份校验和启动结果通知。SETEXEC 直接接收到目标位置，避免关闭临时副本导致 POSIX 文件锁丢失。文件端口未携带可验证的来宾目录路径，后续 FCHDIR 仍会返回 ENOTSUP。

主机回归通过 35 个单测、29 组集成、3 个脚本、141 个 Python 测试、9 组 Node 脚本、Go、2 个 ETS 文件和 25 个 ARM64 源文件语法检查。[回收](../tests/integration/mac_reclaim.cpp)、[映射](../tests/integration/mac_vm_mapping.cpp)、[IPC 与套接字回显](../tests/integration/mac_port_events.cpp)、[启动文件操作](../tests/integration/mac_spawn_files.cpp)各重复 12 轮 UBSan，回收组同时启用 ASan。IPC 用例使用真实队列、fork 和进程间记录锁，网络描述符的关闭与复制使用测试替身。未观察到真机 launchd 调用该动作的次数。

两个运行库都含新增的回收和文件端口处理路径。包内 59 项中只有这两个库相对 R73 改变。[分派差集](idroid-macos-dispatch-r74.json)沿用 4f4802b1 基准，BSD 351/356、Mach 52/52、MIG 93/99。入口存在仍可能返回不支持。此次补的是已有入口下的行为，未改变鸿蒙内存配额。Pro S 双窗口下仍有宿主 OOM，详见[实测](builtin-apps-26B131.zh-CN.md)。

## R73 的桌面延迟回收

将终端已有的回收队列接入启用本地服务、内存采样、私有映射跟踪与虚拟显示的鸿蒙桌面。保留终端与诊断路径。分配器撤销队尾时缩短已声明的范围，再核对队尾。MIG 4828 在 IPC 锁内核验任务端口与查询权限，fork 发布私有副本，exec 清除旧登记。在宿主压力下，每次空闲处理至多四项、16 MiB，通过 mincore 统计处理前后的驻留页变化。[分派差集](idroid-macos-dispatch-r73.json)沿用 4f4802b1 基准。

Pro S 确实执行了回收。首轮累计观测到的驻留量下降为 28.75 MiB，队列申报量为 126512 KiB。两个数都不能用来推算可多开几个应用。后续 R74 启动时收到了与 R73 宿主 PID 和时间吻合的系统 OOM 通知。

## R72 的 GPU 表面延迟挂接

按 [iDroid adfd4294](https://github.com/tiann/iDroid/commit/adfd42943a4b0324bbbbcceb77a906b60a5ec1a3) 的协议，先协商能力与预算，再用 [SEEK_DATA](../gpu/host/surface_pages.hpp) 确认整个 memfd 区间为空洞。只有可缓存且尚无 CPU 写入的表面才可延后挂接。收到明确拒绝可退回普通页记录。写锁、回读或最后释放需要实际页时，[GPU 宿主](../gpu/host/gpu-host.cpp)先挂接并核对回包与代次。失败时保留引用，防止复用未同步的脏页。保留鸿蒙 GPU 直显、短时限回读、提交顺序、页固定与任务清理，CPU 写入标记放在状态页中。

[真实 memfd 与协议](../tests/integration/mac_gpu_surface.cpp)和 [IOSurface 测试](../tests/integration/mac_iosurface.cpp)各用 ASan 和 UBSan 重复 12 轮。35 个单测、29 组集成、3 个脚本、141 个 Python 测试、9 组 Node、Go 和 25 个 ARM64 源文件语法检查通过。核对 SDK 26 的 GPU 库确有 lseek 与挂接路径。相对 R71 仅三个原生库改变。[分派差集](idroid-macos-dispatch-r72.json)仍以 4f4802b1 为基准，GPU 单独对照上面提交。

Pro S 实测协商值 6076 MiB 是图形后端预算。创建和挂接的累计计数先后为 32/11 与 64/42，无法据此换算驻留量或节省字节。双窗口与重开通过，第三个无痕标签显示后发生宿主 OOM，详见[实测](builtin-apps-26B131.zh-CN.md)。

## R71 的命名内存对象归属

按 [iDroid 4f4802b1 的 ABI 用例](https://github.com/tiann/iDroid/blob/4f4802b1ea19e60b87c47334b82db0a88f68380a/tests/abi/memory_entry_ownership.c)补上 [MIG 4902](../kernel/mig.cpp)。可清除或显式标记的命名对象记录类别，子视图沿用原对象类别。普通对象和普通区域不能借这条接口声明归属。跨任务、网络类别和非零标志需要只读系统映像中明确的布尔授权。任务端口和身份令牌在 IPC 锁内核对，槽位复用后旧令牌失效。保留 HSM 的端口引用、映射保护上限和原有回收顺序。与上游一致，这里校验的是请求条件，鸿蒙内存记账没有转移。

[映射测试](../tests/integration/mac_vm_mapping.cpp)覆盖原始消息布局、错误顺序、授权类型、对象复用和最后引用释放，另用 UBSan 重复 12 轮。[IPC 测试](../tests/integration/mac_port_events.cpp)覆盖任务销毁和槽位复用。35 个单测、29 组集成、3 个脚本、141 个 Python 测试、9 组 Node 脚本、Go 和 24 个 ARM64 源文件语法检查通过。[分派差集](idroid-macos-dispatch-r71.json)仍以 4f4802b1 为基准，BSD 351/356、Mach 52/52、MIG 93/99，只表示入口。未确认真机调用 4902 的次数。Pro S 在发布 commpage 时读到总数 14，按调频策略分为 10 和 4，保留 4 GiB 来宾可见内存。

## R70 的处理器分组

[处理器分组](../kernel/cpu_topo.h)基于 iDroid 4f4802b1。启动时一次读取调频策略，使用同一频率来源。数据缺失、重叠或覆盖不完整时返回一组。hw.perflevel、两个 commpage 别名、Mach 处理器查询和工作队列并行度共享结果。保留原有 OID，第二组的 OID 追加在末尾。鸿蒙 TPIDR_EL0 保存宿主 TLS，不能照搬上游的 ThreadHost 指针偏移。共享缓存中读当前 CPU 编号的路径仍有固定值。

[测试](../tests/integration/mac_memory_status.cpp)用 14 核模拟输入检查 8+6 分组、单组、异常回退、名称和编号查询，并在 ASan 和 UBSan 下重复 12 轮。35 个单测、29 组集成、3 个脚本、141 个 Python 测试、9 组 Node 脚本、Go 和 23 个 ARM64 源文件的语法检查通过。[分派差集](idroid-macos-dispatch-r70.json)未变。Pro S 上 R70 未采集到实际分组，不能把模拟值当成设备结果。双窗口仍有宿主 OOM。

## R69 的 Darwin 线程策略与工作队列

原先 bsdthread_ctl 固定返回 0，设置策略后读取仍为默认值。这一版沿用 [iDroid 的优先级解码](../kernel/qos_nice.h)，把并行度查询、SET_SELF、凭据和 [Mach 策略消息](../kernel/mig.cpp)接到当前映像的线程标识。普通线程使用创建参数，GUI 主线程使用启动请求的应用类型。[复用工作线程](../kernel/threads.cpp)进入新任务时重新设置策略，保持对 libdispatch 报告的原始类别，临时优先级提升仅影响调度。保留 HSM 原有的协作线程、空闲回收、工作循环、事件和图形路径。

[宿主调度](../kernel/mac_qos.h)只允许线程自己提交可恢复的 nice 提示，未申请硬实时或改变系统权限。跨线程提示在目标下一次系统调用返回时生效。硬实时约束仍返回默认值。暂未实现全部 QoS_OVERRIDE 系列命令或性能核分层。构建时曾把 VM 请求上限从 76 放宽到 80 字节，原有用例发现异常后已把 VM 和策略消息分开校验，重新通过全部回归并重新打包。

[策略测试](../tests/integration/mac_thread_policy.cpp)校验 3616、3617、3618、3624 的实际消息布局，使用替代的线程和处理器集合查询，模拟宿主调度。[工作队列测试](../tests/integration/mac_worker_exec.cpp)使用真实 IPC 凭据和 128 次线程复用。两组在 ASan 和 UBSan 下各追加 12 轮。R69 通过 35 个主机单测、29 组集成、3 个脚本、141 个 Python 测试、9 个 Node 脚本、Go 测试、22 个 ARM64 源文件语法检查与双库构建。[分派记录](idroid-macos-dispatch-r69.json)为 BSD 351/356，Mach 52/52，MIG 92/99。仍需核对内存对象归属、线程创建和终止、继承策略、启动服务差异。真机上有一次确定的宿主 OOM 和一次单窗口两站成功，详见[内置应用记录](builtin-apps-26B131.zh-CN.md)。

## R67 和 R68 的跨进程同步与共享内存

[R67](idroid-macos-dispatch-r67.json) 的 [SysV 信号量](../kernel/sysv_sem.cpp)和 [R68](idroid-macos-dispatch-r68.json) 的[共享内存](../kernel/sysv_shm.cpp)参照 iDroid 4f4802b1 的同名模块，使用来宾进程号、有效用户和组、对象代次与进程退出回调。未使用宿主的 SysV IPC 命名空间。权限检查尚未覆盖附加组。

* 信号量最多 128 组，每组 64 项，一批最多 32 个操作。整批成功后才修改值。进程退出归还 SEM_UNDO，删除集合唤醒等待者。[测试](../tests/integration/mac_sysv_sem.cpp)包含 16 个子进程、阻塞、集合删除、旧标识符和撤销上限。
* 共享内存最多 128 段，每段上限 256 MiB，共 2048 个挂接位置。后备文件在本次开机的私有目录中。映射通过 HSM 的 16 KiB 来宾页分配器，保留只读权限上限。删除段后拒绝新挂接，仍在使用的映射可以继续读写。fork 继承挂接，失败则回滚。spawn 不继承，exec 和退出归还计数。普通进程没有挂接时不进入共享表查询。地址被覆盖时撤销旧记录，防止后续 shmdt 释放新映射。部分覆盖也会撤销整条挂接记录，剩余页由 munmap 或换映像回收。未验证并发覆盖同一地址和分离的所有时序。
* [共享内存测试](../tests/integration/mac_sysv_shm.cpp)使用实际映射、10 个子进程、满表回退和替换页存活检查。固定的来宾地址与 x86-64 ASan 的影子区重叠，此项用 UBSan 重复 12 轮。信号量另用 ASan 与 UBSan 重复 12 轮。

R68 通过 35 个单测、28 组集成、3 个脚本、141 个 Python 测试、9 个 Node 脚本、Go 测试和 22 个 ARM64 源文件的诊断构建语法检查。两个运行库都核对过 262 至 265 的四个实现符号。相对 R60 只有这两个运行库变化。BSD 351/356，Mach 52/52，MIG 91/99 是同名分支统计，不代表应用兼容率。R67 和 R68 未在 Pro S 上运行。

## R65 和 R66 的信号、计时和审计会话

[R65](idroid-macos-dispatch-r65.json) 之前，普通 sigsuspend 会永久等候，sigwait 未取得信号就返回成功。[来宾信号队列](../kernel/mac_async_signal.h)连接本进程发给自己的信号、进程内线程端口和 AIO 的单次或整批完成通知。普通信号合并，sigwait 只消费一份，sigsuspend 的临时掩码在 sigreturn 恢复。保留 [PTY 子进程等待](../kernel/trap.cpp)、Mach 异常优先顺序和鸿蒙信号栈。fork 不继承待处理信号和定时器。计时器使用单调时间、进程用户 CPU 时间或进程总 CPU 时间，未在宿主安装新的信号处理器。

与[上游](https://github.com/tiann/iDroid/blob/4f4802b1ea19e60b87c47334b82db0a88f68380a/kernel/signals.cpp)仍有差异。回调在系统调用返回时投递，计时器也会在等待信号期间检查。长时间纯计算或阻塞于其他系统调用时可能延迟。没有把全部跨进程信号、子进程退出或系统调用自动重启接入这条路径。AIO 仍由调用线程执行，不支持 SIGEV_THREAD。

[R66](idroid-macos-dispatch-r66.json) 使用[现有进程和审计会话表](../kernel/mac_audit_identity.inc)，保留已设置的身份、权限检查和进程映像代次。一次有效的审计用户变更向 OpenBSM 会话设备发送一次通知，非特权调用方读取自身审计信息时隐藏掩码。按 [XNU 的 auditpinfo_addr_t](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/bsm/audit.h) 返回 56 字节，标志偏移为 48。审计轨迹关闭，保留权限和长度检查，不保存用户记录。[系统事件](../kernel/mac_audit.h)按 64 和 96 字节上限校验两段文本，内容不写日志。

[信号测试](../tests/integration/mac_signal_frame.cpp)覆盖 32 组双等待者、取消、复原向量寄存器和三类计时器。[审计测试](../tests/integration/mac_audit.cpp)使用小型进程表、生产代码的审计会话读写和事件编码，8 个子进程竞争设置一次身份。R66 在 ASan 和 UBSan 下各追加 20 轮和 16 轮。分派统计为 BSD 344/356，Mach 52/52，MIG 91/99。这两版未在设备上验证启动行为，也没有用于判断 Safari 联网或 Apple 账户的结果。

## R61 至 R64 的进程资源、文件和完成通知

本轮对照 [iDroid 4f4802b1](https://github.com/tiann/iDroid/commit/4f4802b1ea19e60b87c47334b82db0a88f68380a)。[R64 分派记录](idroid-macos-dispatch-r64.json)中同名 BSD 入口 337/356，Mach 52/52，MIG 91/99。这里只能说明源码里有对应分支，有些分支会拒绝部分操作。剩余差异还包括信号和计时、审计、SysV 共享内存和信号量、线程控制和内存对象归属。启动服务的 74 项触发条件和 82 项可见性差异另计。

* [R61](idroid-macos-dispatch-r61.json) 在 [IPC 层](../kernel/ipc.cpp)补充 Mach 端口类型、名称空间、处理器集合和任务、线程统计。沿用现有权限和名称表，来宾不能取得宿主地址。[集成测试](../tests/integration/mac_port_events.cpp)覆盖 520 个名称、跨任务和失效端口、复用、64 次取消和返回缓冲区不可写。
* [R62](idroid-macos-dispatch-r62.json) 的 [sendfile](../kernel/mac_sendfile.h) 用 64 KiB 分块传输，支持文件偏移、首尾向量、部分进度和超时。阻塞时释放事件锁，不为每个传输保留额外的文件描述符。[测试](../tests/integration/mac_sendfile.cpp)覆盖超过 5 GiB 的偏移、描述符替换及进程切换。
* [R63](idroid-macos-dispatch-r63.json) 补充扩展文件创建、目录、FIFO、权限及掩码，继续执行只读卷、设备目录和内部描述符限制。对已有文件使用 O_CREAT 不再重复修改权限。带非空 ACL 的操作返回 ENOTSUP。见[卷与文件测试](../tests/integration/mac_openbyid_handlers.cpp)。
* R64 的 [AIO](../kernel/mac_aio.h) 参照[上游实现](https://github.com/tiann/iDroid/blob/4f4802b1ea19e60b87c47334b82db0a88f68380a/kernel/bsd_aio.cpp)，由调用线程执行普通文件读写和同步，结果由 aio_return 消费。每进程 256 项，列表最多 16 项，先整体校验和预留，再执行。LIO_NOWAIT 仍可能等待磁盘，未建立后台工作线程。此版明确拒绝信号通知。同步等待同一文件先到的请求，关闭或替换仅等待目标描述符的文件操作。execve 和 POSIX_SPAWN_SETEXEC 均先清理旧请求，再重置事件表。实际 fork 子进程直接舍弃父进程记录。[测试](../tests/integration/mac_aio.cpp)覆盖满表和空位、取消、非取消等待、保护页、写时复制、并发关闭和两条映像替换路径的重置逻辑。

R61 至 R64 分别通过 35 个主机单测、23/24/24/25 组集成、3 个脚本、141 个 Python 测试、9 个 Node 脚本和 Go 测试，两个 ARM64 库和 release 模式 HAP 均构建成功。R64 用 ASan 和 UBSan 追加 AIO 25 轮、sendfile 20 轮、文件 12 轮和网络回归。升级校验覆盖 R24、R30、R60、R63。相对 R60 仅两份原生运行库变化，未生成商店 APP，R61 至 R64 均未覆盖到 Pro S。

## R58 至 R60 路由套接字和联网状态

* [R58](idroid-macos-dispatch-r58.json) 之前，PF_ROUTE 返回 Darwin 错误 47。[本地路由套接字](../kernel/mac_route.h)使用自连的 Unix 数据报，校验版本和请求总长，按原序号返回带来宾进程号的 RTF_DONE 应答。普通和向量写入、sendto 和 sendmsg 共用处理路径，队列满时不会阻塞。不更改宿主路由，不提供完整路由表，也不能用应答证明可访问互联网。
* [R59](idroid-macos-dispatch-r59.json) 对照 [iDroid 的 NECP 路径和接口查询](https://github.com/tiann/iDroid/blob/9eb0a1de93fa0381a9165f0acac34cb235510f8c/kernel/bsd_net.cpp)。在[双进程测试](../tests/integration/mac_resolver_events.cpp)中，从检查中到已联网，原来网络接口代次始终为 1，DNS 代次已为 5。现在 COPY_RESULT、COPY_UPDATED_RESULT 和 COPY_INTERFACE 同用[当前配置代次](../kernel/mac_link.h)，此次回放为 5 到 6，DNS 代次同为 6。保留鸿蒙真实接口名、索引、MTU 和 NetworkKit 验证。没有 DNS 数据时仍可更新接口，不发布解析器。无匹配租约时接口回到代次 1，不沿用互联网标志或旧解析器。
* [R60](idroid-macos-dispatch-r60.json) 修复通过 [Mach 文件端口](../kernel/ipc.cpp)传递后丢失 PF_ROUTE 身份的问题。队列只随权利保存原套接字的 inode，接收端复核后登记自己的描述符。释放最后一个权利时清空记录。应答前复制并校验整个请求，最后一次身份检查和非阻塞发送与复制、替换及关闭共用进程内的锁。没有为普通套接字增加常驻对端。

测试在主机上选取实际 IPv4 默认源地址，没有发出探测包。联网状态及 DNS 内容由测试注入。12 种状态包括复验、重复心跳、DNS 变更、断开、接口或源地址不匹配及过期后恢复。另测 [8 次跨进程交接](../tests/integration/mac_port_events.cpp)、[256 次并发替换](../tests/integration/mac_socket_handlers.cpp)和[多段请求](../tests/integration/mac_vector_io.cpp)。ASan 和 UBSan 通过，网络状态、套接字和向量测试分别追加 20、8 和 12 轮。R58、R59、R60 各通过 35 个主机单测、23 组集成、3 个脚本、141 个 Python 测试、9 个 Node 脚本和 Go 测试，两个 ARM64 库完成链接，20 个诊断源文件通过语法检查。

R58 发布脚本因系统盘不足 30 GiB 停止。R59 和 R60 采用独立的 F 盘测试工程、临时目录和构建缓存，DevEco SDK 26 以 release 模式运行 assembleHap，保留原发布脚本的空间检查，未生成商店 APP。两版均完成 ArkTS 编译、相对 R24 和 R30 的升级校验及原位安装。R60 比 R59 仅两份运行库变化。具体桌面和网页结果见[实机记录](builtin-apps-26B131.zh-CN.md)。尚未在 Pro S 上强制切换网络、验证每次配置代次变化或确认路由套接字的实际调用方。

## R57 网络接口查询

复核 [iDroid 9eb0a1de](https://github.com/tiann/iDroid/commit/9eb0a1de93fa0381a9165f0acac34cb235510f8c)，比上次多两个提交，涉及图形补丁及[接口测试](https://github.com/tiann/iDroid/blob/9eb0a1de93fa0381a9165f0acac34cb235510f8c/tests/host/bsdifmibtest.cpp)。[分派清单](idroid-macos-dispatch-r57.json)中同名 BSD 入口 321/356，Mach 52/52，MIG 87/99。两轮的新增能力都在已有入口内部，入口数不变。

R56 对 IFMIB_IFCOUNT、IFMIB_IFDATA、IFMIB_IFALLDATA 三种数字查询都返回 ENOENT。R57 复用[现有接口快照](../kernel/route_iflist.cpp)，同时支持名称查询和名称转编号。IFCOUNT 返回最大有效编号，允许编号不连续。每个接口返回 180 字节，包含名称、标志、类型和 MTU。保留鸿蒙网卡和回环别名，缺失的流量统计留零。读取接口不会更改路由或互联网验证状态。

支持原先的 NET_RT_IFLIST 和新版 NET_RT_IFLIST2，接口头分别为 112 和 160 字节。保留原有 IPv4 目的地址和掩码处理。主机使用真实 [sysctl 分派](../kernel/bsd_sysctl.cpp)和 Linux 网卡，[回放](../tests/integration/mac_memory_status.cpp)覆盖单个接口、全量列表、两种接口头、长度探测、短缓冲区、写请求和不可访问的输入输出。ASan 和 UBSan 下重复 12 轮。尚未验证真机配置服务是否调用了这些接口。R58 已补本地路由写入应答。

## R56 同步信号

[R56](idroid-macos-dispatch-r56.json) 之前，除终端专用子进程处理外，BSD sigaction 通常报告成功但不保存处理器。现在保存来宾进程的处理器、每线程掩码和备用栈。创建普通 pthread 时继承调用方掩码，fork 保留本线程状态，exec 清掉旧处理器和栈，保留忽略设置及掩码。来宾掩码独立于宿主内部信号。保留 PTY 子进程路径，内部复制、写时复制、指令处理和 Mach 异常先于来宾同步信号。

[故障交付](../kernel/mac_signal.h)按字节解析鸿蒙 SDK 的 long double[256] 记录区。内存故障提供 FAR 和宿主实际给出的 ESR，缺失时不推测读写方向。普通地址区中已分配页的保护错误转为 Darwin SIGBUS。直接 sigreturn 系统调用桩走完整信号入口以保留 x17、浮点状态和返回位置。返回时校验本线程最内层上下文、PC、SP 和来宾范围。

对照 [iDroid faultstate](https://github.com/tiann/iDroid/blob/3e57869f6308b4a936340cbb2e710e989b3ef388/tests/guest/faultstate.c)。[主机测试](../tests/integration/mac_signal_frame.cpp)使用合成 ARM64 寄存器、真实内存保护和 fork，覆盖偏移 24、40、56 的读写、32 个向量寄存器、备用栈、嵌套返回和错误地址。ASan 和 UBSan 下重复 20 轮。尚未实测鸿蒙信号帧。最多支持八层同步嵌套。异步投递、sigwait、非局部跳转及间接快速系统调用的完整寄存器恢复仍有限制。

## R55 Safari 的网络状态更新

[R55](idroid-macos-dispatch-r55.json) 对照 [iDroid 的路径订阅与移交](https://github.com/tiann/iDroid/blob/3e57869f6308b4a936340cbb2e710e989b3ef388/kernel/bsd_net.cpp#L5217)。保留 NetworkKit 校验、真实接口、路由和 DNS 心跳。以下四种故障均在主机上重现，无法据此认定 Pro S 上的具体网页遇到了其中哪一种。

* [宿主状态采样](../harmony/entry/src/main/ets/runtime/MacRuntimeManager.ets)在连接属性读取抛错一次时写入空快照，桌面网络助手会将其解释为断开。现在在同一 3.5 秒期限内最多重新读取一次完整默认网络，重新确认验证状态和网络编号。相同网络的一次异常产生的空快照由 1 降到 0。重新采样期间停止共享 Wi-Fi 名称，重试失败或确认断开仍会清空。回到前台立即刷新并拒绝后台旧响应。
* 按客户端编号调用 COPY_RESULT 后，旧监视器不会被网络变更唤醒。现在和通配读取一样订阅通知。两进程[回放](../tests/integration/mac_resolver_events.cpp)里，四次变化均在各自 250 毫秒观察窗口内有通知，两次相同心跳均未触发。复用既有 IPC 线程和定时器。
* [路径移交](../kernel/mac_necp.h)以前把旧路径的已读状态带到新路径，同一进程的接收端取不到更新。现在仅在源地址、接口、MTU、类型、解析器代次和验证结果都一致时保留已读。
* 通过独立进程之间的委托表接管时，发起方先读一次会消耗接收方首条通知。现在接收方可独立读取首条结果，继续检查指定接收进程和权限，并保留已有流。

[宿主回放](../tools/macos/test_mac_network.mjs)用 NetworkKit 替身。SDK ETS 解析和转译通过，未完成整包 ArkTS 检查。两进程通知与[套接字](../tests/integration/mac_socket_handlers.cpp)分别在 ASan 和 UBSan 下另外重复 20 和 8 轮。完整主机回归、16 个诊断配置文件及 ARM64 双库通过。C 盘不足 30 GiB，未打包或安装。网页正文、切站、退出重开、后台恢复和空闲唤醒开销仍需真机核对。

## R53 和 R54 描述符与图形资源

[R53 分派](idroid-macos-dispatch-r53.json)补充 BSD 551 freadlink。在鸿蒙用 O_PATH 打开虚拟符号链接时，直接查询扩展属性返回 EBADF。[路径层](../kernel/path.cpp)现在通过固定的描述符读取标记属性，避免同名替换后读到另一个文件。保留预览时区覆盖和宿主保留描述符保护。[回放](../tests/integration/mac_openbyid_handlers.cpp)覆盖原生与虚拟链接、同名替换、删除、截断及错误输出地址。

[R54](idroid-macos-dispatch-r54.json) 将 [IOSurface 使用计数](../kernel/iosurface.cpp)按类别拆为两个独立的 32 位值，在现有按任务代次管理的客户记录下按需分配。fork 继承引用，子任务不能扣减父任务的使用次数。最后一次释放、退出、exec 和延迟回收只归还所属任务的使用次数，保留 GPU 忙碌等待与重试。

文件及模拟 GPU RAM 两种后端在旧代码中均把类别 1 记成低位的 1，任务退出后仍为 1。新代码使用高位，回收后两者均为 0。[主机验证](../tests/integration/mac_iosurface.cpp)覆盖 8 个子进程退出、1024 对并发操作、饱和、延迟复用与 129 次释放，ASan 和 UBSan 另重复 16 轮。35 个单测、22 组集成、3 个脚本、141 个 Python 测试、9 组 Node 和 Go 测试通过，两个 ARM64 库完成链接，16 个诊断配置源文件通过语法检查。尚未验证真机 GPU、状态页映射失败时的影响或实际内存变化。

## R52 未送达的内核回复

对照 [iDroid 3e57869f](https://github.com/tiann/iDroid/commit/3e57869f6308b4a936340cbb2e710e989b3ef388)。上次比对后增加了 11 个提交。新上游增加了 freadlink，另有 IOSurface 使用计数、异常状态、回复取消、音频与显示等变化。[本轮分派入口](idroid-macos-dispatch-r52.json)中 BSD 同名入口 320/356，Mach 52/52，MIG 87/99。同名入口仍含不支持、部分实现和受限操作，不能按入口总数估算可用性。

R51 在目的端销毁后发送 64 份携带 MOVE_SEND 的内核回复，64 个 voucher 端口都未释放。R52 的[通用 MIG 请求](../kernel/ipc.cpp)在离开 IPC 锁之前先取得回复权和端口代次。取消时释放移动的权利，保留复制源。带外字节无需复制到共享区再丢弃。内存解除映射和 IOSurface 释放仍在锁外执行。IOKit 方法回复 2965、2966 在收发两端跳过正文诊断。

同一[测试](../tests/integration/mac_port_events.cpp)复测残留 0/64。测试还模拟服务执行期间销毁接收方，重新分配相同名称和端口槽。旧消息未进入新端口，后续新请求可正常投递。覆盖无接收者、带外权利数组、单次回复和电池回调。使用实际 IPC 和模拟的服务回复，未统计实机取消频率。

## R49 至 R51 虚拟内存

* [R49](idroid-macos-dispatch-r49.json) 补上两种 read_overwrite 和 vm_copy 的分派。旧版读取 8 MiB 后再读 24 字节，按原实现提取的线程缓冲区仍保留 8 MiB 容量。现在[小回复](../kernel/mac_vm_read.h)复用回复区，超过 4032 字节临时映射至本次发送结束。保留鸿蒙本任务限制，先完整读取源，再检查目标权限和写时复制。[测试](../tests/integration/mac_vm_transfer.cpp)用 mincore 验证 8 次大回复的映射均已移除，还覆盖临界大小、源页故障、重叠和只读目标。
* [R50](idroid-macos-dispatch-r50.json) 将旧接口接到[现有内存对象](../kernel/memobj.cpp)，在替换目标前快照端口描述符和请求参数。按最大权限裁剪当前权限，继续校验子视图、显式权限以及掩码。三种创建与三种映射请求交叉测试，通过 9 次真实 fork 验证共享写入、私有副本、禁止访问、只读权限、解除映射和对象回收。
* [R51](idroid-macos-dispatch-r51.json) 修正两种旧行为。复制共享内存后再改原页，私有副本的值由 55 变为 88。向后重叠复制两页，10 和 22 变成 10 和 0。现在先保留源内容或共享别名，再安装到目标。两组输入分别保持 55 以及 10 和 22。保留只读文件映射路径和原有权限上限。[映射测试](../tests/integration/mac_vm_mapping.cpp)覆盖四种重映射接口和失败后的目标内容，另在 UBSan 下重复 15 轮。测试使用真实映射和临时文件，端口名称表为测试替身。

重映射只处理本任务。重叠的非复制映射暂限单个宿主映射区。旧接口保留部分无法共享时复制的回退，新接口遇到无法建立的共享别名会失败。尚无实机证据能把上述现象单独归因到 Safari 离线或宿主终止。普通包仍保留鸿蒙内存准入、回收、硬件授权、NetworkKit、DNS 和 GPU 路径。

## R48 跨进程事件同步

与 [iDroid](https://github.com/tiann/iDroid/blob/2a970ff25db2e7147dfe92799726e5377de1266a/kernel/ipc.cpp) 和 [XNU](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/ipc/ipc_eventlink.c) 对照，补充 Mach 事件对的 4 个管理请求和 3 个信号与等待入口。[分派入口清单](idroid-macos-dispatch-r48.json)中 BSD 同名入口 320/355，Mach 52/52，MIG 78/99。这里只统计名称，包含返回不支持的入口。

[管理请求](../kernel/mac_eventlink.inc)使用已有 IPC 锁、发送权和端口等待序号，支持绑定当前任务的线程和等待时关联。每个端口仍占 208 字节。每次发送让另一端计数加一。已阻塞的等待者只确认一次跨越，后续信号留给下一次调用。[等待入口](../kernel/mac_eventlink.h)按来宾时基换算截止时间，使用 Mach 返回码。当前只支持 NO_COPYIN 计数方式，未实现用户提供的计数器或调度器直接交接。

[主机测试](../tests/integration/mac_port_events.cpp)包含 16 次真实父子进程交接、32 次取消回复、第二端分配失败、同一槽和名称替换成信号量、连续唤醒、解除绑定和 exec 退场。ASan、UBSan、35 个单测、20 组集成、3 个脚本、141 个 Python 测试、9 组 Node 测试、Go 测试、两个 ARM64 库和 13 个诊断源文件通过。尚未在 Pro S 验证 Core Audio。

## R47 网络变化通知

对照 [iDroid 2a970ff2](https://github.com/tiann/iDroid/commit/2a970ff25db2e7147dfe92799726e5377de1266a) 更新了[分派入口清单](idroid-macos-dispatch-r47.json)。相较 R43，新增 4 个定位向量读写入口及 pipe2、dup3。BSD 同名入口为 317/355，Mach 为 52/52，MIG 为 74/99。剩下 38 个 BSD 和 25 个 MIG 名称未匹配。同名分支包括不支持的回复，无法据此推算应用兼容率。上游这 5 个新提交中，内核只改了 openbyid_np 的打开标志处理。Android 编码器和工作流变更没有移入鸿蒙。

R46 在 Linux 上建立一个已取得 DNS、等待主机验证的路径监视器。发布已验证的状态并执行既有链路轮询，250 毫秒内没有唤醒监视器，原来的一次性定时器还剩 14 秒。R47 使用[桌面解析器](../kernel/mac_link.h)的变化通知，验证状态、源地址、接口、DNS 数据变化、断开和失效后重连都会推进更新序号。同一有效状态刷新只延长有效期。切换时丢弃旧路由缓存，即使两个接口的 IPv4 地址相同。

[发布进程](../kernel/bsd_net.cpp)释放注册表锁后通知[订阅任务已有的 IPC 线程](../kernel/ipc.cpp)。线程在 IPC 锁外检查本进程的活动监视器，触发等待方重新取样。它不接收其他进程的描述符，不发起公网请求，也不直接写入联网标志。应用仍要从实际路由、匹配地址和有效的 NetworkKit 验证状态获得联网结果。没有 IPC 线程的进程保留原有 5 或 15 秒定时器。用户的 Wi-Fi 共享开关、DNS-SD、GPU、内存准入与压力回收策略均保持原路径。

[双进程主机测试](../tests/integration/mac_resolver_events.cpp)使用实际 IPC、共享内存、线程、网络监视器和 timerfd，发布的是测试状态。首次发布、验证变化、DNS 变化和断开均在 250 毫秒内变为可读，两次相同状态均未额外触发。未订阅的监视器无事件。ASan 与 UBSan 下另重复 20 轮。[IPC 测试](../tests/integration/mac_port_events.cpp)覆盖 64 次通知合并、延后启动、无订阅任务隔离和 exec 重置。

R47 通过 35 个单测、20 组集成、3 个脚本、141 个 Python 测试、9 组 Node 测试与 Go 测试。两份鸿蒙 ARM64 库链接完成，13 个源文件另通过诊断配置语法检查。C 盘不足发布构建要求的 30 GiB，R31 至 R47 尚未打包或上机。

Safari 仍需实测。旧版 1.0.5 可新开网页，R20 处理 DNS-SD 后同一 NSURLSession 请求从 -1009 变为 HTTP 200。R23 有一次两站浏览、滚动、退出和重开成功，也有会话退出。详见[逐次记录](builtin-apps-26B131.zh-CN.md)。下次需保留原卷验证冷启动、访达、Safari 首开、无痕切站、网络切换后恢复和退出重开。分别记录路径通知、域名解析、正文与宿主进程存活，仍需排除宿主内存压力。

## R46 普通文件和目录的 O_SYMLINK

对照 [iDroid 的 bigdir 测试](https://github.com/tiann/iDroid/blob/2a970ff25db2e7147dfe92799726e5377de1266a/tests/guest/bigdir.c)。R45 指定 O_SYMLINK 后，按 ID 打开普通文件返回 Darwin 45，按路径打开的目录无法枚举，getdents64 返回 EBADF。exec 未关闭标记为 CLOEXEC 的目录。

R46 的[路径打开](../kernel/bsd.cpp)和[按 ID 打开](../kernel/mac_openbyid.h)允许普通文件读取和目录枚举。按 ID 仍只读，保留父目录搜索权限、卷身份、重命名、投影文件和最终 inode 检查。真实链接和鸿蒙虚拟链接不会经按 ID 打开暴露目标内容。主机[回归](../tests/integration/mac_openbyid_handlers.cpp)读到原文件正文，两次目录枚举都取得目标条目，exec 关闭 3 个描述符。

## R45 子进程继承与网络监视器

R44 新建 NECP 监视器时，F_GETFD 只读出 1。应用通过 F_SETFD 只保留 CLOEXEC 后，fork 仍关闭子进程的监视器。R45 返回预期的 3，应用可以独立修改 CLOEXEC 和 CLOFORK。普通复制清除二者，dup3 显式传入标志，pipe2 用 x0/x1 返回两端。保留[终端高位描述符](../kernel/bsd_net.cpp)、[队列替换](../kernel/kevent.cpp)、原有 NECP 别名和[受保护的宿主描述符](../kernel/mac_pipe.h)。

[16 组真实 fork](../tests/integration/mac_socket_handlers.cpp)组合验证两类继承标记、非阻塞和终端，覆盖替换失败、重用、原地 exec 与子进程独立关闭。CLOFORK 的范围是 NECP、可核验身份的文件、管道和套接字，仍受现有 1024 个槽位限制。没有全面实现所有特殊文件及 open 的 CLOFORK 语义。

## R44 定位向量读写

BSD 540 至 543 使用鸿蒙 preadv 和 pwritev。普通向量读写和套接字消息共用[来宾向量快照](../kernel/mac_iovec.h)，前 8 个条目使用栈空间，更多时按需分配。写时复制故障只在没有传输任何字节且成功恢复写权限时重试。保留终端 EOF、套接字空消息和安装盘边界。[主机测试](../tests/integration/mac_vector_io.cpp)覆盖 5 GiB 偏移、文件当前位置不变、部分读写、1024 个向量、错误地址、追加写和恢复期间来宾修改列表。普通阻塞文件调用的线程取消仍需继续处理。

## R43 接口复核和应用可用内存

与 [iDroid acbb79d0](https://github.com/tiann/iDroid/commit/acbb79d0b2a7d3ddad5302bbd4bbdb3c1c4cd01c) 的[同名分派入口](idroid-macos-dispatch-r43.json)逐个核对编号。上游 355 个 BSD 入口中 HSM 匹配 311 个，52 个 Mach trap 均有同名入口，99 个 MIG 入口中匹配 74 个。MIG 中包含 16 个直接在 IPC 锁内处理的请求。3209 原有数字分派改用了同名常量，未重复计入新增功能。两份上游快照 82cf855e 与 acbb79d0 之间只改了 GPU 补丁。

这组统计覆盖 bsd*.cpp、mach.cpp、mig.cpp 的显式具名分支，以及 HSM 在 ipc.cpp 与 mac_exception_ports.inc 的独立分派。返回不支持的分支也计入，所以不能据此计算应用兼容率。还需分别查异步文件访问、事件联动、共享内存、虚拟内存映射、线程终止及信号处理。GPU 补丁在 Android 的测量结果不能作为鸿蒙验证。

R42 给 TASK_VM_INFO 提供 93 个字的空间，实际只返回 38 个字。对照 [XNU 定义](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/mach/task_info.h)及 [iDroid 的估算](https://github.com/tiann/iDroid/blob/acbb79d0b2a7d3ddad5302bbd4bbdb3c1c4cd01c/kernel/mig.cpp)，新增 [BSD 534](../kernel/bsd_misc.cpp)，并在本任务的 [TASK_VM_INFO 和 TASK_VM_INFO_PURGEABLE](../kernel/mac_task_memory.h) 里按容量返回完整的第 0 至 7 版结构。第 4 版开始，在偏移 336 写入剩余字节。无法可靠读取地址范围或查询其他任务时保留原结构，不向对方填入本进程的地址和额度。

两个入口采用来宾可见内存的一半，最低 1536 MiB，至多为来宾可见总量，减去当前 RSS，最低为零。低可用量、回收中、宿主告警或共享采样缺失时，再用能读取的宿主 MemAvailable 限制结果。交换区、进程地址空间预留、应用组启动余额均不计入。保留 HSM 的匿名内存、交换和页表占用统计、权限限制和启动策略。未获得宿主的实际应用组上限。

主机提取两处处理代码回放，4 GiB 可见内存与 512 MiB RSS 对应 1536 MiB 估算余额。真实 Linux 进程也能通过 534 读取字节数。[258 组结构测试](../tests/integration/mac_memory_status.cpp)覆盖两个类型各 0 至 128 字容量、未对齐输出和缓冲区边界。35 个单测、18 组集成测试、3 个脚本和 141 个 Python 测试通过。R40 至 R43 各自的专项 ASan、UBSan 与 ARM64 双库链接通过。R43 另有 11 个源文件通过开启诊断的 ARM64 语法检查。发布脚本因 C 盘不足 30 GiB 停止，R31 以后均未打包或上机，不能推断 WebKit 已改变缓存分配。

## R42 条件等待和休眠取消

按 [iDroid 取消状态](https://github.com/tiann/iDroid/blob/acbb79d0b2a7d3ddad5302bbd4bbdb3c1c4cd01c/kernel/pthread_cancel.h)补齐 331、332、333 号 [BSD 调用](../kernel/bsd.cpp)中的取消逻辑。只接受本进程当前映像中的活动线程端口。线程可暂时禁用取消，已确认的请求只消费一次。线程创建、fork 与 exec 不继承旧请求。

[本地唤醒](../kernel/mac_cancel.h)使用线程私有状态和 R40 的共享等待序号。普通条件等待可取消，已经到达的令牌仍先交付。休眠使用绝对单调时限，取消时不向鸿蒙其他线程发送信号。主机测试覆盖 96 次条件等待竞争、32 次休眠、不可取消等待和清理阶段。普通读写、poll、ulock、完整的来宾信号处理及跨进程终止仍未覆盖。

## R41 工作队列退出与复用

在 Linux 主机上让工作线程真实进入空闲等待，R40 执行原地替换后记录的工作线程数已清零，300 毫秒后等待线程仍没返回。原先两条原地替换路径都调用了仅适用于 fork 子进程的锁和线程表重置。

参照 [iDroid 线程管理](https://github.com/tiann/iDroid/blob/acbb79d0b2a7d3ddad5302bbd4bbdb3c1c4cd01c/kernel/threads.cpp)，[HSM 工作队列](../kernel/threads.cpp)在原地替换时保留现有锁，在锁内摘下旧记录、唤醒空闲线程。由原来的宿主线程释放记录。直到新映像调用 bsdthread_register，旧事件不会启动新工作线程。新管理线程分配失败且没有入队时释放预约，允许重试。保留鸿蒙的空闲超时、协作线程节流、线程栈恢复和原有并发上限。

[主机测试](../tests/integration/mac_worker_exec.cpp)通过同一条 Linux 线程运行真实的启动函数、工作队列、Mach 端口与路径处理。代替了 ARM64 跳转、宿主信号栈初始化和事件源。128 次复用保持线程端口和 TSD，私有目录及 voucher 都在下一项任务之前清除。还检查了退出时已休眠、尚未进入来宾、调用方自身是工作线程和管理线程创建失败四种情形。

与上游仍有差异。这里没有强制结束任意正在执行的旧线程，也没有等待所有普通 I/O 或正在访存的线程停止后再替换映像。还要验证新映像接管期间的 kevent、PTY、访达与真实服务重启。

## R40 原地替换时的 Mach 等待与信号量

R39 回放同时阻塞一条满队列发送、一条空队列接收和一次信号量等待，只回收线程端口后，500 毫秒内返回 0/3。R40 在 [旧线程登记表](../kernel/signals.cpp) 标记退出，并推进线程当前等待的共享序号。新测试不产生额外消息或令牌，返回 3/3。旧线程再次进入时不会消耗后续消息或令牌。等待地点只指向生命周期覆盖端口复用的共享字，不定期轮询，也不占用额外的宿主信号。

对照 [iDroid 信号量](https://github.com/tiann/iDroid/blob/acbb79d0b2a7d3ddad5302bbd4bbdb3c1c4cd01c/kernel/ipc.cpp)，[Mach 成对操作](../kernel/mach.cpp)在同一把 IPC 锁下验证两端并交接。无效的目标不会额外发放令牌。等待绑定原端口的代次，支持同一信号量零时限查询、已发信号后立即销毁、广播与宿主中断。BSD 条件等待遇到无效目标或销毁时返回 EINVAL，避免再次执行整段延时。

[IPC 回归](../tests/integration/mac_port_events.cpp)、ASan、UBSan、35 个单测、17 组集成测试、3 个脚本、141 个 Python 测试及鸿蒙双库链接通过。没有实现完整的来宾信号掩码、pthread 取消或所有阻塞调用的中断。不能据此认定已解决 Safari 断网或宿主 OOM。

## R39 启动策略复核

用 [82cf855e 的 macos.go](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/tools/fwprep/macos.go)、同版 Go 依赖和 26B131 原件重新运行目录与缓存裁剪，覆盖 911 项。再用 HSM 的五种启动配置分别重算任务可见性。正常的 124 项清单与独立的软件更新试验清单均与仓库文件逐字节一致，未启用试验。这里统计原厂清单，在 HSM 的 DNS 服务交接之前，未包含新建的本地服务。

精简桌面可见 759 项，回退配置可见 756 项。只比较带 MachServices 的任务且要求上游目录和缓存一致时，HSM 有 74 项仍保留自动触发条件，其中 25 项在本地显式保留名单中，包含账户、网络、安全和存储服务。另有 82 项在上游按需可用、在 HSM 不可用。HSM 另保留了 67 项上游两份视图都移除的任务。三组各自对应的 174、251 和 283 条声明允许重名。

清单中的 Safari 交集沿用 26B131 的应用声明。缺失服务中只匹配到 generativeexperiencesd、triald 和 softwareupdated 的五条声明。反向仍有 Apple 账户、屏幕使用时间和策略等服务。这里没有运行时调用证据，不批量切换配置。后续以客户端实际请求、服务是否获准启动、首次回复、退出后再请求为验收依据。

## R39 XPC 消息和工作线程的 Mach voucher

R38 中发送方携带有效 voucher，接收方指定 `MACH_RCV_VOUCHER`，实际收到的名字和权利类型都为 0。对照 [iDroid 消息传递](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/ipc.cpp)及[线程接口](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/mig.cpp)，R39 在队列准入前验证发送权，准入后才移动或复制。消息持有端口及其代次，接收方未请求、丢弃消息和销毁队列时释放。复用现有字段空间，保留消息体小块分配和原有审计信息。原测试取回了同名的发送权，类型为 17。

[线程查询与设置](../kernel/ipc.cpp)绑定到本任务线程的实际代次，支持 MIG 3625 和 3626，3627 按上游返回不支持。[工作线程复用](../kernel/threads.cpp)在处理新任务前清除上一次绑定，线程退出时也释放。没有绑定的工作线程不额外加锁。[创建路径](../kernel/mach.cpp)检查配方长度、指针及回写失败，回写失败则回收已申请的名字。

保守差异包括只允许当前线程设置自己的绑定，以及跨任务元数据不一致时仅返回接收方本身的 persona。接收方没有 persona 时不构造新身份。未实现 iDroid 对部分系统代理的跨 persona 例外或未启动同伴线程设置。没有改变鸿蒙身份、来宾 UID 或审计令牌。原先允许任意 persona 修改的请求会被拒绝，需重点复测系统服务。

[主机用例](../tests/integration/mac_port_events.cpp)覆盖两种发送方式、非法类型、超时、短缓冲区、64 次取消、跨任务接收、内核目标、错误线程、旧代次、绑定清除和退出。使用模拟的 persona 和线程寄存器，真实 IPC 队列。ASan、UBSan、35 个单测、17 组集成测试、3 个脚本和 141 个 Python 测试通过。两份鸿蒙 ARM64 运行库链接完成，另有 8 个源文件通过启用诊断选项的 ARM64 语法检查。C 盘空间不足 30 GiB，未打 HAP 或上机。真实工作线程复用、Apple 账户和 Safari 回归仍待验证。

## R38 Mach 消息队列容量和发送等待

R37 的 `mach_port_set_attributes` 返回成功，队列没有容量限制。主机对同一端口设置上限 3，不读取，连续发送 1024 条零超时普通消息，1024 条全部入队。参考 [iDroid 发送和唤醒机制](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/ipc.cpp)，R38 默认上限 5，支持构造选项、MIG 3218 和状态查询，允许指定 0 至 1024。原测试现在只排入 3 条，其余 1021 次返回 MACH_SEND_TIMED_OUT。

[IPC](../kernel/ipc.cpp) 在转移权利和分配消息体前检查普通发送的容量。阻塞发送放开全局锁，读出、上调容量、端口销毁和发送权撤销均会唤醒等待者。重试必须仍指向原来的端口代次。保留 HSM 原有的锁外合并唤醒、28 字节表项、一次性回复及内核通知通路。支持立即、延后和取消 SEND_POSSIBLE 通知。修正 INVALID_RIGHT 与 INTERRUPTED 的错误码冲突。

[回归](../tests/integration/mac_port_events.cpp)覆盖 8 个并发发送者、16 次 Linux fork、25 毫秒超时、宿主信号打断、已满时的回复、同名同槽复用、销毁和增容。ASan 与 UBSan 连续 3 轮通过。完整主机测试通过 35 个单测、17 组集成测试、3 个脚本和 141 个 Python 测试。两个鸿蒙 ARM64 运行库链接完成。C 盘不足 30 GiB，未打 HAP 或上机。

限制按单个端口的普通消息条数计算，不限消息引用的数据总字节数。真实 macOS 中若有服务不接收且调用方没有设置超时，普通发送会等待，须验证启动、访达和应用切换。尚未覆盖来宾信号掩码和线程终止联动，不能据此判断 Safari 曾因队列积压而退出。撤回时应将本节的容量、等待、通知和属性处理作为一组撤回，保留 R36、R37。

## R37 Mach 日历时钟

将 R36 源码中的两个 MIG 分支与原回复编码单独编译后，时钟编号 0、1 和无效的 2 全部返回了同一个端口 0x403。请求日历时间时得到 118102 秒，同一时刻宿主时间为 1798450136 秒。参考 [iDroid 的时钟实现](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/mig.cpp)，R37 对 SYSTEM_CLOCK 使用单调时钟，对 CALENDAR_CLOCK 使用自 1970 年起的实际时间，拒绝未知编号。没有改变超时、定时器或宿主时间。

[IPC](../kernel/ipc.cpp) 在同一把锁下解析目标对象和回复，成功的 MIG 206 回复持有发送权，接收时才放入任务的名称表。各任务可以独立释放日历时钟名。[集成测试](../tests/integration/mac_port_events.cpp)用真实队列验证了 MIG 206 和 1000 的消息结构、两种时间范围、错误请求、子任务退出、重新申请和 64 次丢弃回复。ASan、UBSan、35 个单测、17 组集成测试、3 个脚本及 141 个 Python 测试通过。鸿蒙 ARM64 双库编译链接通过。C 盘可用空间仍不足 30 GiB，未打 HAP 或上机。尚未验证日历变更通知及具体系统服务对时钟的使用。

## R36 Mach 端口回收、移交和订阅

[原有实现](../kernel/ipc.cpp)具备接收权移交和消息保留能力，但没有执行 MIG 3205。用同一端口订阅两类通知再调用 `mach_port_destruct(name, -1, 0)`，R35 先收到 NO_SENDERS（70），后收到 PORT_DESTROYED（69）。对照 [iDroid 的处理顺序](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/ipc.cpp)，R36 先移交接收权，再报告最后一个发送者离开，通知中的计数取自移交前。仍在排队的消息有自己的目标发送权，读出后才会释放。

`mach_port_destroy`、任务退出、销毁接收权、修改引用和订阅通知均在 IPC 锁内处理。针对其他任务的调用核对目标任务控制端口，按端口代次校验通知接收者。独立回复权可以订阅死亡通知，订阅记录按需分配，原有 28 字节的端口名表项和接收权移交时的唤醒仍然保留。替换订阅时若无法为旧通知权分配名字，原订阅保持有效。

[主机回归](../tests/integration/mac_port_events.cpp)实际收到了 69、70 和正确的计数 1。覆盖同名跨任务、退出、排队消息、目标复用、订阅取消、名称用尽及引用边界。ASan、UBSan、35 个单测、17 组集成测试、3 个脚本及 141 个 Python 测试通过。两份鸿蒙 ARM64 运行库已链接。项目发布脚本在 C 盘 30 GiB 空间检查处停止。未打 HAP 或覆盖 Pro S。队列满时的发送等待、guard 校验和真实 XPC 服务重启仍需单独验证。

## R35 共享映射后的写故障

参考 [iDroid 的共享映射处理](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/vm.cpp)。HSM 在复制共享映射时暂时禁止写入，解除后仍可能收到已经发生的写故障。原实现只检查两秒期限，在相同映射上第一次重试后，接下来的 1000 次判断仍然全部要求重新执行指令。这会推迟后面的写时复制和来宾异常处理。

[R35](../kernel/vm.cpp) 保留原来的等待和超时保护，同一次解除写保护后每个线程至多重试一次。等待后再次核对范围。后续故障直接继续分发，新映射获得独立的重试机会。[回归测试](../tests/integration/mac_share_retry.cpp) 真实创建和替换共享映射，验证 32 轮、8 个并发写入线程的重试判断、越界地址和重置。与 R34 相同的 1000 次额外判断均未重复重试。测试没有触发真实的 ARM64 硬件故障。

ASan、UBSan、35 个单测、17 组集成测试、3 个脚本和 141 个 Python 测试通过。两个鸿蒙 ARM64 运行库均编译链接成功。C、D 盘可用空间均低于项目发布脚本的 30 GiB 要求，发布检查未通过。R31 至 R35 均未进入 R30 HAP，Pro S 最近一次覆盖仍为 R24。

## R34 无线信号变化通知

对照 [iDroid 的无线事件](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/wifi.cpp)。R33 的原生监听者会收到链路事件 4，此后单独的信号强度变化没有事件。R34 将 [信号更新序号](../kernel/mac_host_devices.h) 与网络切换序号分开。[事件分发](../kernel/mac_link_events.h)在确认接口、授权和连接仍有效后向 airportd 发送 RSSI_CHANGED 事件 39。消息包含接口名称和 592 字节的 Apple80211 载荷，只填入鸿蒙实测的主天线信号。没有新增权限、扫描、接入点身份、推测的噪声或速率。保留默认关闭的当前网络信息共享选项。

[主机集成测试](../tests/integration/mac_socket_handlers.cpp)用虚拟读数和真实套接字验证完整的 632 字节报文、两个监听者、同值不重复、迟到的订阅者、排队后最新值替换、撤权和接口切换。R33 在新用例中未收到事件 39。R34 通过 ASan、UBSan、35 个单测、16 组集成测试、3 个脚本和 141 个 Python 测试。两个鸿蒙 ARM64 运行库完成编译链接，未打 HAP 或上机。信号变化不表示重新连接，也不能补足 CURRENT_NETWORK 所需的接入点信息。控制中心和菜单栏仍需实测。

## R33 跨进程 TCP 连接和监听

从 [df429edc 到 82cf855e](https://github.com/tiann/iDroid/compare/df429edc5f4c9294cc58167cb2c1d0e83bff993d) 又有 59 个提交，涉及事件、进程、共享内存、网络、图形等。此次复核 [kevent](https://github.com/tiann/iDroid/blob/82cf855ebb0251cc4e6d84f6f8db83c57333909f/kernel/kevent.cpp) 时，在 R32 复现了两个等待。子进程成功 listen 后父进程重新监听读事件仍未进入 epoll。单独补上监听通知后，子进程通过副本成功 connect，父进程仍将两个描述符识别为未连接。

[本地实现](../kernel/kevent.cpp)对仍在等待且 inode 一致的 TCP 套接字，在注册、重新启用或更新监听时复核 TCP_INFO，必要时查询监听状态和对端。发现其他进程已经执行连接或监听后，同时激活已知副本。保留本地合并注册、代次校验和防重复通知，未读取 SO_ERROR。未连接的新流不会误报挂断，控制通道的宿主数据报对端不会被认作来宾连接。没有新增轮询线程。若所有过滤器都已休眠且既无本地回调也无重新注册，这项检查不会自行唤醒它们。

[32 次真实 fork](../tests/integration/mac_stream_ready.cpp)使用 Linux TCP 回环、真实 epoll 和生产事件表，覆盖监听、连接、重复通知、数据与 FIN、控制数据报和描述符复用。ASan、UBSan、35 个单测、16 组集成测试、3 个脚本和 141 个 Python 测试通过。两个鸿蒙 ARM64 运行库编译链接完成。未打 HAP 或上机。未在 Safari 导航期间观察到同一场景，不据此归因“未接入互联网”。

## R32 Mach 异常端口和回复

参照 [iDroid 39a7f0e3](https://github.com/tiann/iDroid/commit/39a7f0e375a9f02bf0eb6a1c3c4410e8c833d2dc)，复核至 [82cf855e](https://github.com/tiann/iDroid/commit/82cf855ebb0251cc4e6d84f6f8db83c57333909f)。原实现仅保存任务注册，线程和来宾系统级的设置返回成功但未生效。现在[查询、设置和交换](../kernel/mac_exception_ports.inc)在同一次 IPC 加锁期间校验端口、取得旧处理器的发送权并更新注册。线程表按需分配，随线程销毁。任务沿用原有的继承行为，来宾系统级注册要求来宾 root。回复由在途消息持有引用，取消回复不会在调用者留下临时端口名。

[异常交付](../kernel/mac_exception_delivery.inc)按线程、任务、来宾系统的顺序尝试，支持 32/64 位异常码、寄存器状态、身份端口和受保护的任务身份令牌。每级等待限两秒，等候时释放 IPC 锁。超时撤回仍在队列中的请求，线程退出和旧回复按代次隔离。[现场恢复](../kernel/mac_exception.h)检查 ARM64 状态长度、指令和栈地址，仅更新条件标志。保留原先的本地复制故障恢复、写时复制、系统调用和指令兼容处理。只将这些机制未处理的同步来宾故障交给异常端口。普通信号、宿主故障不经过该通道。所有处理器都拒绝时沿用原来的故障报告路径。

[主机集成测试](../tests/integration/mac_port_events.cpp)用真实 Mach 消息和并发接收线程覆盖 9 种注册操作、8 种异常消息、权限、子进程继承、执行新映像、错误回复、无效 PC、超时、释放和降级。寄存器使用模拟 ARM64 现场，未运行 Apple 原版处理器。ASan、UBSan、35 个单测、15 组集成测试、3 个脚本和 141 个 Python 测试通过。鸿蒙 ARM64 的两个运行库已编译链接，未打 HAP 或上机。

仍需实测 JavaScriptCore、WebAssembly、带签名的返回地址和崩溃报告。当前只接受可直接验证的来宾 PC，未扩展受强化保护的处理器注册和完整的 BSD 信号投递。这些测试不能证明 Safari 的网页导航或登录流程已恢复。

## R31 延迟回收和记账接口

参考 [iDroid 4c00901e](https://github.com/tiann/iDroid/commit/4c00901e80566e73dae3270e228925bcda78a0db)，再核对 26B131 原版 libsystem_kernel。分配、刷新和调整容量的第二个输出以及记账陷阱的第三个参数都是来宾绝对时间。原版写入容量，按回收量扣减可回收字节，并用时间戳更新采样状态。[MIG](../kernel/mig.cpp) 和 [记账陷阱](../kernel/mach.cpp) 现按此返回。后台回收累计量仅供内部统计，来宾每次只取上次成功写回后新增的后台回收量。

R30 在测试进程提供只读新映射时，注册直接写头部触发 SIGSEGV。[R31](../kernel/mac_reclaim.h) 仅在写回成功后发布注册，失败撤销映射。单次声明最多 64 项，先核对 busy 和 tail、读出并清空条目，再释放目标。跨页失败保留已经完成的进度，未完成的项可重试。FREE 只归还范围内完整的 16 KiB 页，DEALLOCATE 按 Mach 页边界释放。[排除](../kernel/vm.cpp) 环本身、嵌套区及只读共享缓存。保留后台每次四项、16 MiB、私有可写页限制。发布配置仍只开放原有终端路径，未启用桌面实验。

[主机测试](../tests/integration/mac_reclaim.cpp) 使用实际地址检查、受保护映射、来宾内存复制及 fork，替代固定地址分配、释放和文件后备查询。只读注册、1015/1016 跨页中断、重试、缩容、并发消费和计数隔离通过 ASan、UBSan。35 个单测、15 组集成测试、3 个脚本及 141 个 Python 测试通过。两个鸿蒙 ARM64 运行库完成编译链接。发布脚本检查时 C 盘低于 30 GiB，未生成 R31 HAP。未上机，不能据此推断 Safari 或桌面 OOM 改善。

## R30 图形缓冲区的并发释放

参考 [iDroid 409bce73](https://github.com/tiann/iDroid/commit/409bce73505b6e623b97004a45a46ea341dec154)。HSM 的使用计数和写入序号已经在本地锁内更新。此次补齐跨锁使用映射的三个位置。在 [IOSurface](../kernel/iosurface.cpp) 同时保留进程映射和共享分配，[GPU 注册](../kernel/gpu.cpp)使用 GpuPages 持有到递归调用返回。CPU 读取等待完成后才释放引用。[批量附件](../kernel/iosurface_attachments.inc)在等待分区锁前保留引用。沿用鸿蒙 GPU 后端和设备忙时延后回收的策略。

[并发测试](../tests/integration/mac_iosurface.cpp)使用实际的缓冲区和元数据代码，替代 GPU 应答、虚拟内存和任务身份，在 129 次最后引用释放中检查等待、读取失败、设备忙和重新分配。ASan 和 UBSan 通过。完整回归通过 35 个主机单测、14 组集成测试、3 个脚本及 141 个 Python 测试。发布构建相对 R29 的升级校验通过，59 项中只有两个运行库不同。R30 未上机，仍需实测 GPU 显示和内存变化。

## R29 工作线程主动退出和事件移交

参考 [iDroid 79d6430e](https://github.com/tiann/iDroid/commit/79d6430eeeb6691af33e9b931ef3312c48e98d84)。原 HSM 的空闲超时会摘除工作线程，直接 bsdthread_terminate 则只销毁线程端口。R29 在[工作队列](../kernel/threads.cpp)按线程代次查找并移除记录、释放受限名额、更新计数。一个空位只移交给最早可运行的请求，替补分配失败则保留排队请求。普通 pthread 和先前已注销的超时线程不会重复扣减。保留本地空闲回收、Swift 协作线程节流和并发上限。

事件管理权单独记录，避免和数值为 UINT64_MAX 的工作循环混淆。退出时先离开工作队列锁，再向[事件队列](../kernel/kevent.cpp)交回管理权或工作循环。工作循环按线程代次核对服务者，遇到待处理的有效事件只请求一次新服务。没有新增常驻线程。

[调度测试](../tests/integration/mac_workqueue.cpp)直接调用 bsdthread_terminate，替代来宾 CPU 切换、IPC 和事件来源，包含 128 轮并发注销、占满 64 个受限名额、替补创建失败及管理权移交，已通过 ASan 和 UBSan。[事件测试](../tests/integration/mac_port_events.cpp)通过真实事件表检查旧代次、所有者、禁用事件、单次移交和最终回收。完整回归通过 35 个主机单测、14 组集成测试、3 个脚本及 141 个 Python 测试。相对 R28 升级校验通过。R29 未上机，未测得对应用启动数量和常驻内存的实际影响。

## R28 本机连接与外网状态分离

再次复查到 [df429edc](https://github.com/tiann/iDroid/compare/4303b0f16d2c339d9c2df44ad9711fa0fa5d4673...df429edc5f4c9294cc58167cb2c1d0e83bff993d)。新增六个提交涉及 Mach 异常消息、回环路由、IOSurface 映射、工作线程退出、延迟回收和蓝牙音频通道。R28 对齐其中的 [回环路由](https://github.com/tiann/iDroid/commit/bb34ea2f804bc7fb956341074ec4540138f9e1ef)。

R27 的 NECP 客户端只根据主链路返回路径，断网时对本机回环请求也报告无路由。在 R27 主机实现上复现了 127 网段的错误结果。[R28](../kernel/mac_link.h)按客户端参数识别本机地址、远端地址和 lo0 绑定，返回本地、直连、满足请求三个标志及索引 1，不附加外网 DNS、MTU 或全局互联网标志。无上行链路时，单纯监听只返回满足请求。保留鸿蒙真实接口标识、地址、MTU、心跳过期和 DNS 代次校验。没有新增网络信息读取。原有不跟踪客户端的旧路径仍然只提供默认路由。

[路径测试](../tests/test_mac_necp.cpp)覆盖 IPv4、IPv6、IPv4 映射地址、接口名、监听、断网重连、仅局域网、过期 DNS 和不完整参数，通过 ASan 和 UBSan。[实际处理函数](../tests/integration/mac_socket_handlers.cpp)覆盖跨进程 CLAIM、流 ID、写回失败重试、定时器可读性、接口详情。完整主机回归和 141 个 Python 测试通过，补充的跨进程断言已单独复跑。发布构建及相对 R27 升级校验通过。

R28 为离线候选。该修复只涉及本机连接和监听的路径状态，不能由此推断 Safari 的外网访问、换站或内存压力问题已解决。此前 Pro S 的浏览记录仍以 R23 为准。

## R27 启动目录、重定向和错误返回

R26 在切换目录之前解析相对程序名，子进程又直接读取来宾动作数组。文件打开走独立的宿主 open，失败后仍可能进入新映像。R27 在 macOS 档使用[启动动作快照](../kernel/mac_spawn_files.h)，先验证 1040 字节一条、最多 256 条的操作，再确定目标程序。预检不执行创建和截断，按顺序模拟 CHDIR、FCHDIR 和描述符来源。支持先打开目录、复制、关闭原描述符、切换其他目录、再用副本切回。文件描述符路径和真实 inode 对应关系沿用[现有目录实现](../kernel/path.cpp)。

文件动作通过[普通打开路径](../kernel/bsd.cpp)保留只读卷、虚拟设备、用户卷和创建者记录。保留原有网络描述符继承、运行时私有端点和同号复制行为。有动作的普通 fork 复用 R25 的完成通知，失败在进入新映像前返回给父进程，由 R26 的失败回收路径处理。没有动作且未指定 SETSID 时不新增握手。

[40 次 Linux fork](../tests/integration/mac_spawn_files.cpp)覆盖只读卷写拒绝、缺少文件、描述符和目录继承、操作顺序、快照后篡改输入与父进程隔离。使用实际打开、挂载表和目录代码，网络复制与关闭在该测试中使用普通文件替身。测试通过 ASan 和 UBSan。完整回归通过 35 个主机单测、13 组集成测试、3 个脚本和 141 个 Python 测试。未签名发布构建通过相对 R26 的升级校验。Pro S 仍保留 R24。

限制包括 SETEXEC 已终止其他线程后无法回滚晚到的错误，前序动作已经产生的文件副作用也不会被撤销。未知动作返回 ENOTSUP，尚未实现 fileport 类型的复制动作。CLOEXEC_DEFAULT 仍沿用原来的 1024 项范围。加入握手后还需在真机测试启动时间、阻塞的文件操作、Terminal 重定向和 Safari。

## R26 进程组和子进程回收

在 Linux 主机上抽出 R25 的 wait4 处理函数，使用小型进程表和两个真实子进程。父进程和仍在运行的子进程属于第 30 组，第 32 组的子进程先以 20 退出。带 WNOHANG 的 wait4(0) 和 wait4(-30) 各跑一次，均误收了第 32 组的 PID 32。正确结果均为 0。此前代码只翻译了正数 PID，其他选择都落入宿主 waitpid(-1)。

* macOS 档下单独的 POSIX_SPAWN_SETPGROUP 在[创建子进程](../kernel/proc.cpp)时确定来宾组号，0 表示由新进程领组。SETEXEC 和 setpgid 共用[组与会话校验](../kernel/mac_spawn_session.h)。组长退出后允许加入同会话仍有成员的组。继续按 HSM 的 PTY、会话、用户和进程身份校验传递终端信号。
* [wait4 和 waitid](../kernel/mac_wait.inc)按来宾身份选择，含两个 nocancel 入口。对子进程的观察和回收按父进程串行，睡眠期间不占用锁。先观察 Linux 事件、转换 Darwin 状态并写回来宾，再按同一 PID 和事件类别消费。WNOWAIT 和写回失败都保留状态。明确区分父进程尚未完成创建、未向来宾返回 PID 的失败启动、已托管的孤儿。保留原来的退出通知、任务清理、进程组内存统计及休眠采样。
* [73 次真实 fork](../tests/integration/mac_wait.cpp)覆盖上述两项回归、指定组 1、暂停与继续、异常退出、来宾 UID、退出码、资源使用、不可写页、托管和失败启动。其中 64 轮同时由组等待和 PID 等待竞争同一子进程。该测试也通过 ASan 和 UBSan。使用实际等待逻辑、共享锁与写回路径，精简进程表和任务销毁回调。另通过 96 次会话 fork。发布构建、相对 R25 升级校验、35 个主机单测、12 组集成测试、3 个脚本和 141 个 Python 测试通过。

R26 仅完成离线验证。未在 Pro S 上验证 launchd、Terminal 和 Safari。尚未对齐完整的信号投递、SIGCHLD 自动回收、取消点、文件动作及进程组信号。两种等待入口仍共享同一等待实现。没有证据将这两次跨组误收与 Safari 联网错误或宿主退出直接关联。

## R25 子进程会话与终端

2026-12-28 复查至 [iDroid 4303b0f1](https://github.com/tiann/iDroid/compare/b9e3324f5eca62a26ee5426a4cbd73b8ec863127...4303b0f16d2c339d9c2df44ad9711fa0fa5d4673)。这两次提交涉及 Android 显示矩阵、可交换图像、硬件 sRGB 视图与帧调度测试。没有改到本次参考的线程枚举、会话或 DNS 路径。HSM 的鸿蒙 GPU 提交和早释放逻辑保持原样。

R24 和以前的 HSM 在 posix_spawn 指定 SETSID 时只调用宿主 setsid，未检查返回值，来宾仍继承父进程的会话号和控制终端。父进程在子进程执行文件动作之前就可能返回成功。

* R25 在 macOS 档将显式 SETSID 的完成点移到文件动作和会话建立之后。[父子同步](../kernel/mac_spawn_session.h)仅为这类真实 fork 临时映射一个共享状态字。文件动作不会关闭它，进程槽复用不会把另一名子进程的结果交给父进程。父进程用不回收状态的 waitid 检查提前退出，在共享锁之外等待。30 秒超时后拒绝迟到的成功，迟到子进程在进入新映像前退出。超时不能立即终止仍阻塞于文件操作的子进程。
* [进程表](../kernel/proc.cpp)和[终端](../kernel/mac_pty.h)按同一顺序更新。新会话和进程组采用来宾自己的 PID，清除继承的控制终端、设备号、前台组及 /dev/tty 绑定。保留已打开的描述符和原会话的 PTY 代理。宿主会话创建失败时保留原记录并传回 Darwin 错误。来宾初始进程仍允许继承宿主组长的例外。对 SETPGROUP 和 SETSID 同时指定的冲突，在分配任务前检查。没有返回 PID 的失败子进程经[现有回收器](../kernel/mac_orphans.h)核对父子关系和两侧 PID，再精确等待。
* [96 次 Linux fork](../tests/integration/mac_spawn_session.cpp)使用真实 setsid、文件动作、套接字端点、终端查找、共享 futex、waitid 和 waitpid，进程表由小型测试记录代替。包含成功、来宾和宿主组长冲突、提前退出、超时后迟到和已被其他等待者回收。另测[失败子进程和孤儿回收](../tests/test_mac_orphans.cpp)。R25 通过发布构建和相对 R24 的升级检查，未在 Pro S 上安装。

仍需验证 Terminal 启动 shell、前台作业控制与重开。单独 SETPGROUP、SETSIGDEF、SETSIGMASK、文件动作错误传播及组信号语义尚未全部对齐。没有让来宾组号直接指向宿主进程组。未调整应用准入和内存预算。R24 和 R25 均不能从这组测试推断 Safari 连续浏览稳定。

## R24 线程身份和 Mach 消息交付

对照 [iDroid task_threads](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/mig.cpp#L1083) 和 macOS 26.1 SDK 的 mach/task.h，HSM 现在接受本任务的 24 字节请求。回复为 56 字节，包含一个带外端口数组、NDR 和四字节计数。沿用 1024 个存活线程的登记上限。不能用它列举其他任务。还没有验证所有线程策略和异常端口。

* [线程表](../kernel/signals.cpp)在读取时保护待回收的宿主线程栈，按映像代次排除旧线程。[端口表](../kernel/ipc.cpp)按任务、类型、端口槽和分配代次核对每个线程。每个结果向消息移交一个发送权，接收者有责任逐个释放。取消回复直接由消息队列回收。线程死亡后再接收得到失效标记。旧名称分配给其他对象也不会转移到新对象。工作队列仍复用宿主线程。
* 对普通带外数据和端口数组均检查来宾映射结果。失败的描述符返回空地址、零长度，接收返回 MACH_RCV_BODY_ERROR 和 MACH_MSG_VM_SPACE。保留其余成功交付的描述符和 kevent 接收位置。仅在映射成功后把数组中的权利转为接收方名称。失败时按端口代次释放。没有证据表明之前 Safari 退出时走到了这个分支。
* [主机 IPC 测试](../tests/integration/mac_port_events.cpp)使用实际队列、端口和 kevent，模拟线程来源和接收方 VM。覆盖 256 次成对枚举与释放、跨任务拒绝、取消、短缓冲区、exec、最后一个名称释放后重新取得，以及在映射期间由另一线程销毁并复用同一槽和名称。普通与 ASan、UBSan 构建均通过。[线程栈测试](../tests/check_fork_stacks.py)另用真实 fork 校验线程表和映像代次。设备启动情况见[内建应用记录](builtin-apps-26B131.zh-CN.md)。

## R22 与 R23 的进程管理和上游复核

截至 2026-12-28 复核到 [iDroid b9e3324f](https://github.com/tiann/iDroid/commit/b9e3324f5eca62a26ee5426a4cbd73b8ec863127)。HSM 已能让 launchd 和 RunningBoard 共同维护进程优先级。仍有启动策略、桌面恢复、跨进程资源与系统服务的差异。[Safari 实测](builtin-apps-26B131.zh-CN.md)有一次连续换站成功，也有同包换站时整个会话退出。

### launchd 和 RunningBoard

* [启动与进程状态](../kernel/mac_memory_priority.h)从已检查的启动属性读取优先级、进程类型和重新拉起提示。区分请求值、实际优先级、RunningBoard 的保护请求和任务忙闲。R23 修正了先收到保护请求再执行 SETEXEC 时，启动参数可能覆盖先前优先级和附加数据的问题。仅忙闲转换或失败的请求不阻止首次赋值。
* [控制接口](../kernel/mac_memory_control.inc)实现单个进程与列表查询、组优先级修改、进程托管、活跃与非活跃限额读写、非活跃时的优先级保护。跨进程控制检查来宾权限。对组内输入先校验再应用，进程表加锁期间不访问来宾缓冲区。限额保存在来宾进程表，鸿蒙仍按自己的策略管理整组。未实现完整 jetsam 快照、全部新版列表字段或按单进程限额强制终止。
* [空闲服务回收](../kernel/proc.cpp)继续核对前台、终端、任务代次、CPU、IPC 队列与采样时间。保护请求未撤销、中高重启倾向或尚未达到空闲期的进程不提前回收。保留 HSM 的换页、原生压力通知和 GPU 路径。未引入定时杀应用的策略。上游的 [macOS 分支](https://github.com/tiann/iDroid/blob/b9e3324f5eca62a26ee5426a4cbd73b8ec863127/kernel/proc.cpp)也不启用长期空闲清理器，交换压力下分级结束进程是另一套逻辑。
* R22 诊断会话中 launchd 读取优先级列表的最高计数为 64，处理带优先级或重启标志的启动属性为 1024，后者统计解析次数，不能据此计算成功启动数。Safari 启动后见 RunningBoard 读、写限额各 16，托管 4，保护请求 8。另有读取限额失败的计数 2，采到 ESRCH，未采集目标进程身份，无法确定请求对象。未采到 Safari 或 WebKit 直接查询压力 sysctl 的证据。用 [汇总工具](../tools/macos/summarize_desktop_probe.py)逐次会话统计，某一错误码只代表采到该错误，失败总计数由同角色和操作的所有错误共享。

### 适配鸿蒙的内存通知

R22 同一窗口换站前，来宾进程估算为 3513 MiB，已达到该档的窗口余量保护条件，仍低于原浏览器进程组的 3800 MiB 通知门槛。R23 在[现有回收周期](../kernel/ipc.cpp)内给这个区间补充一次向浏览器请求清理缓存的机会。

提前通知限于已有 3456 MiB 窗口预算的精简桌面档，要求已测用量达到该值、任务全部有测量值、最新测量未满两秒、当前回收已生效且余量继续紧张。至少两个同组内容进程各自存活满两秒，并且只能找到一个符合条件的图形客户端。若存在多个符合条件的客户端则跳过提前通知。沿用订阅、任务代次、启动宽限、恢复通知和冷却规则。原有高压路径不变。未增加内存配额、拦截新网页或直接丢弃网页资源。相关[回放测试](../tests/test_pressure_samples.cpp)覆盖 R22 采样、机型边界、缺测、过期、仅有预留、归属冲突、恢复和重复请求。

### 911 项启动任务

用相同 26B131 原件重放 [mac-18](https://github.com/tiann/iDroid/commit/19cd15c640d0264fa55d4604729073704894272e) 的目录和缓存裁剪。相较原评审，唯一变化是恢复原厂 com.apple.replayd。HSM 已同步此项，未设置自动启动或授予屏幕录制权限。新旧两套上游输入生成的 124 项事件调整和独立更新试验清单均逐字节一致。上游新缓存可见 775 项，目录可见 771 项。HSM 精简桌面在 911 项中可见 759 项，其中 6 项缺少程序。

按第 2 节的五类条件和 MachServices 口径，当前还剩 74 项触发条件差异，涉及 174 条声明。另有 82 项仅上游两份视图均可按需启动，涉及 251 条声明。HSM 还保留 67 项上游两份视图均去掉的服务，涉及 283 条声明。保留本地账户、网络和硬件能力，这三组数量不能相加作为待移植清单。可见性与完整的服务应答分别验收。

最新提交 b9e3324f 还为 Android 的独立 GPU 显示进程增加限频恢复。HSM 的整组退出、显示子进程退出和桌面短时无帧需要分开识别。本轮没有让 HSM 自动重启，也没有把它当作 Safari 退出原因。

## R20 联网与 R21 内存状态

R20 已按上游的做法让网络助手接手原生域名查询的 XPC 接口，沿用鸿蒙默认解析器及原版 configd。诊断包同一 HTTPS 请求从 -1009 变为 HTTP 200，普通包的 Safari 也能显示两个公开站点的正文。[Pro S 记录](builtin-apps-26B131.zh-CN.md)同时保留了两个 OomKiller 事件。R21 补齐旧套接字入口对 .local 的过滤，与 XPC 入口一样避免发给单播解析器。尚未实现多播发现。

[上游从 bd5541f4 到 820e8b52](https://github.com/tiann/iDroid/compare/bd5541f42cf08de3fe15bb90cbbb7b70874c1626...820e8b520d904efaf17154fd193f9e0668c656df)新增的五个提交没有改动 kernel、guest/dns 或 tools/fwprep/macos.go。GPU 的 Memoryless 纹理清除优化没有纳入本次改动。

R21 对照 [iDroid 的内存查询](https://github.com/tiann/iDroid/blob/820e8b520d904efaf17154fd193f9e0668c656df/kernel/bsd_sysctl.cpp)，将 [vm.memory_pressure](../kernel/bsd_sysctl.cpp) 与 kern.memorystatus_vm_pressure_level 接到同一份[状态](../kernel/mac_pressure.h)。可用比例低于 25% 为警告，低于 12% 为严重。鸿蒙通知和当前任务的压力信号可以提高等级。已有的桌面缓存回收期间至少报告警告。两秒前的采样不再沿用，查询时重读 MemAvailable。只有 MemFree 时不据此报告严重压力。

HSM 保留三处差异。kern.memorystatus_level 与 memorystatus_get_level 仍返回整机可用比例，不因回收状态而把它改为 20%。vm.swapusage 按来宾可见容量等比报告，单位为字节，按 16 KiB 页取整。查询不会改变新窗口准入、进程生存期或鸿蒙回收策略。未引入上游主动结束来宾进程的策略。

将 R20 的 31 个去重缓存回收日志样本逐一送入 R21 的分级函数，假设没有额外宿主或任务通知。按日志中的整数 MiB，16 个样本的可用比例低于 25%，其余 15 个仅因正在回收缓存而报告警告。这些日志只覆盖回收时的部分时刻，不能计算整个会话处于压力状态的比例。尚无 WebKit 实际查询该接口或减少占用的实机证据。[集成测试](../tests/integration/mac_memory_status.cpp)覆盖压力恢复、跨进程读取、交换空间结构与机型隔离。

## R18 与 R19 源码进展

R18 补齐了[显式网络客户端移交](app-service-compatibility.zh-CN.md)的参数、授权、接管与撤销。Linux 主机用真实 fork 和描述符测试，不代表 WebKit 在设备上使用了该动作。缓存默认值按[旧版实机对照](builtin-apps-26B131.zh-CN.md)限定在导入桌面的 20 至不足 28 GiB 档。

R19 对照 [bd5541f4 的 IOSurface](https://github.com/tiann/iDroid/blob/bd5541f4/kernel/iosurface.cpp) 和 c9b2c384。方法 9、10、11 共享属性字典，支持单键、整字典、对象引用和带外输出。方法 27 与 trap 9 按 22 组字段更新，trap 8 只清矩阵、原色和传递函数。方法 58 在没有事务生产者时返回空列表。大于缓冲区的读取返回空间不足。未实现事务生产和通知投递。

HSM 继续使用原有客户引用表和 GPU 异步回收。属性内容仅在写入时使用共享内存，单表最多 2048 键、4 MiB，每会话已发布的有效内容最多 32 MiB。这些数值不包含内存分配器取整和临时编码开销。仅更新图像批量字段不分配字典。最后引用释放时先回收属性，像素仍等待 GPU 确认。[主机集成用例](../tests/integration/mac_iosurface.cpp)使用文件和 memfd 两种后端，真实 fork 和进程退出，GPU 忙和释放用受控返回值模拟。25 轮及 ASan、UBSan 单轮通过。实机桌面能启动，未验证 Safari 视频颜色或原生硬件解码。

## 2026-12-28 复查至 bd5541f4

[本次上游区间](https://github.com/tiann/iDroid/compare/e3aeb396eed1347de1facd94cec3c09043c2ce0e...bd5541f42cf08de3fe15bb90cbbb7b70874c1626)有 22 个提交、90 个文件变化。Mac 专用的 `tools/fwprep/macos.go` 仅更新了注释。用新提交的源码、go.mod、go.sum 和原评审的 26B131 输入重新运行 Mac 清单裁剪逻辑，911 条目录和缓存记录与旧回放逐字节相同，`direct.json` 的 SHA-256 为 `229e34ce06eaf2bce90b474df7456def189825f17fe449f21c4c139c83372936`。回放沿用 R14 的 HSM 输入以隔离上游变化。当前 R17 普通版沿用 R16 的 124 项按需调整，保留 342 条 Mach 服务声明。剩余 74 项触发条件差异和另一批 82 项服务可见性差异须分开评估，不能把 124/198 当作整体适配进度。

仍有几类行为需要单独对齐和验证。

* [进程回收](https://github.com/tiann/iDroid/commit/12c9869d)让交换压力下刚被回收又迅速重启的服务获得保护，并保留低内存例外。此策略使用宿主整机信号，不能直接推断鸿蒙应用组的余量。
* [IOSurface 复用](https://github.com/tiann/iDroid/commit/c9b2c384)和[写入完成后释放 CPU 锁](https://github.com/tiann/iDroid/commit/71f4326c)涉及跨进程资源寿命。本轮没有把它们移植到鸿蒙图形桥。网络委托接管、XPC 实例及退出后的资源回收也没有完成等价验证。
* [本地管理员授权](https://github.com/tiann/iDroid/commit/9de71863)处理 Mac 本地授权框。它不能证明 Apple 账户能够登录。[固件缓存写入顺序](https://github.com/tiann/iDroid/commit/bd5541f4)涉及安装期间的持久化，与运行时选择哪些只读区间保留文件映射是两个阶段。

## 结论与取舍

**建议把接下来的适配重点移到 Darwin 接口的行为和原生服务的生命周期。** HSM 已经在运行苹果的应用、框架、launchd、WindowServer 和账户服务。最值得收回的自定义逻辑，是内核里代替原生服务判断“哪个应用此刻应该能启动哪个帮手”的规则。遇到通用接口缺失，再加一个进程名例外，下一次同一调用换成另一个客户端、另一个用户域或一次重试，就可能再失败。

这不意味着改得越少就越兼容。上游在某些地方比 HSM 更主动，甚至会改变 XPC 的实例隔离范围、替换 DNS 服务、关闭多项 Apple 账户依赖。它有两项做法特别值得借用。

1. **把服务是否可发现、何时自动启动、能否完成请求分开。** 用固件准备阶段的一套规则生成同一版本的服务清单、缓存和必要的辅助配置。尽量保留原始 Mach 服务入口，让 launchd 按客户请求启动。对不具备条件的能力给出准确的不可用结果。
2. **把共性问题解决在接口本身。** 例如同一份文件能否跨进程传递、进程退出时最后一份权利由谁释放、网络委托能否由指定进程接管、终端父进程何时知道子会话已建立。应用和服务会依赖这些行为，包括失败后的行为。

我建议第一轮冻结新增按应用放行的规则，**保留 R11 的身份服务修复、R12 的按需服务和 R14 的文件清理**。用诊断包先定位一次失败停在查询、创建、应答、网络、绘制还是宿主终止。暂不提高进程上限、不切 NCP、不批量启用后台任务。

## 依据和边界

本次核对的 [iDroid main](https://github.com/tiann/iDroid/commit/e3aeb396eed1347de1facd94cec3c09043c2ce0e) 为 `e3aeb396`，HSM 为 `e01ddc93`。与上一次看的 `97075175` 相差一个提交。[#5385](https://github.com/tiann/iDroid/pull/5385) 整合 iOS 和 tvOS 辅助进程，也改了共用代码。Mac 的 `tools/fwprep/macos.go` 没变，仍单独安装 Mac 辅助程序。不能把 iPhone 的功能算到 Mac 头上。

还有一个更重要的时间差。[HSM 声明的基线](../THIRD_PARTY_NOTICES.md) `98546467` 在上游 [Mac Aqua 桌面引入](https://github.com/tiann/iDroid/pull/431) 之前。该基线的树里没有 `tools/fwprep/macos.go`、`kernel/fileport.cpp`、`kernel/wifi.cpp`。基线到本次上游可达的新增提交为 1,798 个，包含其他系统、工具和合并记录。HSM 也融合了 iHarmony、Mine 和后来的选移，不能当作“欠了 1,798 个 macOS 修复”。两个 Mac 实现在共同基础上分别演进，这比只看最近一个版本有解释力。

[上游支持说明](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/README.md#L51)把 MacBook Air M1 的 macOS 27.2.1 标为实验性。[Safari 全屏反馈](https://github.com/tiann/iDroid/issues/4978)和[已连接无线网络的反馈](https://github.com/tiann/iDroid/issues/3806)说明有用户走到了这些阶段。[IOSurface 表耗尽反馈](https://github.com/tiann/iDroid/issues/5394)和[蓝牙说明](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/KNOWN-ISSUES.md#L6)也显示仍有明确限制。本次没有相同硬件、同一数据卷状态下的 Android 与鸿蒙并排实测，无法给出两边的总体成功率。

本次直接执行了启动配置重放、原版二进制和共享缓存检查、两套 fileport 传输代码的 Linux 主机测试。设备方面只复查已有脱敏统计。[R11 四应用](builtin-apps-26B131.zh-CN.md)曾完成菜单切换、退出和重开，首份候选与最终候选的测试覆盖不同。R12 至 R14 没有新增设备验收。下文把代码路径、离线结果和旧实机现象分别注明。

## 1. 两边把操作系统的边界放在哪里

读一条实际的调用链比数适配文件更有用。用户点 Dock 图标后，LaunchServices 和 launchd 安排任务，来宾通过 Darwin 的进程接口创建执行环境。程序启动后还要用 Mach 消息向服务取得端口，通过 XPC 获得回复或传送文件，再通过 AppKit、WindowServer、IOSurface、Metal 合成窗口。只要后台服务一直不回复，前台进程和窗口可以都存在，用户仍然无法操作。

[上游架构说明](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/docs/architecture.md#L8)与 [HSM 入口](../README.md)所描述的骨架相同。两边都让 ARM64 执行原版来宾代码，映射 Mach-O、dyld 和共享缓存，iKernel 提供 XNU 的部分用户空间接口。普通新进程有宿主进程和独立地址空间，跨进程共享内核对象。两边均要实现 Mach、BSD、IOKit、文件系统和设备适配。说“iDroid 用原版 XNU，HSM 自己重写系统”与实现不符。

HSM 的特殊之处集中在三层。

- **宿主层值得保留。** HarmonyOS 的系统卷导入、原用户卷、ArkUI 生命周期、图形提交、宿主真实电池和默认网络、授权与撤销都应留在本地。Android 的设备权限、网络回调、内存回收环境无法直接替换。
- **通用接口层值得追上游。** fork、exec、fd、Mach 权利、等待、退出、路径解析、网络状态机等应尽量共享一种可测试的行为。上游若恰好根据 iOS 语义实现，仍要按 Mac 的固件调用复核。
- **应用决策层值得收缩。** [默认桌面入口](../harmony/entry/src/main/cpp/ohos_entry.cpp#L2148)会启用一批名称里带 `MINE_TEST` 的正式策略。[进程代码](../kernel/proc.cpp#L4936)在决定创建任务时还会查看具体服务、请求者、前台窗口、资源组、登录会话和保留位置。[面板依赖](../kernel/mac_pane_dependency.h#L13)甚至要理解某项 XPC 是按客户端实例化的。这里存在第二套服务调度逻辑，最容易与 launchd 分歧。R13 探针另有编译开关，普通包关闭，不能把全部测试命名的选项都视作正在运行的诊断。

### 普通 arm64 的回调桥是否妨碍原版系统应用

我从 26B131 的应用、设置扩展、启动任务及补充的 WebKit、命令行入口中汇总了 963 个不同路径。按无显式架构偏好时的优先级解析 fat 或 thin 镜像，能读到符号表的 948 个全部选中 arm64e 的 MH_EXECUTE，包括 Safari、WebKit.WebContent、系统设置、AppleIDSettings、identityservicesd、Terminal。其余 15 个没有纳入，包含脚本和未解析项。这个样本不代表第三方程序。

[HSM 的切片排序](../kernel/mac_arch.h#L20)与[上游默认选择](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/loader.cpp#L1449)都优先 arm64e。HSM 还尊重显式偏好。[按镜像的 ABI 选择](../kernel/mac_abi.h#L26)在 arm64e 上不会启用普通 arm64 的 C++、TLV、字符串和回调改写。[加载器](../kernel/loader.cpp#L1761)另有条件式原生视频适配。结论是保留第三方兼容桥，单独验证普通 arm64、混合库和视频路径。当前样本不足以把内建应用的普遍故障归到这组桥接代码。

## 2. 同一份固件上，服务入口和唤醒条件是两件事

我在临时目录执行上游 [pruneMacLaunchd](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L1398) 及其依赖。输入为原厂启动缓存、Agent 清单和程序存在性，Daemon 目录由该函数重建。HSM 侧执行当前 C++ 目录筛选器和 R12 四份只读副本处理，再按程序存在性筛选。原缓存共 918 项，去掉 7 个 LaunchAngels 后，比较 487 个 Agent 和 424 个 Daemon。排除非任务的 jetsam 配置。没有启动苹果程序，也没有对真实卷写入。

只把 `RunAtLoad`、`KeepAlive`、`LaunchEvents`、`StartInterval`、`StartCalendarInterval` 中至少一个值非空且为真记为“有触发条件”。这不覆盖 socket、其他服务主动调用、会话、禁用条件或全部调度规则。**下列数字不能直接换算成开机进程数或内存。**

- HSM 默认精简桌面筛选后可见 758 项，6 项未找到程序，余下 752 项中 373 项有上述条件，379 项没有，623 项声明了 MachServices。
- iDroid 裁剪后的启动缓存保留 774 项，目录保留 770 项。两份各有 41 项带上述条件，分别有 643 和 640 项声明了 MachServices。这里统计的是裁剪函数产物，未叠加之后的自有服务注册、首次启动及迁移。
- 在两份上游视图都保留、都无上述条件、且有 MachServices 的任务中，**198 项在 HSM 仍带触发条件**，涉及 516 条接口声明。其中 171 项带 LaunchEvents，31 项带 KeepAlive，16 项带 RunAtLoad，存在重叠。它们包括 webprivacyd、Safari.SafeBrowsing.Service，也包括 powerd、用户域 akd 和 accountsd。直接删掉这一组的触发条件会冒电源和登录回退的风险。
- 另有 **82 项**在 HSM 精简视图不可用、在上游两份视图都保留且无上述条件，涉及 251 条声明。反向还有 **67 项**有 MachServices 的任务在 HSM 有程序且可见，上游两份视图均移除，包括多个账户、云和索引服务。这种双向差异说明，决定体验的是保留的服务是否满足当前功能的依赖。

### 核对原版应用到底声明了什么

读取 66 个应用主程序 XML entitlement 内允许查询的全局 Mach 服务名，共 1,145 条。按端点名与上面的组别求交集。它们只说明声明过查询权限，框架内部、其他授权方式和间接调用都可能漏掉。不同域有同名端点时无法靠名字确定实际提供方。

82 项里只有 18 项与这份样本匹配，涉及 22 个应用、32 个不同端点和 69 条声明。Safari 自己的 92 条声明中有 5 条落在这里，分别关联生成式功能、系统更新和 trial 状态。**没有依据把这五条都当成普通网页导航的前置条件。** 反向 67 项中有 34 项与声明匹配。Safari 对 `com.apple.dmd.policy` 也有授权，直接套用上游清单可能撤掉本地已有覆盖。

系统设置主程序的 4 条匹配全部指向 linkd，在 198 项里。它自己的这组声明没有覆盖此前日志里反复查询的 assistant 服务。R12 的做法恰好说明了间接依赖的重要性。根据真实缺失查询恢复 assistantd、intelligenceplatformd、contextstored，去掉三项 LaunchEvents，保留 31、11、1 条 Mach 声明。四份文件前后摘要和结果均已复核，三项在上游也都属于保留入口、无五类触发的集合。详见[按需服务记录](app-service-compatibility.zh-CN.md#L7)。

### 为什么不能仅改启动目录

HSM 的[目录枚举](../kernel/bsd_fs.cpp#L1854)在 PID 1 的特定目录上过滤条目。[R12](../kernel/mac_launch_demand.h#L22)同时覆盖这三个服务及启动缓存，[创建和打开副本](../kernel/system_jobs.cpp#L454)失败可整体回退。其他被过滤的条目不能由此推断已从缓存、直接路径和实际注册表一并消失。因此上面的 HSM 数字表示筛选视图，真正的服务可达性需要在 launchd 里单独验证。

iDroid 把[缓存](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L1078)、[独立清单](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L1551)、[迁移版本](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L1145)放在同一准备流程里。实测仍有 AMPDeviceDiscoveryAgent、familycircled、homed、spotlightknowledged 四项在缓存保留，目录移除。上面的 198、82、67 组都要求两份上游视图一致。上游还单独启用 [MenuBarQFA](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L947)来选用原生菜单栏宿主，这与无线关联数据是否完整是两个问题。

**推荐的落点**是在导入或启动准备期，从已验证的原件生成一份带版本的派生配置，同时输出目录视图、启动缓存和确有需要的 XPC 元数据。沿用 HSM 只读副本和全组回退。每个例外写明服务域、端点、去掉哪项触发、保留原因、验证用例及撤销条件。新固件不套旧偏移。设备端用“实际读取版本 → 查询取得有效发送权 → 服务首个有效回复”判定生效。打开 plist 或出现进程都只算中间步骤。

## 3. 创建进程时，谁决定服务能不能启动

两边进程表都是 512 项。[上游创建进程](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/proc.cpp#L3693)在这一阶段寻找未使用、清理已完成的槽位，然后分配 IPC task。上游另外有权限、启动和压力策略，也有[按名称保护的核心进程](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/proc.cpp#L2112)。它并不完全放任系统自行回收。

[HSM 默认虚拟桌面](../kernel/proc.cpp#L116)在同一张表里先按用途选范围，普通服务的基础边界为 181，网页相关为 198，应用为 202，终端相关可到 208。后面还会预留或借用特定位置。这几个数字是索引分界，不能视为可同时打开的应用数或四份独立配额。

具体风险在 [crowded 分支](../kernel/proc.cpp#L4977)。满足条件时先跳过普通空位搜索，后续再由[会话、面板与请求者](../kernel/proc.cpp#L5267)等规则争取特定位置。最后没有位置、或分到位置后无法建立 IPC task，[都会返回 EAGAIN](../kernel/proc.cpp#L5523)。例如应用主进程已经拿到位置，某个按需服务仍可能被拒绝，前台随后同步等待。这个机制能解释一种卡顿，尚未证明某次 Safari 或登录卡顿恰好走了它。

**建议先记录同一请求在两种规则下的不同决定，不改变运行决定。** 沿用现有 SpawnFailure 的 Slots、Task 等分类，在 Slots 内分出普通可用位置、被保留的空位、过期采样、待清理、服务策略和真正满表。记录后续是否获准、服务是否回复及等待时长。对照规则只读现有状态，不能多占槽位或修改计数。若所有卡住的请求当时已获准，这条假说就该降级。若资源充足但特定服务被持续阻挡，优先去掉那条误判，逐步以域、资源占用和真实前台事务代替应用名。

### 一个可以衡量收益的反例

上游 [#2248](https://github.com/tiann/iDroid/pull/2248) 把 SetStoreUpdateService 和三个音频辅助服务从每个客户端一份的 Application 改成每用户一份的 User。[写入逻辑](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L1016)同时涉及缓存和磁盘 Info.plist。本次重放证实四项缓存都从 Application 变成 User，磁盘同步依据源码，未执行完整装机。

HSM 则在 [mac_pane_dependency.h](../kernel/mac_pane_dependency.h#L13) 和 [mac_local_services.h](../kernel/mac_local_services.h#L162) 中保留 SetStoreUpdateService 的客户端差异并为它分配位置。复查 R11 的进程短名采样，桌面 88 个前台样本每个都匹配 2 份，合计 RssAnon 中位数 26.13 MiB。另一次 Safari 的 34 个样本每个都匹配 3 份，中位数 39.00 MiB。按同 UID、短名、采样前后相同 PID 与启动时间筛选，无法由此证明请求归属或可回收量。其余三个音频服务没有这组数据。进程 RSS 相加也不能当作去重 PSS。

这说明重复实例确实值得计量。上游注释提到的实例数和内存规模没有在这两组样本重现。改变实例作用域会使不同客户端共享状态和故障，尤其要检查权限、取消、并发与异常退出。**默认保持原型。** 只有确认某个服务无客户端私有状态、权限与会话隔离等价、实测收益足够，再做独立实验。更不能把账户、密钥或授权服务合并。

## 4. API 要比到返回值、所有权和退出时机

三个源码快照分别为项目声明基线、上游当前版本、HSM R14。按相同范围统计显式分发入口，BSD 为 291 / 355 / 303，Mach trap 为 50 / 52 / 52，MIG 为 53 / 97 / 68。当前两边共有 BSD 301 个、Mach trap 52 个、MIG 66 个。上游单侧多 54 个 BSD 和 31 个 MIG 名称，HSM 单侧各有 2 个，例如两项 VM purgable control 的 MIG 分支。

统计范围为 `kernel/bsd*.cpp`、`kernel/mach.cpp`、`kernel/mig.cpp` 里的具名 case，对照各自生成的编号表。没有展开全部条件编译、其他源文件、间接调用和别名。一个分支可能仅返回成功或不支持，别处也可能提供相同功能。HSM 的[未命中 BSD](../kernel/bsd.cpp#L2587)通常返回 ENOSYS，[未命中 MIG](../kernel/mig.cpp)会返回 MIG_BAD_ID。不能把这些数字当作兼容率或直接排一个“补满 85 个接口”的任务。

为判断优先级，又在与 ext4 主缓存逐字节相同的 arm64e 缓存上核对 81 个子缓存 UUID，从 4,115 条映像索引里按名称选了 49 项检查 LC_SYMTAB。以下只引用 macOS 路径，排除 iOSSupport 的重名项。**未定义外部符号能证明这个二进制引用了接口，不能证明某次操作实际执行过，更不能给出调用频次。** 共享缓存优化、动态解析、间接调用也会漏项。

### 4.1 同名 Mach trap，传出的上下文不同

两边都有 `host_create_mach_voucher_trap`。[HSM](../kernel/mach.cpp#L362)只支持部分 bank/persona 信息，并明确消息不带 voucher。[上游](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/mach.cpp#L386)也只实现部分属性，但 [IPC 消息](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/ipc.cpp#L1102)会校验、持有或释放 voucher 权利，并处理接收方是否要求这份上下文。[MIG](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/mig.cpp#L2067)补了线程 get/set/swap，线程复用时也要清理。[#4767](https://github.com/tiann/iDroid/pull/4767) 和 [#4815](https://github.com/tiann/iDroid/pull/4815) 应一起理解。

真实 libxpc 引用了 voucher_create_with_mach_msg、voucher_mach_msg_set、voucher_mach_msg_clear。CoreFoundation、Security、SystemConfiguration 也引用了相关入口。它们支持把这组行为纳入基础测试。不能因此断言 Apple 账户失败是因为丢了身份。测试要覆盖发送失败、接收方未请求、非法权利、嵌套调用、线程复用和取消。没有合法上下文时保持原有权限，不构造身份。

### 4.2 文件传递的实测差异

WebKit 和 libxpc 同时引用 fileport_makeport、fileport_makefd，SystemConfiguration 也引用 makeport。文件经 XPC 送出时，接收方应取得同一打开文件的引用，保留偏移与访问模式。单纯按路径重开会改变行为。

HSM 的 [HarmonyOS 构建](../harmony/entry/src/main/cpp/CMakeLists.txt#L3)启用 `MINE_TECH_PREVIEW`，在 [ipc.cpp](../kernel/ipc.cpp#L839) 使用 [Pool<128>](../kernel/mac_fileport.h#L13)。启动时预先建立高位 socket 端点，借助 SCM_RIGHTS 和 MSG_PEEK 保留文件。输入 fd 也有 0 至 1023 的边界。[bsd_misc.cpp](../kernel/bsd_misc.cpp#L84) 中另一个 4096 项分支不代表这个构建。

[上游实现](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/fileport.cpp#L31)有 4096 个键槽，8 个普通文件共享队列，超过后按需持有私有引用。可用时走 pidfd，否则可走 Unix socket 转交。最后一份发送权释放、持有进程退出、失效键重用都需要协调。

**同输入实测，共三轮。** 在 Linux x86_64，RLIMIT_NOFILE 为 8192，对同一临时文件同时保留最多 256 个键。上游强制关闭 pidfd，走后备路径。每轮结果一致。

- HSM 初始化当前测试进程多 128 个 fd。前 128 个键成功，再取一份得到 Linux ENFILE（23），持有阶段 fd 净增 0。
- iDroid 初始化多 18 个 fd，256 个键全部成功，持有阶段当前进程另增 496 个 fd。测试在 256 处停下，不能据此声称生产环境一定可以用到 4096。
- 两边都通过原偏移 55、子进程按最后一个键取回并移到 83、父进程可见、释放后旧键失效、新键可用。没有验证全部 Mach/XPC 链路、生产并发或 Pro S 容量。为在 x86_64 上编译，上游临时副本适配了未用寄存器布局、时钟及让出指令，实际 fileport.cpp 与上游逐字节一致。

因此建议先统计活跃键峰值、失败原因、最后一份权利释放延迟、持有者离开后的残留。若实际峰值离 128 很远，先查其他路径。若确实耗尽，再比较少量预留加按需队列的实现，同时校验全组 fd 成本。**这次证实了容量差异，没有证实泄漏，也没有证实它导致 OOM。**

### 4.3 启动、退出重开与终端

R14 处理了普通来宾文件的 FD_CLOEXEC，保护宿主保留句柄，记录范围仍有限。[上游 #5351](https://github.com/tiann/iDroid/pull/5351)还覆盖更广的描述符类型和 fork 后协调。HSM 与上游的宿主资源边界不同，不能把“关闭所有看似应关闭的宿主 fd”直接搬过来。先补同时打开与 fork、dup2 覆盖、启动失败回滚、显式继承、重复 exec 的测试。

[HSM 子进程](../kernel/proc.cpp#L5855)在 SETSID 分支调用 setsid，未在该处回报结果。[上游父进程](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/proc.cpp#L3789)会等待[子进程报告会话建立结果](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/proc.cpp#L3978)。上游还有 guest waitid，HSM 里用于回收宿主子进程的 waitid 不能替代这个入口。26B131 Terminal 直接引用的是 wait3、wait4、kevent 和 ioctl，zsh 也引用 wait3。因此终端先测 PTY、会话建立、前台进程组与退出回收，再看有无缺失的 waitid 调用。能打开 Terminal 窗口只走完了前半段。

### 4.4 异步等待、文件和其他真实调用者

- libdispatch 引用 mach_eventlink_create、associate、signal、wait 和组合操作。上游的 [MIG 创建与配对](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/mig.cpp#L1225)和 [BSD 等待与唤醒](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/bsd.cpp#L5348)互相依赖。HSM 对应显式入口缺失。测试要有超时、取消、对端死亡和多次信号，不能用立即成功代替同步。
- AppKit 和 WebCore 引用 task_threads。[上游实现](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/mig.cpp#L1083)只给本任务枚举线程，其他任务仍报错。HSM 缺少这项 MIG 分发。先测当前任务、返回数组及每个发送权的释放，避免用空列表掩盖失败。
- libsystem_pthread 引用 __pthread_fchdir、__pthread_chdir 和 __pthread_canceled。11 个样本主程序直接引用 pthread_fchdir_np，包含 mds 等索引组件。[上游](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/bsd_fs.cpp#L3192)区分线程目录与进程目录，fd 为 -1 可撤销覆盖。若直接改整个进程的 cwd，会影响别的工作线程。
- diskimagesiod 引用 preadv、pwritev 和部分 AIO，slapd 引用 System V 共享内存。它们是具体功能的测试对象，排序应低于启动、网页和系统设置。调用清单见[机器可读数据](idroid-macos-26B131.json)。

## 5. Safari、系统设置和硬件分别怎么查

### Safari 的“未联网”和宿主退出要分开取证

[R11 记录](builtin-apps-26B131.zh-CN.md#L30)中，首轮 Safari 看到“未接入互联网”，约 124 秒后有内存终止。诊断轮看到接口、源地址、DNS 和联网标志。最终候选能看到前台菜单和 WebKit 进程，未证实正文，终止原因也未确认。这里有至少两种现象。鸿蒙可以解析域名，不能证明来宾 Network.framework 或 WebKit 已完成解析、连接和页面提交。

**第一处差异在 DNS 的入口。** [HSM 正常导入桌面](../harmony/entry/src/main/cpp/ohos_entry.cpp#L2411)会走 stream sockets，[bsd_net.cpp](../kernel/bsd_net.cpp#L323)在相应条件下接管到 mDNSResponder 的本地连接。[mac_dns.h](../kernel/mac_dns.h#L4)实现地址查询子集。[来宾网络助手](../guest/desktop_network.m#L80)向 SystemConfiguration 发布临时数据，由 configd 接管后撤下独立服务。原厂 `com.apple.dnssd.service` 仍由 mDNSResponder.reloaded 声明。树里通用 fwprep 也有 idroid-dns 条件逻辑，但没看到正常 Mac 导入安装它的同等链路。

iDroid 的 [Mac 安装路径](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/app/src/dev/idroid/panel/GuestFiles.java#L54)和[服务注册逻辑](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L1223)在安装辅助程序时将 `com.apple.dnssd.service` 从 mDNSResponder 移交给自带服务。[来宾 DNS 程序](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/guest/dns/idroid-dns.c#L87)显式提供 Network.framework 的 XPC 请求入口，也处理来自解析器的 DNS 查询并发布网络状态。这里上游做了更多替代工作。两条路径要分别检查。先用同一受控测试域名比较来宾 getaddrinfo、Network.framework 连接和 WebKit 请求，确认实际服务归属、回复、取消和换网刷新。只有其中一条稳定失效，才决定修原服务依赖还是补一个窄范围的兼容入口。不能同时让两个进程声称拥有同一服务。

**第二处差异在跨进程网络委托。** [HSM](../kernel/mac_link.h#L318)已经有路径跟踪和 DNSAgent 支持。原版 Network 引用 necp_open 和 necp_client_action。上游 [解析参数 210](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/bsd_net.cpp#L5164)，允许指定的接收者通过 [action 19](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/bsd_net.cpp#L5318)接管网络客户端。它要处理所有权、原端撤销、重复接管与创建方是否仍在，另有[跨进程用例](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tests/guest/necpclaim.c)。这个能力在 [#4136](https://github.com/tiann/iDroid/pull/4136) 相关改动中出现，不能由功能名推断 Safari 一定会用。

[HSM 既有集成测试](../tests/integration/mac_socket_handlers.cpp#L552)明确要求模拟接管失败且原客户端保留所有权。R13 主机记录是 Darwin 45。**目前没有 R13/R14 的设备证据说明 Safari 真发了 19。** 只有看到同一导航里的委托、注册成功、目标接管失败、后续无可用结果，再优先补这组行为。若没有这样的请求，暂不动它。另一个差异是[批量报文](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/bsd_net.cpp#L6354) recvmsg_x、sendmsg_x，原版 IDSFoundation 直接引用 recvmsg_x，尚不能认定它阻塞了登录或网页。

**建议的最小分解**如下，每步冷启动和重开都留同一组阶段标记。

1. 离线静态内容，先确认 WebContent 和 GPU 能启动、首次绘制、滚动和退出。
2. 受控局域网地址的普通网页，隔离公网解析和证书，单独记录本地网络权限或协议政策拒绝。
3. 受控域名请求和公开 HTTPS，分出 DNS、路径、TCP、TLS、首字节和正文。保留正常证书校验，失败要留错误类别。
4. 单页通过后再加到三标签，切换、关闭、退出并重开。每步核对宿主是否仍为同一会话。不把恢复的标签数量或同名 WebKit 辅助进程数当作浏览成功。

### Apple 账户的特殊性

[上游 macOS 禁用清单](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/tools/fwprep/macos.go#L846)和本次离线重放均显示 appleaccountd、identityservicesd、amsaccountsd 等被去掉。核对 GitHub 后，[恢复账户服务的 #1627](https://github.com/tiann/iDroid/pull/1627)已合并，面向 iOS 和 iPadOS。[Mac 对应的 #4490](https://github.com/tiann/iDroid/pull/4490)关闭且未合并。没有证据证明当前上游 Mac 能稳定登录。去掉依赖有可能令界面更快返回不可用，这与完成登录是两个验收目标。

[HSM 早期设备记录](apple-account-compatibility.zh-CN.md#L99)曾把 AppleIDSettings、appleaccountd 和 amsaccountsd 的同步请求定位到身份服务端口。[R11 记录](apple-account-compatibility.zh-CN.md#L5)显示，实际遇到的是注册前请求服务自己的缓存目录引用，旧实现不认识这类请求。[当前规则](../kernel/mac_cache_dir.h#L17)识别了 IDS 和 App Store 代理的目录及调用者，首份 R11 候选身份服务在 88 次样本中持续约 435 秒。这是有价值的本地进展，尚未证明每个请求有回复，更未完成 Apple 账户验收。

更通用的方向是把[目录引用的创建与消费](../kernel/proc.cpp#L6446)拆成调用者身份、允许的资源类别、规范路径、所有者与文件对象、目标、有效期、撤销。上游的[扩展签发](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/sandbox.cpp#L264)展示了按类型和规范路径处理的方法，与 HSM 的目录租约并非完全同一协议。保留 HSM 对不同服务的授权边界，先让旧规则、新规则对合法与非法样本给出同样结果，再逐个撤掉硬编码的程序与路径组合。不要将“路径存在”当作授权。

下一步先验不输入账户时的面板切换。按请求关联查询、取得端口、入队、服务领取、发送回复、客户端收到和服务退出。若请求已回复而 UI 卡住，转查主线程等待。若等待端已死亡，先验证 send-once 通知、取消与重连。身份服务、Apple 推送、授权页面、两步验证、登录后持久化分别验收。保持推送默认关闭，实际账户阶段由用户在设备端操作，不记录账户、密钥、验证码或画面。

### Wi‑Fi 与电池

[上游 Device.wifiBridge](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/app/src/dev/idroid/panel/Device.java#L169)明确包含 Mac，[启动参数](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/app/src/dev/idroid/panel/Kernel.java#L213)会传入无线通道。[IOKit](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/iokit.cpp#L1027)描述 en0，[Apple80211 请求 103](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/wifi.cpp#L940)在已关联时返回当前网络记录，[记录生成](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/wifi.cpp#L658)可结合接入点、频率、安全类型和扫描表。上游同样要自己提供设备数据，最后由原生组件解释。

HSM 有[真实状态与事件分发](host-hardware-compatibility.zh-CN.md#L65)，但 [mac_wifi.h](../kernel/mac_wifi.h#L133)只允许把有限详情交给 airportd，明确说明 103 需要信标间隔、能力位、BSSID 等具有实际含义的字段。接口有地址、Wi-Fi 开关打开、网络可达和无线已关联是四个不同状态。当前证据能定位一个关联记录缺口，不能保证补 103 就会修复菜单。

保持“仅当前连接、可关闭”的范围。先验证已获准字段与接口索引、变化通知和清空顺序，用离线构造的测试记录验证结构。缺少的真实字段继续报告不可用，不伪造 BSSID、不新增扫描或已保存网络访问。即使上游有邻近网络列表，HSM 也不需要为本次目标引入它。

[电池 R10](host-hardware-compatibility.zh-CN.md#L79)已经在外接电源下验证原生菜单显示电量与充电且未再提示维修。这是“提供正确的 IOKit 设备和单位，让 powerd 计算”值得保留的例子。未知健康按正常回退、模拟容量及零循环不代表宿主真实寿命。仍需同一会话插拔、过期、断连和异常回退验证。

## 6. 经常被忽略的文件系统、图形与回收

**Finder 刷新。** [HSM 的 /dev/fsevents](../kernel/fsevents_device.cpp#L105)后端接收宿主文件事件。遇到未配对的移动时报告丢失，要求重新扫描，事件中也不能恢复原来宾 PID。[上游 #4640](https://github.com/tiann/iDroid/pull/4640)主要从[来宾文件操作](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/bsd_fs.cpp#L2922)生成有语义的事件，通过[共享队列](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/fsevents.h#L4)交给原生 fseventsd。两种来源各有价值。先测文本编辑原子保存、Finder 同目录和跨目录改名、宿主共享目录外部改动。若内部改名触发大量重扫，优先让来宾操作提供成对事件，外部变化仍需宿主补充。处理重复事件、队列溢出和顺序，不能直接删除宿主监听。

**GPU 与窗口。** 两边都是来宾 Metal 驱动、IOKit、reims-vgpu、metal2vulkan 到 Vulkan 的路径。[本地构建](../gpu/build-ohos.sh#L92)固定 `abc5591f` 与 `ea3ae5c0`，[上游锁文件](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/gpu/sources.lock#L5)固定 `3b899cbd` 与 `2d78d33a`，另有各自补丁。仅据版本差异不能归因黑屏或卡顿。优先确认页面是否提交了可绘制的帧、GPU 完成、窗口呈现和最后引用释放，再评估版本组合，继续使用鸿蒙 Vulkan 硬件路径。

两边 IOSurface 表都是 4096 项，Mach 端口表都采用 65536 项范围。HSM [按任务代次转交待回收引用](../kernel/iosurface.cpp#L606)，上游[单独跟踪 fork 后遗留映射](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/iosurface.cpp#L1362)。两者针对的时机不同。重开过程中要看仍被窗口、端口、在途消息或 GPU 引用的数量，等绘制结束后是否回落。IOSurface 表满也能返回内存类错误，只有核对宿主终止事件才知道是否为系统杀进程。

**内存暂列后续。** [上游](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/proc.cpp#L2292)对 Mac 关闭按长时间空闲清理的分支，并将[设置面板等交互扩展](https://github.com/tiann/iDroid/blob/e3aeb396eed1347de1facd94cec3c09043c2ce0e/kernel/proc.cpp#L2672)的回收推迟到严重压力阶段，仍保留分级压力策略。[HSM 内存分档](../kernel/mac_pressure.h#L19)里 20 至不足 28 GiB 档的 5120 MiB 是本地启动估算值，不能当作鸿蒙的终止线。[早期 NCP 对照](ohos-ncp-memory.zh-CN.md#L3)中两轮各 9 进程、3 个 UID 仍在同一内存组，无法读出硬上限。没有证据支持先将所有来宾改为 NCP。先区分拒绝创建、资源表耗尽、进程退出、系统 OOM，再分别处理。

## 7. 建议的实施次序和停手条件

以下为建议的验证门槛，尚未在 Pro S 执行。每一组都从同一份 R14 对照开始，保留用户卷、桌面配置、分辨率、Apple 推送关闭和当前授权。每次只切一类行为，先做离线回归，再单独上机。

1. **先证明失败位置。** 沿用 [R13 隔离探针](app-service-compatibility.zh-CN.md#L31)记录 13 个固定接口和 NECP 操作。现有探针只覆盖部分短查询，收到发送权也不代表应答。补上上文的创建原因、服务首答、最后一份权利、子进程退出原因和首帧。使用会话代次、任务代次、请求序号和耗时分桶。普通包关闭诊断。不记录个人信息、网络名称、URL 或消息正文。
2. **先把原生基础路径测完整。** 计算器确认运算与复制，文本编辑用一次性文稿验证保存和 Finder 刷新，活动监视器确认列表刷新，终端执行一条无副作用的子进程命令并正常退出。四个应用同时切换，各自退出重开五轮。系统设置在不输入账户时连续切换五轮，Safari 按第 5 节分段测。记录每轮首个可交互时刻、最大等待、失败阶段和退出后残留，不能只数进程或截图。
3. **先处理已经命中的通用缺口。** 服务查不到时，先核对实际读取的清单、域和缓存，按 R12 的方式恢复最小依赖。查得到却未获准时，收缩产生误拒的策略。已启动无回复时，查服务读取、Mach 权利和取消。若本地页可用但域名失败，先分 DNS 路径。反复重开后失败，优先查 fd、PTY、清理中的任务以及 IOSurface 引用。相应路径没有命中就停止沿该假说改代码。
4. **再降低自动唤醒。** 在 198 项中筛选实际开机反复被唤醒、无当前必需职责且验证过按需首答的候选。先做单项开关和回退，观察桌面就绪、首次使用、第二次使用与退出。优先排除电源、输入、身份、安全、通知和更新等敏感服务。82 项同样按缺失请求逐个处理。任何首答或授权回退都撤回该项。
5. **独立做长期资源回归。** 确认基础功能通过后，再对比相同页面、相同应用数和相同时长下的去重 PSS、RssAnon、VmSwap、页表、在途 IPC、fd 和图形引用。确认宿主杀进程要匹配会话、宿主 PID、启动时间和系统终止原因。没有这些证据就保留“未明退出”。

后续同步按行为成组评审。比如 voucher 需要消息、MIG、线程复用与回收一起评估，fileport 需要 fd 生命周期和跨进程运输一起评估，launchd 需要缓存、目录、迁移及服务域一起评估。每一组记录上游提交、本地差异、测试和撤回办法。平台独有部分保持独立。**应当删除的是已经由通用实现覆盖、实测不再需要的特殊判断。** 这样既能逐步减少本地维护负担，也能保留已经跑通的鸿蒙路径。

## 复核材料

- [源码入口差集、服务分组、应用交集、框架引用和旧样本统计](idroid-macos-26B131.json)。`B` 为 BSD，`M` 为 Mach trap，`MIG` 为内核对象消息分发。字段 `trigger` 只表示本报告定义的五种条件之一，`passive` 不保证服务只会由 Mach 唤醒。HSM 的 `pruned` 还包含未找到程序的项。
- 随本次离线交付提供 `HSM-iDroid-26B131-20261228.zip`，包含 911 项逐条结果、复现脚本、精简符号证据、fileport 测试和校验清单。完整流程已在新的临时目录复跑并逐项核对汇总。旧 R11 样本只保留汇总，不在复跑断言中。包中没有系统镜像、应用二进制、用户卷、设备日志或签名材料。
- 原始启动缓存 SHA-256 为 `4b1277b303b8dcdc47980a8071f244e1b2d67fbca672ca8cb7fa834167de52ef`，原版 dyld 主缓存 SHA-256 为 `15e90b22e9d43a8dfaab3aeb52f66cf5a4fff4772c18ea998ea73ae346dfa7d8`。固件重放使用相同的 26B131 输入，不能推断其他固件表现。
