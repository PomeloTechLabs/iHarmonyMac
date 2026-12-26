# Pro S 上的 NCP 内存分组和主动换页

2026-12-26，HUAWEI MateBook Pro S，HarmonyOS API 26，HSM 1.0.6，基础提交 `894d6f1`。本次仅在隔离源码归档中加入诊断，未修改交付包的内存保护或进程模型。[两轮脱敏数据](ohos-ncp-memory-20261226.json)

## 结论

两轮各观察 9 个进程和 3 个不同的 UID。启动后与约 25 秒后，各轮均只有一个 memory cgroup，所有参与进程的 `oom_score_adj` 都是 0。申请独立 UID 确实生效，但没有观察到新的内存组、独立的 RSS 上限或不同的回收优先级。没有证据支持把每个 macOS 应用改为单独的 NCP 来提高额度。

这是对分组、公开限额和换页行为的对比。设备拒绝读取 memcg 的限制和失败计数，本次未制造内存耗尽，也没有测到鸿蒙的终止阈值。同组不能排除其他系统策略在高压下有差别。

## 进程和测试条件

HSM 的[宿主入口](../harmony/entry/src/main/cpp/ohos_entry.cpp)以普通 NCP 拉起运行时。iKernel 在 [posix_spawn 和 fork](../kernel/proc.cpp) 中调用[宿主 fork](../kernel/mac_reclaim.h)。各子进程已有独立地址空间，fork 可以继承文件描述符和写时复制映射。NCP 从指定动态库入口开始执行。替换整个进程树还需要重新建立共享内存、Mach 端口、进程生命周期和图形连接。

测试使用同一 HSM 应用身份、签名和权限，不加载 macOS 桌面。主进程依次创建六个 NCP，其中两个各自再执行一次宿主 fork。两条 fork 路径均由子进程执行测量，父进程一直存活。主进程、六个 NCP 及两个 fork 后代共 9 个进程，合计六个内存工作负载。首轮小规模预试另计，未纳入下表。

| 工作负载 | UID 关系 | 应用 files 目录 | 每轮主动换出 | 换回后首次全量读取和校验，两轮 |
| --- | --- | --- | ---: | ---: |
| 普通 NCP 内 fork，再分配 | 与主进程相同 | 同一目录 | 64 MiB | 142 / 132 ms |
| 普通 NCP 直接分配 | 与主进程相同 | 同一目录 | 64 MiB | 142 / 147 ms |
| 隔离沙箱，保留 UID | 与主进程相同 | 未确认可见 | 64 MiB | 141 / 151 ms |
| 隔离沙箱，独立 UID A | 独立 | 未确认可见 | 64 MiB | 137 / 125 ms |
| 隔离沙箱，独立 UID B | 与 A 及主进程均不同 | 未确认可见 | 64 MiB | 142 / 131 ms |
| 父进程预写 64 MiB，fork 后只改写前 16 MiB | 与主进程相同 | 同一目录 | 16 MiB | 79 / 75 ms |

目录检查只比较 `stat` 得到的设备和 inode，未打开用户文件。隔离进程未取得可比较的目录信息，不能假定能按原路径打开用户卷。SDK 26 的 `AbilityKit/native_child_process.h` 和 `ChildProcessOptions` 要求独立 UID 配合隔离模式，隔离模式还限制网络访问。进程自身的 `RLIMIT_RSS` 和 `RLIMIT_AS` 均为无限，HiDebug 两项返回值对应无限值转 KiB。它们不能用来推算内存组额度。

## 换页观察

每个工作进程写满确定性数据，先校验，再空闲约 12 秒。发出 `MADV_COLD` 后等待约 6 秒，六组 `VmSwap` 仍为 0。再发出 `MADV_PAGEOUT`，约 12 秒后五组的 `RssAnon` 各减少 65536 KiB，`VmSwap` 各增加同样多。写时复制对照中仅变化 16384 KiB。两轮换回后，所有工作进程逐字校验成功，`VmSwap` 回到 0。最后只对测试缓冲区执行丢弃。各组并发，计时包含数据校验及调度，不能直接当作单个缺页的延迟。

两轮完全私有的 64 MiB 映射发起换出本身花了 248 至 323 ms。直接在前台线程换页很容易卡顿。在第一轮 fork 样本中，`hidumper --mem` 的 Total Pss 在换出前后都是 71865 KiB，其中 SwapPss 从 0 增至 65536 KiB。不能再把 SwapPss 加到该总数上。[HSM 的启动估算](../kernel/mac_task_memory.h)也计入匿名驻留、换出和页表。换出能减少驻留，但不能按换出量等额放宽启动保护。

## 真实桌面小范围复测

另一份诊断包只在指定后台服务中测量。排除 GUI、网页、终端和挂起的任务，在自报持续至少 60 秒、最近至少 20 秒 CPU 增量不超过 100 ms 后，尝试一次换页。每次仅处理指针堆中已跟踪的私有可写匿名映射，分段 64 KiB，每进程最多 2 MiB，超过 12 ms 后不再发起下一段。没有对真实应用数据执行丢弃。

第一次登录等待约 205 秒后正常取消。第二次已启动 Finder、Dock 和 WindowServer，来宾随后锁屏。未取得逐段的进程内日志。以下采用鸿蒙侧两次均存活、PID 与名称一致的 17 个目标进程的 `/proc` 样本，包含 9 个 distnoted 和 3 个 SetStoreUpdateService。没有逐个确认是否均执行了换出。

| 采样器运行时间 | 匿名驻留合计 | 换出量合计 |
| --- | ---: | ---: |
| 54.2 秒 | 239108 KiB | 8 KiB |
| 107.7 秒 | 237680 KiB | 3032 KiB |

换出量增加 3024 KiB，匿名驻留下降 1428 KiB。窗口状态和服务活动也会影响这两个数字，无法把变化全部归因于探针。没有证据表明这种小范围换页足以多开一个应用。测试结束后正常停止诊断会话，保留用户卷并恢复既有 1.0.6 内测包，核对签名、哈希和五项权限。

## HSL 和 VPP 的差异

以下是本地源码和既有测试记录的对照，没有在本轮用同机同负载比较三者的 OOM 概率。

| 项目 | 进程与内存做法 | 证据位置（各自仓库内） |
| --- | --- | --- |
| HSL | 渲染器与 GNU 会话各用 NCP，内部仍用 fork。桌面只编排核心组件，一些应用通过 D-Bus 激活已运行实例。非执行段尽量使用私有文件映射。 | `entry/src/main/cpp/runtime/process_supervisor.cpp`、`graphics/gpu_receiver.cpp`（位于同一 cpp 目录）、`native/gnu/desktop_host.c`、`native/gnu/application_dispatch.c`、`docs/architecture.md` |
| VintagePomelo 普通版 Wine | 在页面加载前启动 fork 服务，游戏和 wineserver 由它派生，限制同时运行的 Wine 会话，结束后集中清理。 | `app/wine/src/main/cpp/probe.cpp`、`wine_session.cpp`、`vpp/phone_adapter/phone_process.cpp`（均位于同一 cpp 目录） |
| VintagePomelo Pro | 非手机路径使用系统 NCP，手机路径使用 fork 服务。Steam、CEF 重负载也有系统回收记录。软件渲染曾通过按需触页减少缓存常驻。 | `entry/src/main/cpp/proc/broker.cpp`、`ncp_dispatch.cpp`、`docs/linux-steam/STEAMWORKS_COMPATIBILITY.zh-CN.md`、`docs/linux-steam/NATIVE_VULKAN_MEMORY.zh-CN.md` |

[HSM 先前的桌面样本](ohos-desktop-memory.zh-CN.md)中，160 个进程合计 6444.7 MiB，148 个各低于 50 MiB 的进程合计 4944.4 MiB。这个分组描述开销分布，其中包括共享页分摊，不能当成可直接释放的容量。更有价值的下一步是核对每类后台服务的启动依赖和私有脏页，按需拉起非必需服务，复测登录、访达、设置与多应用切换。对已经运行的应用，优先释放能重建的缓存。

## 复查方法

1. 在单独的 `build/<run>/src` 源码归档中准备 SDK 26 构建，保留对应 `build/<run>/source.tar`。从项目根目录调用 `python tools/macos/ncp_probe/prepare.py build/<run>/src`。脚本拒绝直接改工作树。诊断包只用于同签名内测，不分发。
2. 在没有活动会话的设备启动探针版 HSM 后立即运行 `python tools/macos/ncp_probe/collect.py --target <hdc目标> --output <新文件.json>`。采集器只读，结果不包含 PID、UID 数值和设备标识。日志轮转或权限不足导致样本不完整时，应重新采样。本轮通过持续读取同一标签采集，再用该脚本的 `report` 校验。
3. 真实桌面探针使用另一份干净归档和 `prepare_guest.py`，不能与上一步叠加。用 HDC 读取本应用进程的 `RssAnon` 和 `VmSwap`，按进程身份对齐，观察换出后的回升情况。完成后恢复原包。
