# iHarmonyMac

在 HarmonyOS ARM64 电脑上运行 macOS 用户空间。来宾代码由 ARM64 CPU 原生执行，iKernel 处理 Darwin 系统调用、Mach IPC、进程与内存管理和 IOKit，图形由 reims-vgpu 和 metal2vulkan 提交给 Vulkan。

本仓库直接维护已合并的源码。构建无需检出 Mine 或 iHarmony，也无需从其他工程运行 stage.py。**旧柚果易通 1.0.8** 沿用包名 `com.pomelotech.hsm`，versionCode 为 100000008，发布目标为 HarmonyOS SDK 26 的 `2in1` 和 `tablet` 设备。

本次调整了[系统设置的 Apple 账户服务](docs/apple-account-compatibility.zh-CN.md)和[无线连接、电池状态](docs/host-hardware-compatibility.zh-CN.md)。在「偏好设置 → 鸿蒙宿主硬件」可为当前连接单独开启 Wi-Fi 名称和信号共享，默认关闭。Apple 账户提交后的响应以及原生无线连接显示仍需验证。

## 从哪里开始

| 目录 | 主要内容 |
| --- | --- |
| [kernel](kernel) | iKernel、Mach IPC、启动服务、写时复制、内存分档、进程退出和网络 |
| [harmony](harmony) | 可用 DevEco Studio 打开的工程，含 ArkUI 工作空间、原生入口、显示、输入、音频和日志 |
| [guest](guest) | 来宾桌面助手、TLV 和跨架构回调、音频驱动、网络、启动任务 |
| [gpu](gpu) | 宿主显示、来宾 Metal 插件、固定上游版本及 Vulkan 1.2 和 1.3 适配补丁 |
| [tools/fwprep](tools/fwprep) | Go 镜像导入、应用安装、恢复库及其测试 |
| [tools/macos](tools/macos) | 资源装配、验包、诊断解析和界面回归 |
| [src](src)、[sdk](sdk) | 文件事件、网络接口、签名读取和 Darwin ABI 声明等依赖 |
| [tests](tests) | 使用 Linux 主机验证进程、内存、服务、诊断和图形能力判断 |
| [性能与内存优化指导方针](docs/ohos-perf-memory-guidelines.md) | 修复优先级、Release 回退、性能采样、实机验收和每轮记录模板 |
| [桌面内存管理](docs/ohos-desktop-memory.zh-CN.md) | 应用启动预算、短时排队、缓存回收、诊断与回退，以及 Pro S 验证记录 |

[账户与 iCloud](docs/apple-account-compatibility.zh-CN.md)与[应用服务](docs/app-service-compatibility.zh-CN.md)记录了兼容范围和待验证的行为。[内建应用逐项记录](docs/builtin-apps-26B131.zh-CN.md)列出 66 个应用的窗口采样、服务及功能边界。实验性 Apple 推送与扩展应用服务分别控制，默认均关闭。Pro S 的测试方法和数据见[图形架构优化](docs/ohos-pros-graphics-architecture.md)。

[宿主硬件与切窗](docs/host-hardware-compatibility.zh-CN.md)列出了网络、电池、音频、窗口亮度、输入设备和手势的实际支持范围，以及统一版的 Pro S 验证记录。

## 构建运行组件

在 Linux x86-64 的本地文件系统中检出本仓库。使用不含空格的工程路径，避免 Ninja 解析路径时拆分参数。验证环境为 Arch Linux、Go 1.26、Clang / LLVM 和 LLD 23.1.5、Rust stable、Python 3.12 或更新版本。还需 Git、curl、tar、make、Ninja、patch、binutils、llvm-lipo，以及 HarmonyOS SDK 26 的 native 目录。第一次构建会下载并校验 GPU 上游源码，Cargo 和 Go 也需要依赖缓存或联网。

在仓库根目录准备以下三个路径，可使用指向已有工具链的符号链接。

| 路径 | 内容 |
| --- | --- |
| `build/macos-container/macos-sdk/MacOSX26.1.sdk` | 有权使用的 macOS SDK |
| `build/macos-linker/lld23/bin/ld64.lld` | 支持 arm64e 的 Mach-O 链接器 |
| `.cache/sources/llvm-project-llvmorg-20.1.8` | LLVM 20.1.8 源码，含 libc、libcxx、libcxxabi 和 libunwind |

```bash
export OHOS_NATIVE_SDK="/path/to/openharmony/native"
rustup target add --toolchain stable aarch64-unknown-linux-ohos
bash tools/build-runtime.sh
```

脚本依次构建宿主 Vulkan 库、来宾组件、Metal 插件和恢复库，最后将 45 个运行文件、原生库和头文件装配到当前工程。若使用 WSL 和独立的 Windows 检出，两边须基于同一提交。可将 Windows 检出的挂载路径作为唯一参数，例如 `bash tools/build-runtime.sh /mnt/d/Git/iHarmonyMac`。只需重新装配时运行 `python3 -B tools/macos/install_runtime.py --to /mnt/d/Git/iHarmonyMac`。

## Windows 打包

准备 DevEco Studio、SDK 26、Node.js 24 和 Python。运行下列命令前确认系统盘和工程盘各有至少 30 GiB 空间。

```powershell
pwsh -NoProfile -File tools/build-release.ps1
```

脚本使用仓库中的空签名配置，生成并检查 `harmony/build/outputs/default/harmony-default-unsigned.app`。用 `-Studio` 可指定其他 DevEco Studio 安装目录。调试时可在 DevEco Studio 打开 `harmony/`，使用本机针对 HSM 和目标设备的调试授权。提交前检查构建配置，勿提交本地签名、设备标识、固件或用户卷。已有卷升级应使用同包名和同签名，避免卸载清除数据。

### 隔离构建的产物保留

同一条测试线复用一个暂存目录。验包后在 `artifacts/` 中保留当前包、一个可用回退包及对应的校验和实机记录。用于复现的改动保存到 Git、补丁或 `source.tar`。归档核对后，清理已结束构建暂存目录里的 `.cxx`、`cache`、`generated`、`intermediates` 和重复打包输出。构建所需的 GPU 库和工具链仍按上文的固定路径存放。

## 核对 Release 权限

HSM 需要在 entry 模块声明 `ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY`，并在内测和上架两份 Release Profile 的 `allowed-acls` 中获得授权。共享目录还需要 `FILE_ACCESS_PERSIST`。默认网络状态及会话中的只读 Wi-Fi 信息使用 `INTERNET`、`GET_NETWORK_INFO` 和 `GET_WIFI_INFO`。当前宿主没有直接读取系统剪贴板，保留签名授权中的 `READ_PASTEBOARD` 即可，无需在应用中申请。

将未签名 APP 以 `app_gallery` 签名，从同一份 APP 提取 `entry-default.hap` 以 `internaltesting` 签名。可在 Windows 上用 DevEco SDK 验证两份签名、权限和包内文件，并核对已连接的测试设备。

```powershell
python -B tools/macos/verify_release_pair.py .\store.app .\test.hap --target 'HDC目标'
```

省略 `--target` 时跳过指定设备核对。安装前检查现有应用签名，遇到 `9568332` 应保留原安装和卷。安装后在上述命令末尾加 `--installed`，通过 `bm dump` 核实安装版本、签名身份、`release / internaltesting`、`debug=false` 及各权限的授权状态，再实际启动桌面。内测结果只覆盖指定设备，仍需验证商店下发。

## 回归与实机验证

在 Linux 仓库根目录运行以下命令。界面测试使用 Node.js 24。

```bash
python3 -B -m unittest discover -s tools/macos -p 'test_*.py'
node tools/macos/test_mac_journal.mjs
node tools/macos/test_drag_input.mjs
node tools/macos/panel_rows_test.mjs
node tools/macos/test_host_devices.mjs
node tools/macos/test_host_input_status.mjs
node tools/macos/test_host_wifi.mjs
node tools/macos/test_mac_network.mjs
node tools/macos/test_touchpad_input.mjs
node tools/macos/test_window_swipe.mjs
(cd tools/fwprep && go test ./...)
bash tests/host.sh
```

[1.0.4 迁移核对](docs/1.0.4.md)记录了原版设备测试和本次独立构建的差异。[X90 测试说明](tools/macos/X90_TEST.zh-CN.md)覆盖普通与兼容启动、显示切换和诊断导出。仅使用有权使用的恢复镜像及软件，建议在独立测试卷上验收。

## 来源和许可

基于 [iDroid](https://github.com/tiann/iDroid/commit/98546467f4c474fe4cc768b3f38ab87dc47cf8ad)、iHarmony 的鸿蒙移植和 Mine 的 macOS 容器实验。独立卷参考 [XNULinux](https://github.com/AFK-surf/xnulinux) 的 Data 卷启动方式。详见 [第三方来源与许可证](THIRD_PARTY_NOTICES.md)。
