# iHarmonyMac 鸿蒙端性能优化与内存瘦身评审/交接文档

> 后续开发与验收请查阅[性能与内存优化指导方针](ohos-perf-memory-guidelines.md)。本文保留历史采样和当时的判断。有关清零、模板渲染、帧率口径和回退开关的修正见[代码评审](ohos-perf-memory-review.md)。

> **创建日期**：2026-12-25\
> **适用基线**：HSM 1.0.4（基于 `ffa5bd0` + 本轮已完成并验证的 Vulkan 1.2 / X90 优化补丁）\
> **目标平台**：HarmonyOS NEXT ARM64（重点覆盖 24 GB MateBook Pro S / Maleoon 935 Vulkan 1.3，以及 16 GB / 32 GB Kirin X90 Vulkan 1.2）\
> **文档用途**：供后续 AI 或工程师评审、接力开发、复现验证与回滚参考。

---

## 1. 已完成基线：Vulkan 1.2 / X90 性能专项优化（已验证）

在开展全系统流畅度与内存优化前，已完成并验证了针对 Vulkan 1.2 / X90 路径的 6 项核心改造（均通过 `gpu/build-ohos.sh --prepare-only` 双轮幂等校验、Lavapipe + Khronos Validation Layers 全量回归、`spirv-val` 校验与 Pro S 真机 A/B/C 实测）：

| 文件 | 改动摘要 |
| --- | --- |
| `gpu/patches/metal2vulkan-ohos-legacy-fastpath.patch` | `TextureInner::legacy_caps` 无锁快路径消除每 draw 查表锁；`Core::format_features` 加 `RwLock<HashMap>` 缓存；为 `!maintenance4` 接入有界 `ImageReqCache`（256）/ `BufferReqCache`（64）。 |
| `gpu/patches/metal2vulkan-ohos-vulkan12.rs` | 新增 `ImageReqCache` / `BufferReqCache` 及单元测试。 |
| `gpu/patches/metal2vulkan-ohos-static-opt.patch` | 修复 `BakedState::default()` 初始正面朝向与 stencil mask 导致 `Cells::primary` 100% miss；引入 `BakedState::normalized(reads_front_facing)` 与 SPIR-V `BuiltIn::FrontFacing` 扫描；恢复无锁 `Cells::primary` 并新增 `Cells::strip`；启用 `ALLOW_DERIVATIVES` / `DERIVATIVE` + `basePipelineHandle`；`Cells::later` 上限 64→128；新增 `RenderCommandEncoder::deferred_static` 省略 `!dynamic_state` 下的无效 `vkCmdSetStencil*` / `vkCmdSetDepthBias`。 |
| `gpu/patches/metal2vulkan-ohos-static-cache-opt.patch` | `static-large-v1` 上限 4 MiB→16 MiB，`large_static` 阈值 192k→64k fragment words，快照重试上限 2→6。 |
| `gpu/patches/metal2vulkan-ohos-int64-carry.patch` | 64 位 `OpIAdd` 改用 SPIR-V 1.0 原生 `OpIAddCarry`（替代 6 条 `ULessThan`+`Select` 指令）；`ohos_int64::lower` 的 capability 扫描在首个非 `OpCapability` 指令提前终止。 |
| `gpu/patches/metal2vulkan-ohos-vertex-half.rs` | `rspirv::dr::load_words` 前增加 O(1) `OpCapability Float16` 头部预扫描，非 Float16 着色器直接跳过反序列化。 |

### Pro S（Maleoon 935, `192.168.180.80:41769`）A/B/C 基线实测结果

| 场景 | 到桌面耗时 | 管线创建次数/总耗时 | 启动后均值 `srv` | 稳态 `srv` | 超帧率（>16.67 ms） |
| --- | ---: | ---: | ---: | ---: | ---: |
| `baseline-vk12` 冷启动 | 105.88 s | 16 次 / 37.27 s | 9.89 ms | 10.27 ms | 8.4% |
| `baseline-vk12` 热启动 | 39.34 s | 6 次 / 377.2 ms | 10.08 ms | 10.77 ms | 10.1% |
| `opt-vk12` 冷启动 | 69.28 s (-34.6%) | 13 次 / 36.53 s | — | — | — |
| `opt-vk12` 热启动 | 36.64 s (-6.9%) | 3 次 / 77.5 ms (-79.5%) | 8.99 ms (-10.8%) | 8.56 ms (-20.5%) | 2.4% |
| `opt-vk13` 冷启动 | 54.70 s | 22 次 / 70.10 s | 9.22 ms | 9.10 ms | 4.9% |
| `opt-vk13` 热启动 | —（遇 66 s launchd Dock 等待） | 0 次慢编译 | 8.76 ms | 8.46 ms (`wait=8.93ms`) | 6.6% |

> **关键发现**：完成 Vulkan 1.2 优化后，1.2 与 1.3 性能差距已基本抹平（稳态 `srv` 均为 ~8.5 ms），但**即便在 Pro S Vulkan 1.3 下，繁忙交互帧率也仅 48–51 presents/s，单帧 `present()` 平均耗时仍高达 9.3–11.3 ms，`over_frame` 达 5.4%–10.4%，动画仍有微卡顿**。这说明剩余瓶颈主要位于 **全系统通用呈现/提交/调度链路** 以及 **内存管理链路**。

---

## 2. 全链路瓶颈深度排查与优化路线图

> **重要背景**：`tools/build-release.ps1` 使用 `-p buildMode=release`，会定义 `NDEBUG`。源码中大量已有优化代码被包裹在 `#ifndef NDEBUG` + 临时文件开关后，导致正式版全部被编译剔除；相反，高开销的 `gpu-host -v` 调试统计却没有宏保护，在正式版一直运行。

### A. 流畅度、帧率上限与动画卡顿优化

| 编号 | 优化项 | 根因与代码位置 | 预期收益 | 风险 / 范围 | 状态 |
| :---: | --- | --- | --- | --- | :---: |
| **P0-1** | **移除 `gpu-host` 正式启动时的默认 `-v`** | `harmony/entry/src/main/cpp/ohos_entry.cpp` 硬编码传 `"-v"`；`gpu/host/gpu-host.cpp` 在唯一中断服务线程 `service_loop()` **持有全局 `Host::lock_`** 时调用 `note_posted()`，每次中断都 `malloc+memcpy` 整个命令缓冲区并线性扫描所有 op，且每次 `call()`/`Submit` 写入 `std::map` 并打 `OH_LOG_Print`。 | 消除全局锁争用与每帧全量命令流 CPU 拷贝/解析，降低 `present` 唤醒抖动与 CPU 占用。 | **极低**（保留 `macos-gpu-verbose` 文件开关与 `--trace-draws` 路径供调试） | **已完成并实测验证** |
| **P0-2** | **启用基于相对 GPU 时间戳的队列时长反馈（`MINE_PANEL_DURATION=queue`）** | Maleoon 无 `VK_EXT_calibrated_timestamps`（日志实测 GPU 耗时恒为 `0.0 ms`），导致 `metal2vulkan-runtime/src/complete.rs` 从不调用 `queue.ran()`，`queue.expected_run()` 恒为 `None`（`u64::MAX`）。`submit.rs` 中 `joins()` 恒为 `false`（完全禁用多 CB 合并提交），且 `room()` 将队列并发深度从 `IN_FLIGHT=3` 压降到 `2`。 | 恢复多 CB 合并提交与 `IN_FLIGHT=3` 管线深度，减少 `vkQueueSubmit2` 次数和帧间 GPU 空等（1.2 / 1.3 双端受益）。 | **低**（通过 `gpu/patches/metal2vulkan-ohos-perf-defaults.patch` 在 OHOS 默认开启，设 `MINE_PANEL_DURATION=0|off|observe` 可回退） | **已完成并实测验证** |
| **P0-3** | **提升 GPU 队列/渲染/中断服务线程 QoS + 短命令流免切分** | `reims-vgpu-graphics/src/device.rs`（`MINE_PANEL_QUEUE_QOS`）、`reims-vgpu-window/src/native/android.rs` 与 `gpu-host::service_loop`（`dlopen("libqos.so")`）设置 `QOS_USER_INTERACTIVE=5`；`reims-vgpu/src/graphics/decode/cmdbuf.rs` 默认开启短命令流免切分（`MINE_PANEL_SHORT_WHOLE`，设 `0` 可回退）。 | 显著降低动画期间的尾延迟（P95/P99 帧时）与偶发掉帧，着色器编译线程保持默认低优先级。 | **低**（设 `MINE_PANEL_QUEUE_QOS=0` / `MINE_PANEL_SHORT_WHOLE=0` 可回退） | **已完成并实测验证** |
| **P0-4** | **解除 60 Hz 锁帧（动态 `--refresh`）+ 拖动节流适配 + LTPO 120 Hz `displaySync` 帧率声明** | `ohos_entry.cpp` 通过 `dlopen("libnative_display_manager.so")` 检测屏幕刷新率（Pro S 为 120 Hz，非兼容/非 legacy GPU 时传 `--refresh 120`，可用 `macos-panel-beat60` 强制回退）；`PanelConnection.ets`/`MacSessionView.ets` 按 `panelRefreshHz` 动态缩短拖动合并周期（120 Hz 为 8 ms）；`MacSessionView.ets` 通过 `@kit.ArkGraphics2D` `displaySync` 声明 `{ min: 60, max: hz, expected: hz }` 并在退后台/熄屏/隐藏时立即停止。 | **关键实测发现**：仅开 `--refresh 120` 不声明 `displaySync` 时，Pro S LTPO RenderService 回落 60 Hz 导致 `swap` 被阻 `2.99 ms`（尖峰 `16.44 ms`）；补上 `displaySync` 后桌面交互 `swap` 直降至 **`0.38 ms`（-87.3%）**，交互超帧率由 `13.04%`（v2 `22.78%`）暴降至 **`2.09%`**，峰值达 `63–65 fps`！ | **低-中**（X90/legacy GPU 自动维持 60 Hz 避免弱端反向掉帧；退后台自动 `stop()` 省电） | **已完成并实测验证** |
| **P1-1** | **非均匀页 `page_matches` 补齐 ARM64 NEON 向量化** | `gpu/patches/reims-ohos-perf-memory.patch` 在 `copied.rs` 的 `page_matches` 中加入 4-lane ARM64 NEON (`vld1q_u64` + `veorq_u64` + `vorrq_u64`) 比较快路径，覆盖所有非均匀脏页扫描。 | 提升 `rt-imports-copied` 非均匀页 diff 吞吐，降低复杂绘制帧提交 CPU 开销。 | **极低**（纯读比较，15/15 `copied::tests` 通过） | **已完成并实测验证** |
| **P1-2** | **拆解 `present()` 耗时 & 评估 `MAILBOX` / `BGRA8`** | v3 实测已将桌面交互 `service` 从 `9.89–11.12 ms` 压至 **`6.92 ms`**、`swap` 压至 **`0.38 ms`**。当前 Swapchain 仍为 4 缓冲 `FIFO` + `R8G8B8A8_UNORM`（每帧全屏 `BGRA→RGBA` 转换）。 | 若后续实测 Maleoon `GetPhysicalDeviceSurfacePresentModesKHR` 支持 `MAILBOX` 或 `B8G8R8A8_UNORM`，可进一步减少合成带宽。 | **中**（依赖 Maleoon WSI 驱动支持） | 后续调研项 |
| **P2-1** | **着色器编译线程降优先级与缓存预热** | Pro S 1.3 上普通新管线首次编译需 57–301 ms（2k–24k 词），WindowServer 主着色器冷编译 22 s，同步触发时造成明显动画停顿。 | 降低编译线程抢占前台渲染核心，减少冷/温态首次交互卡顿。 | **低-中** | 中期项 |
| **P2-2** | **架构级零拷贝（Shared Pool / `VK_OHOS_external_memory`）** | 当前 `gpu-host` 未向 `reims-vgpu` 提供 `PoolConfig`（日志：`the guest has no Shared pool`），且 Maleoon 未启用 `VK_EXT_external_memory_host` / `dma-buf`，导致 `rt-shape-in-place-refused-no-import`（100% IOSurface 双份拷贝）和 `rt-imports-copied`（三份拷贝+每帧 CPU diff）。 | 彻底消除每帧 CPU diff 同步与多份内存副本。 | **高**（需确认 Maleoon 对 `VK_OHOS_external_memory` / `OH_NativeBuffer` 或跨进程映射支持） | 长期调研项 |

---

### B. 降低内存占用方案

| 编号 | 优化项 | 根因与代码位置 | 预期节省 | 风险 / 范围 | 状态 |
| :---: | --- | --- | --- | --- | :---: |
| **M0-1** | **全链路修复鸿蒙下 guest 内存释放回收（防止长时间运行 OOM）** | 1) `kernel/vm.cpp` 在 `#ifdef __OHOS__` 下默认开启 `reuse::enabled`（`MINE_TEST_TRACKED_REUSE=0` 可关闭），并新增 `vm::discard_reusable` / `vm::zero_range` / `vm::purge_volatile()`；<br>2) `kernel/mac_reuse.h` 将 `Ranges::capacity` 从 `512` 扩至 **`4096`**（按需缺页 BSS），满槽时淘汰最小区间保住大块堆区；<br>3) `kernel/bsd.cpp` 对 `MADV_FREE(5)`/`MADV_FREE_REUSABLE(7)` 在 OHOS 优先直接走 `reuse::discard(..., MADV_DONTNEED)` 立即归还物理页；<br>4) `kernel/mig.cpp` 补全原本为空操作的 `MIG_mach_vm_behavior_set(4810)` / `MIG_vm_behavior_set(3811)` 对 `VM_BEHAVIOR_FREE(6)` / `REUSABLE(8)` / `ZERO(12)` 的真实回收；<br>5) `kernel/vm.cpp` `purgable_control` 立即回收阈值由 `256 KiB` 降至 `64 KiB`，且 `kernel/ipc.cpp` 在收到 warning/critical 内存压力时立即 `vm::purge_volatile()` 并周期执行 `shm::trim_idle()`。 | **实测验证**：仅前 77 个子进程 PSS 即下降 **`-124.3 MiB`**（WindowServer `169.2→152.4 MiB`），整机在 26s 交互及多窗口开关后 `MemAvailable` 不降反升（`+62～+65 MiB`），彻底堵住运行中堆内存只涨不跌导致 OOM 的路径。 | **低-中**（严格限定仅对已追踪私有可写匿名非执行页执行 `MADV_DONTNEED`，含新增 `tests/test_mac_reuse.cpp` 与全量 C++/真机实测零崩溃） | **已完成并实测验证** |
| **M0-2** | **正式启用 GPU 内存池紧凑分配（`MINE_PANEL_POOL=compact`）** | `gpu/patches/metal2vulkan-ohos-perf-defaults.patch` 在 OHOS 默认启用 `compact_pool()`（设 `MINE_PANEL_POOL=default|observe|0` 可回退）。 | 实测主进程交互后 `GL` 从 `234.0 MiB` 降至 **`206.0 MiB`（-28.0 MiB / -12.0%）**，交互期间不增反降。 | **极低**（无帧时回归） | **已完成并实测验证** |
| **M1-1** | **收紧 IOSurface GPU 设备缓存上限** | `gpu/patches/reims-ohos-perf-memory.patch` 将 `reims-vgpu/src/graphics.rs` 统一内存 `cache_budget` 从 `own_memory / 2`（Pro S 为 12,153 MiB）收紧至 `(own_memory / 16).clamp(512 MiB, 1536 MiB)`（Pro S 实测日志确认：`1519 MiB at most`）。 | 防止长时间使用/多窗口切换后 GPU 侧 IOSurface 缓存无限膨胀。 | **低**（热态零额外重填） | **已完成并实测验证** |
| **M1-2** | **`Copied::Baseline` 均匀/纯零页稀疏化（避免第 3 份完整副本）** | `gpu/patches/reims-ohos-perf-memory.patch` 将 `copied.rs` 的 `Baseline::words: Box<[u64]>` 替换为按 4 KiB 块稀疏存储的 `Vec<BasePage>`（`Uniform(u64)` 仅 16 B vs `Full(Box<[u64; 512]>)` 4 KiB），且页恢复全零/均匀时自动降级释放 4 KiB 块。 | 实测主进程 `native_heap` 空闲 `132.7→108.6 MiB`（**-24.1 MiB / -18.2%**）、交互后 `166.6→140.9 MiB`（**-25.7 MiB / -15.4%**）。 | **低**（15/15 `copied::tests` 含新增稀疏降级单测通过） | **已完成并实测验证** |
| **M1-3** | **低内存设备提前触发温和后台服务缓存修剪（`MINE_TEST_CACHE_PRETRIM`）** | `kernel/mac_pressure.h:315-320` 已实现长驻服务首次修剪阈值 256 MiB→48 MiB（仅温和通知一次），但目前限 `#ifndef NDEBUG`。 | 降低 16 GB 设备上常驻后台服务内存水位，延缓触发 spawn 限流。 | **低** | 待评估 |
| **M2-1** | **评估全局 Descriptor Pool 裁剪与 `shadow` 纹理空闲回收** | `metal2vulkan-runtime/src/floor.rs:305-328` 固定创建 417,216 个常驻描述符；Pro S/X90 均 `feedback_loop = false`，自读附件会常驻同尺寸 `shadow` 纹理。 | 约 15–50 MiB 驱动/GPU 常驻内存。 | **中-高**（需确认 resource ID 映射与 `shadowKiB` 实际占比） | 待 Phase 0 采样评估 |

---

## 3. 工程约束与交接规范（必读）

1. **只读参考目录**：`F:\VintagePomelo-Workspace` 仅可作为参考阅读，**严禁任何写入或修改**。
2. **禁止篡改既有脏文件**：`README.md`、`harmony/entry/src/main/module.json5`、`tools/macos/verify_preview.py`、`tools/macos/test_release_permissions.py`、`tools/macos/verify_release_pair.py` 等既有未提交修改不得回退或误改。
3. **补丁卫生**：绝不直接修改受 SHA-256 校验的基础补丁（`metal2vulkan.patch`、`reims-vgpu.patch`）；所有 GPU 侧改动通过新的 overlay patch 注册到 `gpu/build-ohos.sh` 并验证 `--prepare-only` 双轮幂等。
4. **WSL Rust / OHOS 构建环境（`archlinux`）**：
   - 始终导出 `RUSTUP_TOOLCHAIN=stable`，并在 crate 目录之外执行 `cargo --manifest-path ...`（避免命中 `metal2vulkan/rust-toolchain.toml` 拉取 nightly）。
   - PowerShell 管道向 WSL 传脚本时务必剥离 UTF-8 BOM 和 CRLF：`sed '1s/^\xef\xbb\xbf//; s/\r$//' | bash -s`。
   - Lavapipe + Khronos Validation Layers 单测必须加 `--test-threads=1` 和 `RUSTFLAGS="--cfg m2v_cpu_icd"`，分别回归 `minimal12`（88 tests）与 `core13`（95 tests）。
5. **真机安全规范**：
   - 连接的 Pro S 设备为 `192.168.180.80:41769`（`MOR-M1`）；**严禁操作 `5KPBB25818203996`（MatePad Mini）**。
   - **严禁卸载 `com.pomelotech.hsm`**，仅允许在 cleanly 停止 macOS 会话后执行 `hdc install -r` 覆盖安装，确保用户 macOS 镜像卷完好保留；最终必须恢复为正式（非 `--test-vulkan12`）的 `internaltesting` 签名包。
   - 测试与验收套件：`python3 -m unittest`、3 套 Node UI 测试、`tests/host.sh`（注意 `test_service_script` 需在 ext4 `/tmp` 运行）、`check_preview_admission.py`、`check_exit_threads.py`、`verify_preview.py`。

---

## 4. 真机摸底采样与优化前后实测追踪表

> 以下数据随优化推进持续补充，所有数值均来自 Pro S（`192.168.180.80:41769`）实机测量，不臆测、不估算。

### 4.1 Phase 0 基线摸底采样（Pro S `opt-vk13`, 2026-12-25 实测）

测试脚本：`build/pros-perf-opt/profile_pros.py`（冷/热桌面启动 + 空闲内存采样 + 26 秒标准化交互动画：菜单切换、连续窗口拖动、Dock 扫动、快速滑动 + 交互后内存采样 + 正常停止）。

- **整机内存增量（`/proc/meminfo` `MemAvailable`）**：
  - 启动前：`12,020 MiB` → 桌面空闲：`5,837 MiB`（净占用 **`6,183 MiB`**）→ 交互后：`5,852 MiB`（净占用 **`6,168 MiB`**）。
- **主进程（`com.pomelotech.hsm`，含 `gpu-host` + `libreims_vgpu.so` + ArkUI）`hidumper --mem`**：
  - 空闲桌面 Total PSS：**`533,690 kB`（521.2 MiB）**
    - `GL`（Vulkan GPU 内存）：**`226,860 kB`（221.5 MiB）**
    - `native heap`（`jemalloc`）：**`135,848 kB`（132.7 MiB）**
    - `Graph / Dma`（Swapchain 4×1920×1280）：**`43,328 kB`（42.3 MiB）**
    - `FilePage other`（memfd region + surface RAM）：`36,945 kB`（36.1 MiB）
  - 26 秒交互后 Total PSS：**`575,770 kB`（562.3 MiB，+41.1 MiB）**
    - `GL`：`226.9 MiB → 239.6 MiB`（+12.7 MiB）
    - `native heap`：**`135.8 MiB → 170.6 MiB`（+34.8 MiB！）**
- **Guest 进程群（141 个 `Native_libiharmony_runtime0`）**：
  - 单个普通后台 daemon 进程 PSS 普遍在 **`33–45 MiB`**（如 WindowServer `173.3 MiB`，Finder/Dock `127.6 MiB`，其余 139 个常驻服务各 `33–56 MiB`），合计占用了整机 ~`5.4 GiB` 内存。
  - `libiharmony_runtime.so` 静态 `.bss` 共 `18.25 MiB`（按需缺页分配，含 `g_page_history` 8.3 MiB、`g_bits` 4.1 MiB、`g_knotes` 2.75 MiB），配合鸿蒙内核拒绝 `MADV_FREE` 且 `reuse::discard` / `reclaim` 在 Release 被 `#ifndef NDEBUG` 关闭，各 guest 进程堆内存释放后难以回落。
- **交互动画帧率与耗时基线（`OHOS panel direct`，共 67 秒 / 681 帧）**：
  - **全局**：均值 `wait = 8.91 ms`（`ack = 8.50 ms`, `service = 8.39 ms`, `swap = 0.41 ms`），`max_swap = 20.99 ms`，超帧（>16.67 ms）`61/681 = 8.96%`。
  - **交互繁忙秒（≥20 fps）**：**峰值仅 `51 fps`**（均值 `34.0 fps`），`wait = 11.69 ms`（`service = 11.12 ms`），**`max_swap = 20.99 ms`**，**超帧率高达 `16.18%`（22/136 帧）**——直接印证用户反馈的“帧率上不去、动画有卡顿”。

### 4.2 优化迭代前后对比（Pro S `192.168.180.80:41769`，均基于正式 Release 构建）

| 批次 | 变更内容 | 全局 `srv` / `wait` / `over_frame` | 桌面就绪后交互繁忙 (`BUSY post`, ≥20fps) 峰值 FPS / `wait` / `srv` / `swap` / `over_frame` | 主进程热态交互后 PSS (`GL` / `native_heap`) & 前 77 个子进程合计 PSS | 备注 |
| --- | --- | --- | --- | --- | --- |
| **Baseline (`baseline-vk13`, 热)** | 优化前正式基线（60 Hz CA + `-v` + 默认池/无 duration + 无 `reuse`） | `8.39` / `8.91 ms` / `8.96%` | `51 fps` / `10.23` / `9.89` / `0.23 ms` / **`13.04%`** (15/115) | `562.3 MiB` (`GL 234.0` / `heap 166.6`) · 子进程77合计 `3,074.8 MiB`（WS `169.2`） | `slow_creates=0` |
| **Opt-v1 (`run1`, 冷缓存)** | GPU 补丁 + 去 `-v` + QoS + 120 Hz `--refresh`（尚缺 `reuse::enabled` 默认开 & `displaySync`） | `8.35` / `8.69 ms` / `7.42%` | 繁忙峰值 **`64 fps`**（均值 `41.4`），`max_swap 6.26 ms` | 冷编译期堆略高 · 子进程77合计 `3,044.3 MiB` | `hdc install -r` 触发冷编译 73.3s |
| **Opt-v2 (`warm2`, 热)** | 补开 `vm.cpp` `reuse::enabled` 默认值（512 槽位）；尚无 `displaySync` | `9.36` / `11.24 ms` / `15.66%` | `59 fps` / `12.56` / `9.38` / **`2.99 ms`**（LTPO 60Hz 反压！） / `22.78%` | `511.0 MiB` (`GL 206.0` / `heap 141.5`) · 子进程77合计 `2,998.1 MiB`（WS `154.5`） | 抓出 LTPO 60Hz `swap` 阻塞根因 |
| **Opt-v3 (`warm`, 热 — 最终版)** | 补全全链路内存回收（4096 槽+小跨度淘汰 / OHOS 直走 `MADV_DONTNEED` / `MIG_mach_vm_behavior_set` / 64 KiB purgable + 压力 `purge_volatile` / `shm::trim_idle`）+ ArkTS `displaySync` 120 Hz 声明 | **`7.27` / `8.45 ms` / `6.41%`** | **`63 fps`**（冷 `65`） / **`7.39`** / **`6.92`** / **`0.38 ms`** / **`2.09%`** (5/239) | **`505.8 MiB`** (`GL 206.0` / `heap 140.9`, **`-56.5 MiB`**) · 子进程77合计 **`2,950.5 MiB` (`-124.3 MiB`)**（WS **`152.4 MiB`**） | 启动 **38.94 s**（复测 **36.0 s**），`0` 慢编译、`0` fallback |

### 4.3 v3 补充实测：子进程内存构成剖析与多窗口回收复核

对 `v3` 运行态采样的典型后台子进程（中位数 `pid=32558`, PSS `34.6 MiB`）与最大子进程（`pid=35695`, PSS `166.4 MiB`）做 `hidumper --mem <pid>` 明细解剖：
- **普通后台子进程（中位数 34.6 MiB PSS）**：`AnonPage other` 占 **`33,208 kB`（32.4 MiB，93.6%）**，宿主 `native heap` 仅 `858 kB`、`.so` 仅 `73 kB`。即 143 个后台守护进程合计 ~`5.64 GiB` 的刚开机基底，几乎全部来自各进程 `exec` 后的私有匿名页（含 `dyld_shared_cache` 可写 `__DATA` / `__DATA_DIRTY` 与运行时常驻堆）。后续若需继续压低**开机静态基底**（而非仅运行期动态回收），应从共享缓存 `__DATA_CONST` 共享映射或精简常驻后台守护进程数量入手。
- **动态回收与防 OOM 实测**：
  - `opt-perf-v3-warm` 26 秒交互压测期间：宿主机 `MemAvailable` 从空闲 `5,767 MiB` 回升至交互后 **`5,829 MiB`（+62 MiB）**；
  - 多窗口开关复核（打开多个 Finder 窗口 / Applications 后关闭静置 8 秒）：`MemAvailable` 从 `5,960 MiB` → 窗口期 `5,973 MiB` → 关闭后 **`6,025 MiB`（净内存占用由 `5,214 MiB` 回落至 `5,149 MiB`，-65 MiB）**，验证物理页能够持续归还鸿蒙内核而非单调泄漏至 OOM。

---

## 5. 本轮变更文件清单、验证记录与回退开关

### 5.1 新增与修改文件
- **GPU Overlay 补丁与构建脚本**：
  - `gpu/patches/metal2vulkan-ohos-perf-defaults.patch`（OHOS 默认 `compact_pool()` + 相对时间戳 `queue.ran(ns)`）
  - `gpu/patches/reims-ohos-perf-memory.patch`（队列/窗口线程 `QOS_USER_INTERACTIVE=5`、短命令流免切分、统一内存 `cache_budget` 512–1536 MiB、稀疏 `Copied::Baseline` + ARM64 NEON `page_matches` + 单测）
  - `gpu/build-ohos.sh`（注册上述两项补丁并兼容 `MINE_BUILD_GPU_TIMING=0/1` 及双轮幂等）
  - `gpu/host/gpu-host.cpp`（`service_loop()` 通过 `dlopen("libqos.so")` 设置 `QOS_USER_INTERACTIVE=5`）
- **内核内存管理与系统刷新率**：
  - `kernel/mac_reuse.h`（`Ranges::capacity` 512→4096 + 满槽淘汰最小区间保大块堆区）
  - `kernel/vm.h` / `kernel/vm.cpp`（OHOS 默认开启 `reuse::enabled`、新增 `discard_reusable` / `zero_range` / `purge_volatile()`、`purgable_control` 阈值 256→64 KiB）
  - `kernel/bsd.cpp`（`B_madvise` 复用 `vm::discard_reusable` / `vm::zero_range`）
  - `kernel/mig.cpp`（实现 `MIG_mach_vm_behavior_set` / `MIG_vm_behavior_set` 的 `FREE`/`REUSABLE`/`ZERO` 真实回收）
  - `kernel/ipc.cpp`（内存压力通知触发 `vm::purge_volatile()` + 周期性 `shm::trim_idle()`）
  - `tests/test_mac_reuse.cpp`（新增 4096 槽位、淘汰策略、权限切换与 `mincore` 真实物理页回收单测）
- **HarmonyOS 宿主与 ArkTS UI**：
  - `harmony/entry/src/main/cpp/ohos_entry.cpp`（移除 `gpu-host` 默认 `-v`；动态查询 `OH_NativeDisplayManager_GetDefaultDisplayRefreshRate` 并在非兼容/非 legacy GPU 下传 `--refresh`）
  - `harmony/entry/src/main/ets/entryability/EntryAbility.ets`（向 `AppStorage` 同步 `macHostForeground`）
  - `harmony/entry/src/main/ets/pages/PanelConnection.ets` / `harmony/entry/src/main/ets/components/MacSessionView.ets`（传递 `refreshHz`、动态拖动合并周期、通过 `@kit.ArkGraphics2D` `displaySync` 声明 120 Hz 期望帧率并在退后台/隐藏/休眠时立即停止）

### 5.2 全量验证结果（均已通过）
- `gpu/build-ohos.sh --prepare-only` 双轮清洁+增量幂等校验 + `metal2vulkan-ohos-x90-trial.patch --check`：PASS
- `reims-vgpu-vulkan` `copied::tests`（含新增稀疏基线降级测试）：**15/15 PASS**
- Lavapipe + Khronos Validation Layers：`minimal12` **88/88 PASS**（0 validation error）、`core13` **95/95 PASS**（0 validation error）
- 宿主 C++ 测试套件（含新增 `test_mac_reuse` 共 15 项）+ `check_preview_admission.py` + `check_exit_threads.py`：ALL PASS
- Python 单测（`tools/macos/test_*.py` **88/88 PASS**）+ 3 套 Node UI 测试（`test_drag_input.mjs`、`test_mac_journal.mjs`、`panel_rows_test.mjs`）：ALL PASS
- Release 构建与审计：`tools/build-release.ps1` + `verify_preview.py`（unsigned APP & HAP）：PASS
- Pro S 真机最终安装包：`build/pros-perf-opt/HSM-1.0.4-ProS-opt-perf-v3.hap`（`internaltesting` 签名，SHA-256 `08273da8f70c8960442e47e40596718be39f4a953daedef2902b346388dce548`，当前已保留在 Pro S 且 macOS 会话已安全停止）。

### 5.3 运行时回退与排障开关
- 强制回退 60 Hz：在沙箱目录创建空文件 `macos-panel-beat60`
- 重新开启 `gpu-host -v` 详细日志：创建空文件 `macos-gpu-verbose`
- 单独关闭任一 GPU/内核新默认项：环境变量 `MINE_PANEL_DURATION=0`、`MINE_PANEL_POOL=default`、`MINE_PANEL_QUEUE_QOS=0`、`MINE_PANEL_SHORT_WHOLE=0`、`MINE_TEST_TRACKED_REUSE=0`

---

## 6. 1.0.5（`versionCode: 100000005`）评审修复、版本升级与实机验收记录

依据[指导方针](ohos-perf-memory-guidelines.md)与[代码评审](ohos-perf-memory-review.md)的整改要求，在升级至 `1.0.5`（`versionCode: 100000005`，按 `major * 100_000_000 + minor * 10_000 + patch` 编码，终版 `9.9.9` 为 `900090009`）并更换新应用图标前，完成全部两项 P0 正确性修复及 P1 回退/运行时项。

### 6.1 P0 / P1 修复清单与新增验证

| 优先级 | 项目 | 修复内容与源码位置 | 回归验证 |
| --- | --- | --- | --- |
| **P0-VM** | 修复 `MADV_ZERO` 及两个 Mach `VM_BEHAVIOR_ZERO` 入口 | 新增 `kernel/mac_zero.h`：在任何丢页或写入前通过 `/proc/self/maps` 逐段核验连续性（无空洞/`is_free_page`）、可写非执行（`PROT_WRITE && !PROT_EXEC`）、严格私有匿名（`perms[3]=='p' && ino==0 && dev==0:0 && path[0]!='/'`），并联合 `memobj::has_local_overlap` 与 `reuse::Guard`/`reuse::serial` 防止并发重映射；移除 `vm.cpp` `discard_reusable` 未经追踪的 `>=64 KiB` 追加 `MADV_DONTNEED` 回退分支；`bsd.cpp` 与 `mig.cpp`（`4810`/`3811`）分别映射对齐与错误码语义（`0/1/2/4`）。 | 新增 `tests/test_zero_range.cpp` 覆盖 13+ 场景（首字节为 0 偏移 4097 非 0、文件私有/共享映射拒绝并校验后备文件无篡改、`PROT_READ`/`PROT_NONE`/`RWX`/跨段空洞/部分页保邻字节/CoW/并发重映射/Mach 16 KiB 对齐），随 `tests/host.sh`（15/15 含 `test_mac_reuse`）全量通过。 |
| **P0-GPU** | 保留启用模板测试时的静态管线绕序语义 | 新增独立 overlay `gpu/patches/metal2vulkan-ohos-static-stencil-fix.patch`：将 `BakedState::normalized` 的绕序合并条件收窄为 `!self.tests.stencil`，更新静态归一化单测并在 `tests/draw.rs` 新增 4 组双面模板像素回归（CCW/CW 不对称写掩码、不对称正反参考值 255/2、不对称比较掩码、单编码器内模板开→关→开与延迟状态刷新），同时校验颜色与模板字节。 | Lavapipe + Khronos Validation Layers（`RUSTUP_TOOLCHAIN=stable`、`RUSTFLAGS="--cfg m2v_cpu_icd"`、`--test-threads=1`、`MINE_EXPECT_GPU_PROFILE`）：`minimal12` **92/92 PASS**、`core13` **99/99 PASS**（0 非预期校验错误，跳过项 1：`one profile among this cfg's devices`）。 |
| **P1-回退与构建** | 开关解析、QoS 一致性、计时构建对齐与压力回收节拍 | 1) `ohos_entry.cpp` 改用 `setenv(..., "1", 0)` 保留显式 `0`，Release 可用沙箱标记 `macos-no-tracked-reuse` / `macos-no-service-heap` / `macos-no-cache-pretrim` / `macos-panel-beat60` / `macos-gpu-verbose`，启动打印一次 `macOS policy ...`；`detect_refresh` 改按当前屏幕刷新率动态更新；`report_memory_level` 先转发来宾压力通知再执行 `mallopt(M_FLUSH_THREAD_CACHE, 0)` 并记录返回值；<br>2) `gpu/host/gpu-host.cpp` 服务线程遵守 `MINE_PANEL_QUEUE_QOS=0` 并输出 `OHOS gpu-host service QoS set=...`；<br>3) `gpu/patches/metal2vulkan-ohos-timing-defaults.patch` + `gpu/build-ohos.sh` 保证 `MINE_BUILD_GPU_TIMING=1` 与正式构建保持一致的紧凑池、QoS 与队列时长默认值（完成 6 轮 `TIMING=0 ↔ 1` 双向幂等校验）；<br>4) `kernel/ipc.cpp` 先派发压力通知再分批 `vm::purge_volatile(16 MiB / 16 objects)` 且在持续压力下维持周期 `shm::trim_idle()`；<br>5) `MacSessionView.ets` `stopDisplayRate()` 将 `off` 与 `stop` 拆分独立 `try/catch`；<br>6) `reims-ohos-perf-memory.patch`（`copied.rs`）以可失败 `try_reserve_exact` + 8 页回收池替换 `Box::new`，写入前预留基线页，OOM 故障注入不中止进程。 | `reims-vgpu-vulkan` `copied::tests` **17/17 PASS**（含纯色/渐变交替 0 额外分配复用与 OOM 故障注入恢复）；Python **88/88 PASS**；Node UI **3/3 PASS**；6 轮 `gpu/build-ohos.sh --prepare-only` 及 `x90-trial.patch --check` 全部 PASS。 |
| **版本与图标** | 升级 `1.0.5`（`100000005`）并更换新图标 | 更新 `harmony/AppScope/app.json5`、`MacLauncher.ets`（`鸿蒙桌面 · 1.0.5`）、`tools/macos/verify_preview.py`（`RELEASE_CODES["1.0.5"] = 100000005`）及 `harmony/AppScope/resources/base/media/app_icon.png`（1024×1024 源图，HAP 打包 512×512 RGBA 像素对比 `mean_rgb_diff=0.64`）。 | `tools/build-release.ps1` + `verify_preview.py` + `verify_release_pair.py --installed` 全检通过；真机截屏确认窗口标题栏、侧边栏、系统 Dock 新图标与 `1.0.5` 文案。 |

### 6.2 Pro S `1.0.5` 实机验收记录（按指导方针 §3 统一口径）

| 项目 | 记录内容 |
| --- | --- |
| **版本与环境** | `com.pomelotech.hsm` `1.0.5`（`versionCode: 100000005`，`debug: false`，SDK 26 `2in1`）；<br>- `libreims_vgpu.so` SHA-256：`d94c08a5909c2310ff4ed029b6ce0f816b52f70618f211ef543fe7fdd97811a5`；<br>- Unsigned APP SHA-256：`8f9d88c4add1b1dd045291fa77da3bd0c4237612425cf434835aa422f17f09b3`；<br>- AppGallery 签名 APP：`artifacts/pros-release/HSM-1.0.5-AppGallery.app`（SHA-256 `074f45757ba793f499d567940d15fa7ed174f6d7a23244372d35e1558fb515df`）；<br>- Pro S 内测签名 HAP：`artifacts/pros-release/HSM-1.0.5-ProS-internaltesting.hap`（SHA-256 `56a24678e88139bfe9995394d99dc1182cbd98b64dffaf2956a15af5e3c1e12a`，Entry SHA-256 `8ecfa1c3fa3f7a5000b5cd43c3ffd02d36c6ba254589146560e9eeb55c16f315`）；<br>- 关键 overlay SHA-256：`static-stencil-fix` `a3489721...`、`timing-defaults` `bd28f274...`、`perf-defaults` `d1826594...`、`reims-perf-memory` `663084d3...`；<br>- 设备：MateBook Pro S（`192.168.180.80:41769`，24 GB，Maleoon 935，Vulkan 1.3 原生路径，3120×2080 @ 120 Hz）。 |
| **变更与回退** | 启动日志实测核验：`macOS policy tracked_reuse=1 service_heap=default pretrim=default refresh_hz=120`、`OHOS gpu-host service QoS set=0`、`OHOS m2v submit/complete QoS set=0`、`OHOS panel control/refresh/ring0/window QoS set=0`、`OHOS panel queue QoS set=0 get=0 actual=5`、`OHOS panel displaySync expected=120 Hz`、`IOSurface device caches: 1519 MiB at most`（峰值驻留 `30 MiB`）、`macOS shared cache file data KiB=235120 ranges=17`。Release 非 root 环境下 `hdc shell` 无权限直写 `el2/files`，沙箱回退标记逻辑位于正式版源码非 `#ifndef NDEBUG` 路径，当前设备保持默认无覆盖标记。 |
| **正确性** | P0-VM 15/15 宿主测试含 `test_zero_range` & `test_mac_reuse` PASS；P0-GPU Lavapipe+VVL `minimal12` 92/92 & `core13` 99/99 PASS（含 4 项新增不对称双面模板像素测试，0 校验错误）；`copied::tests` 17/17 PASS；Python 88/88 & Node UI 3/3 PASS；`verify_release_pair.py --installed` PASS（确认 `ALLOW_WRITABLE_CODE_MEMORY` 等授权）。 |
| **性能与内存（Pro S 原生 1.3）** | 共采 3 轮（原始日志位于本机 `build/pros-perf-opt/v105/`）：<br>1) **`v105-install-cold`（覆盖安装首启冷编译）**：到桌面 `69.62 s`（28 次慢编译 `105.9 s`，7 次 fallback）；全部已记录呈现 `52/849 = 6.12%` `>16.67 ms`，交互窗 `38.07 s`（0 不连续）`20/444 = 4.50%` `>16.67 ms`；<br>2) **`v105-warm-reclaim`（热缓存 294.7 s 多轮交互）**：到桌面 **`36.98 s`**（Dock `33.24 s`，`0` 慢编译、`0` fallback）；**全会话全部已记录呈现（208 行，0 不连续）**：`103/2,459 = 4.19%` `>16.67 ms`，加权 `service 5.88 / swap 0.81 / wait 6.94 ms`，最高区间速率 **`70.93 次/s`**；**单调时钟划定交互窗（38.36 s，32 行，0 不连续）**：**`5/470 = 1.06%`** `>16.67 ms`，加权 `service 5.64 / swap 0.11 / wait 5.98 ms`，`max_swap 2.51 ms`；主进程空闲 PSS **`481.31 MiB`**（`GL 222.97 / native_heap 107.81 MiB`）；宿主机 `MemAvailable` 启动前 `11,869 MiB` → 空闲 `5,808 MiB`（增量 `6,061 MiB`）→ 交互后 `5,753 MiB`（`6,116 MiB`）→ 第 1 轮静置 12 s 回升至 **`5,820 MiB`（+67 MiB，增量 `6,049 MiB`）** → 第 2 轮静置 12 s `5,798 MiB`（`6,071 MiB`，无单调膨胀）→ 停止会话后立即恢复至 `11,409 MiB`（释放 `+5,611 MiB`）；<br>3) **`v105-warm-group`（热缓存全量去重进程群采样，注：本轮命中 75 s `macOS desktop dock waiting`，到桌面 `105.34 s`，`0` 慢编译、`0` fallback）**：全会话 `24/753 = 3.19%` `>16.67 ms`，交互窗（38.05 s，0 不连续）`3/417 = 0.72%` `>16.67 ms`（`service 5.73 / swap 0.21 ms`）；**全量去重进程群 PSS**（所有子进程 `SwapPss = 0`）：空闲 `主 496.44 + 141 子进程 5,691.98 = 6,188.91 MiB`（整机增量 `6,060 MiB`）→ 交互峰值 `主 541.16 + 142 子进程 5,727.32 = 6,268.97 MiB`（整机增量 `6,053 MiB`）→ 静置 15 s 回落至 **`主 509.12 (-32.04) + 142 子进程 5,737.85 = 6,235.83 MiB (-33.14 MiB)`**（主进程 `GL 232.26→218.72`，`native_heap 149.14→132.08 MiB`）→ 停止会话后 `MemAvailable` 由 `5,808` 恢复至 `11,431 MiB`（`+5,623 MiB`）。 |
| **范围说明与未覆盖项** | 1) 当前测试卷 `vintage` 账户开机停留在 macOS `loginwindow` 锁屏界面（自动化未触碰用户密码），因此上述交互负载验证的是 WindowServer/Metal/Vulkan 120 Hz 合成渲染与输入链路，尚未涵盖解锁后的 30–60 分钟多 Finder/Safari 长时耐久；<br>2) `Pro S 强制静态路径`与 **`X90 原生路径（16 GB / 32 GB）`** 实机待验（软件 Lavapipe `minimal12` 仅验证语义，不替代 X90 实机结论）；<br>3) Pro S 已保持安装 `HSM-1.0.5-ProS-internaltesting.hap`，用户卷完好，macOS 会话已正常停止。 |

---

## 7. X90（Vulkan 1.2 静态管线路径）专项深度优化与真机 A/B 实测记录

针对 MateBook Pro X90（`HAD-W32`，32 GB，OpenHarmony 7.0.0.130，Vulkan 1.2.309 `extensions12`/`renderPass`/`state=static`，60 Hz 请求刷新率）在 `1.0.5` 首轮评估（[X90-1.0.5.md](../build/x90-perf-opt/hsm-105-20261225-181131/X90-1.0.5.md)）中暴露的四项瓶颈，完成了真机 `macos-panel-timing` / `hidumper` / `hilog` 根因定位、专项修复与受控实机复测。

### 7.1 四项根因与落地方案

| 编号 | 真机实测根因 | 落地代码变更 |
| --- | --- | --- |
| **X90-1** | **公共 `VkPipelineCache` 冻结在 653 KB + 大管线阈值 64K 词过高**：`pipeline.rs` 仅在编译 ≥1000 ms 时触发 `mark_expensive()`，而 X90 上 33 条常见静态着色器耗时 50–352 ms（11K–28K 词）既未进 `static-large-v1` 也未达公共缓存翻倍（1.3 MB）写盘门槛，且会话停止时不落盘，导致每次重启宿主重复慢编译并触发 ≥160 ms 直显回退。 | [metal2vulkan-ohos-cache-persist.patch](../gpu/patches/metal2vulkan-ohos-cache-persist.patch) + [gpu-host.cpp](../gpu/host/gpu-host.cpp)：<br>1) OHOS `mark_expensive()` / `large_created` 慢编译阈值由 `1000 ms` 降至 `40 ms`，`large_static` 阈值由 `64K` 词降至 `8K` 词（快照预算 `6→12`）；<br>2) 公共 `VkPipelineCache` 新增 `common_needs_ohos_save`（增量 ≥64 KiB 或触发 40 ms 慢编译，最多 16 次检查点，3 s 去抖 + 24 字节帧摘要去重）与停机主动落盘 `Caches::flush_ohos()`；<br>3) 导出 `rvg_ohos_compiling()`，仅当驱动 `vkCreate*Pipelines` 正在执行时将单帧呈现超时从 160 ms 按 40 ms 步进宽限至最多 450 ms。 |
| **X90-2** | **并行分片重复扫描 `rt copied` 共享页（O(分片数) CPU/带宽税）**：实机三方对比发现 96 KiB 整块模式取消并行后拖动恶化至 `21.96 ms`（94.4% 超帧）；而 `8 KiB / 4 KiB` 并行分片虽将 `take to show` P50 压至 `16.4 ms`，却因每个分片重复对同一批 5.6 MB `Kind::Merges` 拷贝执行全量 `copy_in` / `merge_back` 扫描，10 秒白耗 `1,351 ms`（`9.92 GB`，1,989 次提交）。 | [reims-ohos-x90-perf.patch](../gpu/patches/reims-ohos-x90-perf.patch)：<br>1) 在 `rt_platform/{copied,command}.rs` 新增跨分片 `PartSync` 去重（可由 `MINE_PANEL_PART_SYNC=0` 关闭）：同一 Metal 命令缓冲的全范围 `Kind::Merges` 拷贝仅在首片执行一次 `copy_in`，并将非末片（且无事件信号）的写回合并延迟至末片统一执行一次（同时保持 `declare` 与每片 `Arc<Copied>` 生命周期）；<br>2) 将 OHOS `ohos_part_limit` 调整为 `bytes.div_ceil(8 KiB).clamp(2, 8)`（49 KB WindowServer 合成帧拆为 6–7 个平衡并行分片）。 |
| **X90-3** | **停会话后宿主驻留 `497 MiB`**：停会话后未对 `idroid-surfaces`（512 MiB memfd）与 `region_fd_` 空闲区打孔，未清理 `reims-vgpu` 库/表面缓存与 `metal2vulkan` `kernels`/`render_passes`/`recorders`，未调用 `mallopt` 归还堆页。 | [reims-ohos-x90-perf.patch](../gpu/patches/reims-ohos-x90-perf.patch) + [metal2vulkan-ohos-cache-persist.patch](../gpu/patches/metal2vulkan-ohos-cache-persist.patch) + [gpu-host.cpp](../gpu/host/gpu-host.cpp) + [ohos_entry.cpp](../harmony/entry/src/main/cpp/ohos_entry.cpp)：<br>会话退出后经 300 ms 静置确认调用 `idroid_gpu_session_idle()` → `rvg_ohos_session_idle()` 落盘管线缓存并释放空闲 `libraries`/`surface_views`/`surface_caches`/`kernels`/`render_passes`/`recorders`，随后对 `ram_base_` 与 `free_` 中未分配 `region` 区间执行 `MADV_REMOVE`/`FALLOC_FL_PUNCH_HOLE` 及 OHOS `mallopt(-1002/-101/-104, 0)`；统一内存 `cache_budget` 收紧至 `own_memory / 20`（`384–1536 MiB`）。 |
| **X90-4** | **启动期间 `host APP_CRASH (signo=0, code=0)` 根因定位**：X90 启动 `hilog` 证实 `ohos_entry.cpp` 启用 `--breakpoint-svc --host-tls` 后，`kernel/loader.cpp` 将部分 `svc #0x80` 重写为 `brk` 触发 `SIGTRAP (signo=5, si_code=1)`；HarmonyOS `MUSL-SIGCHAIN` 在 `idroid_signal_entry` 接管前先经过 `DFX_SignalHandler`，于 `launchd` 启动瞬间向 `hiAppEvent` 写一条 `signo=0, code=0` 记录（`noreturn=0`，进程未崩溃且正常进入桌面）。 | 严守不绕过系统 DFx/sigchain 安全边界原则，不做规避性篡改，记录实测根因供后续评估无断点路径或事件口径区分。 |

### 7.2 回归验证与产出清单
- **6 轮 GPU 补丁栈清洁/增量幂等**（`TIMING=0 → incr → 1 → incr → 0` + `x90-trial.patch --check`）：ALL PASS
- **单元测试 & VVL**：`metal2vulkan-runtime` `cache::` 29/29 & `baked_state` PASS；Lavapipe + Khronos Validation Layers 模板绕序与缓存套组 26/26 PASS（0 VVL 错误）；`tests/host.sh` 16 项 C++ 测试 + 2 项静态检查 PASS；Python 88/88 PASS；`verify_preview.py` + `verify_release_pair.py --installed` PASS
- **最新构建产物（同源 `libreims_vgpu.so` SHA-256 `61967096b34f038c9984a37393a52e4713a31c3139ae163435296ea3f3407ff3`）**：
  - Unsigned APP：`harmony/build/outputs/default/harmony-default-unsigned.app`（SHA-256 `08a9f5a69ff378c08d555f31d9210dcd247897ec883dcde941fe50c5af1e2915`）
  - X90 Release 调试签名 HAP：`build/x90-perf-opt/hsm-105-final/HSM-1.0.5-X90-Release-opt-debug-signed.hap`（SHA-256 `7eeebe4481cd12d5a547a156309cf295886893b33092b3d243ad0dc88f5e98eb`，与无签名 Release HAP 仅差 `.pages.info`）
  - Pro S 内测签名 HAP：`artifacts/pros-release/HSM-1.0.5-ProS-internaltesting.hap`（SHA-256 `69d6eca574534bcff88efba4fe6b5f7228d59c88f6352a048f3d3fab3ab9c5c7`）
  - AppGallery 签名 APP：`artifacts/pros-release/HSM-1.0.5-AppGallery.app`（SHA-256 `2ec05c8ee466f871a33e441f4d4bc83228b9a6106e1b672d82e498839e3f5e39`）

### 7.3 X90 真机三版对比数据（`1.0.4` vs `1.0.5-r1` vs `1.0.5-opt`）

| 指标（MateBook Pro X90，3120×2080，Vulkan 1.2 静态路径） | `1.0.4` 基线 | `1.0.5-r1`（X90 首测） | `1.0.5-opt`（本轮优化） | 相对 `1.0.5-r1` 变化 |
| --- | ---: | ---: | ---: | --- |
| **Finder 标题栏拖动平均 wait / service（680 px/s，11 次，截屏验位移）** | `20.03 / 19.72 ms` | `18.72 / 18.36 ms` | **`17.48 / 17.22 ms`** | **`-1.24 / -1.14 ms`（-6.6% / -6.2%）** |
| **Finder 拖动超 16.67 ms 占比** | `83.81%` (`176/210`) | `71.02%` (`272/383`) | **`47.08%` (`145/308`)** | **`-23.94 个百分点`**（较 1.0.4 降 36.73 pp） |
| **拖动 `take to show` P50 / P90（`reims_vgpu::summary`）** | — | `17.5 / 22.9 ms` | **`14.6 / 19.8 ms`** | **`-2.9 / -3.1 ms`（P50 落入 16.67 ms 预算内）** |
| **拖动 10 s `rt copied` 页扫描 / ≥5 ms 线程等待** | — | `461.7 ms` / `586.0 ms` | **`348.8 ms` / `142.9 ms`** | **`-24.5%` / `-75.6%`** |
| **Safari 三页呈现 wait / service / 超 16.67 ms / 回退** | `8.52 / 8.07 ms` / `9.50%` / `1` | `8.68 / 8.31 ms` / `6.39%` / `1` | **`8.08 / 7.68 ms` / `4.75%` / `0`** | **`-0.60 ms` / `-1.64 pp` / 回退清零** |
| **Safari 三页全组去重 PSS** | `7,773.41 MiB` | `7,360.45 MiB` | **`7,187.39 MiB`** | **`-173.06 MiB`**（较 1.0.4 降 586 MiB） |
| **Safari 菜单退出 20 s 后全组 PSS / 回收量** | — | `6,591.75 MiB`（回收 769 MiB） | **`6,477.23 MiB`（回收 710 MiB）** | **`-114.52 MiB`** |
| **全会话慢管线编译（次 / 累计 ms）与磁盘缓存大小** | `8 / 429.5 ms` | `33 / 1,924.9 ms`（缓存冻结 `654 KB`） | **`15 / 547.4 ms`（缓存 `1.08 + 1.05 MB`）** | **累计编译 `-71.6%`（启动与拖动 0 慢编译）** |
| **全会话直显回退（次 / 其中 ≥160 ms）** | `1 / 1` | `3 / 2` | **`1 / 1`（仅首次点 Safari 菜单编译 3 新着色器）** | **减少 2 次，主路径 0 回退** |
| **正常停会话后宿主 PSS（0 子进程残留）** | — | `496.91 MiB`（组 `497.80 MiB`） | **`348.52 MiB`（轻载 `320.96 MiB`）** | **`-148.39 MiB`（-29.9%）** |
| **Pro S（Vulkan 1.3，120 Hz）同步复核** | — | 交互 `service 5.64–5.88 ms`，停机 ~`500 MiB` | **`service 4.24–5.39 ms`（0/54 超帧），停机 `386.0 MiB`** | **无回归且停机内存同步下降 ~114 MiB** |

> **口径与局限说明**：
> 1) `final_recent` 拖动测试时桌面后台仍有一个 `mine-test` Finder 窗口叠加（两窗合成负载略高于 `1.0.5-r1` 单窗），实际单窗拖动耗时仍具备进一步优势；同轮 `final_apps` 因点击侧边栏坐标误隐藏窗口，其 `4.91 ms` 为空桌面数据，未纳入 Finder 拖动对比。
> 2) 热启动进入桌面本轮因预留 2 个 Finder 窗口恢复耗时 `36.55 s`（与 `1.0.5-r1` 恢复两窗的 `36.68 s` 持平）；静置桌面 PSS `6,161.36 MiB`（`142` 子进程）与 `1.0.5-r1` 的 `6,150.11 MiB` 处于同一误差带。
> 3) 当前仍未覆盖 30–60 分钟长时耐久、16 GB X90 型号及应用市场正式下发验证；X90 与 Pro S 均已正常停止会话并保留各自最新 `1.0.5` 包与用户卷。

## 8. Pro S 原生 Vulkan 1.3 图形优化与实机对照（2026-12-26）

**双 Finder 窗口拖动时，成功直显调用的平均等待从 8.76 ms 降至 8.13 ms，超过 8.33 ms 的占比从 58.85% 降至 40.95%。** 数据反映宿主的呈现等待。实际显示间隔、物理掉帧率和输入到上屏延迟还需要独立测量。

### 8.1 实现与边界

- [Metal 到 Vulkan 的状态去重补丁](../gpu/patches/metal2vulkan-ohos-dynamic-dedup.patch) 在参数校验、裁剪或范围限制后比较状态，跳过重复的视口、裁剪、面剔除、绕序、混合常量和模板参考值。浮点数按位比较。视口变化仍更新裁剪，只改裁剪时不再重复提交视口。
- 双面模板值相同时合并为一次 `FRONT_AND_BACK`。增量更新时同时检查旧值，避免漏掉仅背面变化。保留首次全量设置、尚未提交的变化及静态管线路径。新像素测试覆盖连续绘制、切换绕序、单面变化和恢复双面对称。
- [构建脚本](../gpu/build-ohos.sh) 在静态模板修正后应用补丁。[宿主统计](../gpu/host/gpu-host.cpp) 在原有 `over_frame` 之外追加 `over_120`，分别按超过 1000/60 和 1000/120 ms 计数。未改变刷新率、来宾分辨率、直显超时和回读策略。

### 8.2 六轮拖动对照

Pro S（MOR-M1，24 GB，Maleoon 935）使用 Vulkan 1.3.309 动态渲染与动态状态，宿主 3120×2080、120 Hz，来宾 1920×1280。两份 HSM 1.0.5 Release 使用同一份独立工程快照和设备内测签名。对比解包内容，只有 `libreims_vgpu.so` 和签名相关的 `.pages.info` 不同。对照使用上轮保留的 GPU 库，优化库重新编译，库构建环境与机器负载仍可能影响差值。

同一 macOS 卷内上下摆放两个 Finder 窗口。先用截图核对窗口实际位移，再沿标题栏在 (2000,1120) 和 (840,1120) 之间交替拖动 12 次，速度 780 px/s。每轮含自动化输入间隙，持续约 28–32 秒。依次测优化版两轮、原库两轮、再装优化版两轮。

| 轮次 | 成功直显调用 | 平均 wait (ms) | 平均 service (ms) | 平均 swap (ms) | 超 8.33 ms 次数 | 超 16.67 ms 次数 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| dedup1 | 1186 | 8.059 | 7.758 | 0.130 | 482 | 0 |
| dedup2 | 1174 | 8.172 | 7.848 | 0.150 | 498 | 0 |
| control1 | 1122 | 8.852 | 8.436 | 0.263 | 683 | 1 |
| control2 | 1138 | 8.667 | 8.303 | 0.216 | 647 | 0 |
| confirm1 | 1162 | 8.134 | 7.954 | 0.034 | 461 | 0 |
| confirm2 | 1159 | 8.150 | 7.956 | 0.053 | 476 | 1 |
| 原库合计 | 2260 | 8.758 | 8.369 | 0.239 | 1330 (58.85%) | 1 |
| 优化库合计 | 4681 | 8.128 | 7.878 | 0.092 | 1917 (40.95%) | 1 |

按成功调用数加权，平均等待下降 7.2%，超 8.33 ms 占比下降 17.90 个百分点。优化版前后两组占比分别为 41.53% 和 40.37%。六轮拖动区间均未见计数断档或直显回退。此前 §7 的原内测包另测两轮，2280 次平均 8.48 ms，缺少 `over_120` 字段且宿主代码有差异，未合并。

复算时按设备时间标记，仅纳入相邻两次 `OHOS panel direct` 汇总时间均落在拖动区间内的完整段。核对累计呈现数差值等于本段次数，将每段均值乘以本段次数求和后除以总次数。回退另计。日志均值已四舍五入，无法恢复逐帧分位数。原始记录在本机 `build/pros-perf-opt/graphics-1226/`，运行 `python build/pros-perf-opt/graphics-1226/stats.py` 可从 `events.txt` 和分轮日志生成 `stats.json`。

### 8.3 启动、残留问题与后续验证

- 最近一次优化版启动采样出现两次直显回退，等待分别为 281.4 和 280.8 ms，之后恢复 Vulkan。第二次回退前约 9 ms，日志记录一条 28,609 词、用时约 277 ms 的图形管线创建。对照启动也记录同规模约 287 ms 的创建，其采样中未见回退。启动日志是分段抽样，无法确认完整发生率、因果关系或排除启动回归。
- 两版均有 `native signo=0 code=0` 宿主事件与来宾 `IOMFB_bics_daemon` 的 signal 11，均进入桌面并可交互。事件原因仍需单独核实。
- 下一轮优先关联管线键、缓存命中、编译起止和呈现应答，分别对照冷启动与热启动。拖动时 `service` 仍约 7.88 ms，可继续分解服务线程排队、命令编码、同步等待和 GPU 完成时间。增加显示端时间戳及输入标记，检查实际显示间隔和输入到可见响应的 P50、P95、P99。

### 8.4 验证、产物与回退

- Lavapipe 和 Vulkan 验证层下分别跑 `core13` 与 `minimal12`。两档各通过 50 项绘制测试、22 项扩展检查，两组有重叠。扩展检查发现原有的全功能模拟设备在强制静态模式下断言失败，撤掉本轮绘制补丁仍复现。[测试修正](../gpu/patches/metal2vulkan-ohos-icd-full-features.patch) 保留全功能集合相等的断言，另验受限模式下的渲染方式、反馈循环和附件读取。仅改测试，未改变实机执行逻辑。
- 固定源码包重新解压后按 `MINE_BUILD_GPU_TIMING=0 → 0 → 1 → 0 → 0` 依次执行 `bash gpu/build-ohos.sh --prepare-only`，原工程另做两次增量准备。检查 X90 试验补丁可应用，并逐字节核对渲染编码器和两个测试源文件。
- Linux 主机 Python 97 项、C++ 18 项与准入及退出检查、Node 三组通过。Windows 直接运行 Python 时有三项 Linux 路径和执行权限相关断言失败。未覆盖全部 Rust 套件、长时耐久、X90 本次实机复测或应用市场下发。
- 设备安装 `com.pomelotech.hsm` 1.0.5（100000005），`debug=false`，Release / internaltesting。已核对 SDK 签名、设备授权及安装权限。测试包使用本次隔离快照，未纳入之后并行开发的其他功能。正常停止会话后原生子进程为零，保留优化版及原卷。
- 本机目录 `build/pros-perf-opt/graphics-1226/` 内，`HSM-1.0.5-ProS-dedup.hap` 的 SHA-256 为 `a5094b409c2d0d31b8c4539082dcc6c41b89a1f74aca1d363c3ecc5c97010edb`，`HSM-1.0.5-ProS-control.hap` 为 `79d2dadcbd71782854e6fe29a322a5faf07aa86b795b47eaa9218ea5f1a6b3b6`。两处构建缓存已同步测试过的原始 GPU 库，SHA-256 为 `3ce7b002a41cd04fe8d88115176a08c82f93e49198d516ec62694102ffc049fe`。
- 需要回退时先正常停会话并确认原生子进程退出，再在指定 Pro S 上同签名覆盖安装对照包。恢复 §7 原内测版本可选 `artifacts/pros-release/HSM-1.0.5-ProS-internaltesting.hap`。如签名不符，保留卷并停止操作。原内测包和商店包均未替换。
