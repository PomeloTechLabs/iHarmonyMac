# iHarmonyMac

iHarmonyMac 在 HarmonyOS ARM64 设备上运行原版 macOS 用户空间。iKernel 处理 Darwin 系统调用、Mach IPC 和 IOKit，来宾 Mach-O 由 ARM64 CPU 原生执行。Pro S 的图形路径使用 reims-vgpu 和 metal2vulkan，将 Metal 命令提交给 Maleoon 935。

## 当前状态

以 macOS 26B131 为验证版本。Pro S 已完成独立测试卷的原版自动登录，`gui/501` 已拉起 Finder 和 Dock。画面可以显示 Dock，桌面背景和图标仍不完整。桌面稳定性、键鼠交互和重启后数据保留仍待验收。

内核和鸿蒙应用源码已经合并在本仓库，无需同时检出 Mine。初始基线来自 [iDroid](https://github.com/tiann/iDroid/commit/98546467f4c474fe4cc768b3f38ab87dc47cf8ad)、iHarmony 的鸿蒙移植和 Mine 的 macOS 容器实验。独立测试卷参考 [XNULinux](https://github.com/AFK-surf/xnulinux) 的 Data 卷启动方式。卷导入沿用 HSL 的链接索引格式。

## 构建

1. 使用 DevEco Studio 的 HarmonyOS 26 SDK 打开 `harmony/`，按本机证书生成调试签名。命令行构建时，先在 `harmony/entry` 运行 `ohpm install`，再在 `harmony/` 运行 `hvigorw --mode module -p product=default -p module=entry@default -p buildMode=debug assembleHap`。
2. GPU 后端需要 Rust 的 `aarch64-unknown-linux-ohos` 目标、LLVM 和 HarmonyOS native SDK。设置 `OHOS_NATIVE_SDK` 后运行 `bash gpu/build-ohos.sh`。脚本在固定的 `build/gpu-src` 中准备两份固定版本的源码，通过补丁重建宿主库，并将 wire 头文件和库放在 `build/gpu-ohos`。
3. 用具备 arm64e 支持的 Apple 工具链编译 GPU 来宾驱动。在 `build/gpu-src/reims-vgpu/guest/bundle` 运行 `make bundle ARCH=arm64e`。构建时使用匹配的 macOS SDK。将保留 PAC 的薄切片与该项目的 `Info.plist` 安装到 `harmony/entry/src/main/resources/resfile/arm64e/reims-graphics.bundle/Contents`，其中 Mach-O 路径为 `MacOS/reims-graphics`，并添加空文件 `Resources/wire-version-3`。随后构建 `entry` 调试 HAP。
4. 在 `tools/fwprep` 用 Go 1.26 构建原版镜像准备工具。从本地恢复镜像准备 System、OS Cryptex、App Cryptex 和 Data 模板。使用 `tools/macos/pack_full_volume.py` 的四个组件入口和 `finalize_full_volume.sh` 导入 `macos-full-import`。PAC 缓存校验与本机来宾映像由 `check_pac_cache.py`、`prepare_native_cache.py` 和 `pack_native_images.py` 准备。各工具的 `--help` 列出具体输入。
5. `macos-native-test-desktop` 使用独立 Finder 测试卷。先使用 `prepare_finder_account.py` 准备独立测试账号，再使用 `check_desktop_profile.py` 核对卷的 inode 和原版系统切片。启动命令为 `hdc shell aa start -b com.pomelotech.iharmony.probe -m entry -a EntryAbility --ps mode macos-native-test-desktop`。首次设置与 Finder 测试卷由应用启动时的卷选择逻辑管理。

固件、已生成的账户数据、工具链、签名文件和 HAP 均由构建或部署环境提供。源代码和依赖说明见 [许可证说明](THIRD_PARTY_NOTICES.md)。

## 回归测试

```sh
python -B -m unittest discover -s tools/macos -p 'test_*.py'
node tools/macos/panel_rows_test.mjs
cd tools/fwprep
go test ./...
```

在 Pro S 验收时核对原版登录成功日志、控制台 UID、`gui/501`、Finder 与 Dock 可见、键鼠操作以及重启后的测试文件。GPU 通过硬件设备名和来宾回读独立验证。
