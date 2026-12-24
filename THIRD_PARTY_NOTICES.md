# Source origins and licenses

- The iKernel and iHarmony-derived parts retain the iDroid GPL-3.0-or-later license. See [LICENSE](LICENSE) and the [iDroid base revision](https://github.com/tiann/iDroid/commit/98546467f4c474fe4cc768b3f38ab87dc47cf8ad).
- Mine-derived bridge, SDK declarations and signature helpers retain their source notices and [MIT license](LICENSE-Mine).
- The GPU patches build on iDroid's GPU port and the upstream projects [reims-vgpu](https://github.com/steelbrain/reims-vgpu/tree/abc5591f05303feed659d4236edfdef15c03aec7) and [metal2vulkan](https://github.com/steelbrain/metal2vulkan/tree/ea3ae5c095719234b213ec521b67e16b5dffc6d5). Their license files are included in the upstream source archives. The patches carry HarmonyOS and Maleoon build changes.
- The audio driver sources in guest/audio originate from the same iDroid revision. The virtual clock adjustments are applied by guest/build_audio_driver.sh.
- The AEA helper in tools/fwprep/aea carries its own [MIT license](tools/fwprep/aea/LICENSE). Go dependency versions and checksums are recorded in [go.mod](tools/fwprep/go.mod) and go.sum.
- The guest C++ runtime is built from [LLVM 20.1.8](https://github.com/llvm/llvm-project/tree/llvmorg-20.1.8). The build copies the libc++, libc++abi and libunwind license files into the runtime resources.
- Apple SDKs, OS images, user volumes, device profiles and signing keys are supplied separately and are excluded from the source tree.
