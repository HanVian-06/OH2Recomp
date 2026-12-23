# OH2Recomp — Oceanhorn 2 Android Vulkan Runtime & Standalone Launcher

English | [简体中文](#简体中文版)

[![Platform](https://img.shields.io/badge/Platform-Android%20ARM64%20(API%2029%2B)-3DDC84?logo=android&logoColor=white)](https://github.com/HanVian-06/OH2Recomp)
[![Graphics](https://img.shields.io/badge/Graphics-Vulkan%201.1%2B%20%7C%20ASTC%20LDR-AC162C?logo=vulkan&logoColor=white)](https://github.com/HanVian-06/OH2Recomp)
[![Shaders](https://img.shields.io/badge/AIR%202.0%20%E2%86%92%20SPIR--V-4%2C544%2F4%2C544%20spirv--val%20PASS-brightgreen)](docs/analysis/shaders_air.md)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**OH2Recomp** is an open-source native compatibility runtime, ARM64 Mach-O loader, **on-device C++17 Apple AIR 2.0 → SPIR-V 1.3 shader compiler**, Metal 2.0 → Vulkan 1.1 translation layer, and Arcadian-themed Android Launcher that runs the decrypted iOS ARM64 binary of **Oceanhorn 2: Knights of the Lost Realm** (Unreal Engine 4.23) natively on Android ARM64 devices.

> [!IMPORTANT]
> **Legal & Asset Notice:** This repository and its Release APKs contain **zero copyrighted game files, binaries, icons, textures, audio, or shaders**. Users must supply their own legally obtained, decrypted Oceanhorn 2 iOS `.ipa` (`LC_ENCRYPTION_INFO_64.cryptid == 0`) via the in-app **IMPORT .IPA** launcher.

---

## End-User Installation (No PC Required)

1. Download and install **`oh2_android-release.apk`** (~2.7 MB) from [**GitHub Releases**](https://github.com/HanVian-06/OH2Recomp/releases) on an Android ARM64 device:
   - **Minimum Specs:** `arm64-v8a`, Android 10+ (API 29+), 6 GB+ RAM, Vulkan 1.1+ GPU with hardware **ASTC LDR** support.
2. Open **Oceanhorn 2** to launch the **Arcadian Launcher**.
3. Tap **IMPORT .IPA** and select your legally obtained, decrypted Oceanhorn 2 `.ipa`.
4. The Launcher automatically:
   - Streams and extracts `OH2` and `cookeddata/` from the `.ipa` into app storage,
   - Verifies the ARM64 Mach-O header (`cryptid == 0`),
   - Compiles all AIR 2.0 shaders from the supplied IPA directly on-device into a Vulkan 1.1 `SPVC v1` binary cache (`~3 seconds` across multi-threaded workers; the reference IPA has **4,544 shaders / 4,482 unique MTLB modules**, other builds vary, e.g. 4,609 or 4,734).
5. Tap **PLAY OCEANHORN 2**!

---

## Architecture Overview

```mermaid
flowchart TD
    IPA["User-Supplied Decrypted .IPA"] --> L["Arcadian Launcher & SAF Importer (android/app/java/)"]
    L --> C["On-Device C++17 AIR 2.0 -> SPIR-V 1.3 Compiler (src/air2spirv_cpp/)"]
    C --> H["SPVC v1 Binary Shader Cache (spirv_cache.bin)"]
    L --> A["Decrypted iOS ARM64 Mach-O Binary (OH2)"]
    A --> B["Mach-O Loader & Dyld Fixups (src/loader/)"]
    B --> RT["Darwin / ObjC / Foundation / UIKit / GCD Bridge (src/runtime/, src/libc_wrapper/)"]
    RT --> D["Metal 2.0 -> Vulkan 1.1 Shim (src/metal_vk/)"]
    H --> D
    D --> E["Vulkan 1.1 Foundation & VMA Staging Ring (src/vk_foundation/)"]
    RT --> I["Android Platform Bridges: NativeActivity, Touch, AAudio, VSync (src/platform/, android/)"]
    E --> J["Android GPU (Vulkan 1.1+ / Native ASTC LDR)"]
```

## Key Technical Highlights

- **Headless Mach-O ARM64 Runtime Loader (`src/loader/`)**:
  - Parses `MH_MAGIC_64` segments (`__TEXT`, `__DATA`, `__LINKEDIT`), applies `LC_DYLD_INFO_ONLY` rebase/bind fixups (**520,119** on the reference build), resolves undefined Darwin/ObjC/C++ symbols (**805** on the reference build, including Darwin-to-AAPCS64 variadic trampolines), and synthesizes ARM64 DWARF `.eh_frame` unwind tables from `__unwind_info`.
- **Darwin, Objective-C & Foundation Runtime (`src/runtime/`, `src/libc_wrapper/`)**:
  - Lock-free fast-cached ARM64 `objc_msgSend` / `objc_msgSendSuper2` dispatch (`objc_msgSend_arm64.S`), ARC retain/release/`dealloc` + zero-alloc `NSAutoreleasePool`, Apple Blocks (`_Block_copy`/`_Block_release`), libdispatch GCD queues/semaphores, `NSThread`/`NSRunLoop`/`NSCondition`/`NSData`/`NSString`/`UIKit` bridges, and Darwin-to-Bionic POSIX shims (`errno`, `stat64`, `dirent64`, `pthread`, `sysctl`, `mmap`/`vm_allocate`).
  - Automatic big-core CPU affinity (`Cortex-A720`) and priority tuning for UE4 `GameThread`, `RenderThread`, `RHIThread`, `TaskGraph`, and `AChoreographer`.
- **On-Device C++17 AIR 2.0 → SPIR-V 1.3 Shader Compiler (`src/air2spirv_cpp/` & `tools/air2spirv/`)**:
  - Parses UE4 PAK v8 shader archives (`ShaderArchive-Global-SF_METAL.ushaderbytecode` and `ShaderArchive-OH2-SF_METAL.ushaderbytecode`) and compiles all **4,544 shaders** (**4,482 unique MTLB bitcode modules**) to Vulkan 1.1 SPIR-V 1.3 directly on Android in ~3 seconds.
  - **4,544 / 4,544 (100.00%)** pass `spirv-val --target-env vulkan1.1` with byte-identical `SPVC v1` output vs the offline Python reference compiler.
  - Full lowering for Apple programmable blending / framebuffer fetch (`air.render_target` → `OpImageFetch` with RGB vs depth-only `.a` tracking), vector float/integer conversions (`air.convert.f.v*` for accurate CSM shadow cascades), `air.gather_texture_2d`, explicit `Lod`/`Bias`/`ConstOffset` sampling, and collision-free Vulkan 1.1 `Location 0..15` stage I/O mapping.
- **Metal 2.0 → Vulkan 1.1 Shim (`src/metal_vk/`, `src/vk_foundation/`)**:
  - Zero-copy hardware **ASTC LDR/sRGB** texture passthrough across all Apple `MTLPixelFormatASTC_*` block sizes.
  - `VK_KHR_dynamic_rendering` (with `VkRenderPass` fallback), `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC`, persistent cross-frame descriptor set caching, bucketed `MTLBuffer` recycling pool (`4 KiB..1 MiB`), persistent multi-resolution/format `fb_fetch` snapshot pool, cached subresource attachment `VkImageView`s, on-demand GPU-preamble DMA (`slot.preamble_cmd`) for buffer-backed textures, hardware occlusion queries, persistent `VkPipelineCache`, and Android ADPF performance hint integration.
- **Android Platform Integration (`src/platform/`, `android/`)**:
  - `ANativeActivity` lifecycle with sticky immersive fullscreen, Back-key swallowing, and Home/Recents state preservation.
  - `AU3DMixerEmbedded` / CoreAudio → **AAudio** low-latency stereo mixer with automatic focus/lifecycle pause & resume.
  - Crystal-locked `AChoreographer` → `CADisplayLink` hardware VSync divider supporting both **30 FPS** (60 FPS OFF) and **60 FPS** (60 FPS ON) in-game modes across 60/90/120 Hz displays, plus full multi-touch `UIEvent` / `UITouch` translation.

### Verified Devices and IPA Builds

| Device | SoC / GPU | Vulkan | Verified IPA builds |
|---|---|---|---|
| Samsung Galaxy A56 (`SM-A566B`) | Exynos 1580 / Xclipse 540 | 1.3 | Reference build (4,544 shaders) |
| Qualcomm Adreno Android phone | Snapdragon / Adreno | 1.1+ | `100.87173.221121` (4,609 shaders) |
| vivo Pad 2 (`PA2373` / `DPD2221`) | MediaTek Dimensity 9000 / Mali-G710 MC10 | 1.1 | `100.86574.220622` (4,734 shaders), `100.87173.221121` (4,609 shaders) |

All verified devices are `arm64-v8a`, Android 10+ (API 29+), with hardware ASTC LDR. Other chipsets (Immortalis, older Mali, PowerVR, etc.) are structurally supported via standard Vulkan 1.1 + ASTC LDR but remain community-verification pending. The launcher resolves symbols from the user-supplied Mach-O at runtime and does not hardcode function offsets tied to a single reference IPA.

### GPU Compatibility Fixes (Tile-Based / Mali)

iOS Metal assumes a coherent CPU/GPU unified memory model; Android Vulkan on ARM Mali (Dimensity) does not. The following fixes make the Metal→Vulkan shim spec-compliant across immediate-mode (Adreno, Xclipse) and tile-based (Mali) GPUs:

- **Coherent `MTLBuffer` allocations**: VMA requires `VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` and `impl->host_coherent` reflects the actual allocation properties. Without it, Mali allocates `HOST_VISIBLE | NON-COHERENT` memory and direct CPU writes of vertex/index/uniform data never reach the GPU.
- **Explicit `HOST_BIT` → `TRANSFER_BIT` barriers** before staging/texture uploads and command-buffer submission, on top of `HOST_WRITE_BIT` in the initial memory barrier.
- **Subpass external dependencies** on render passes with `LOAD_OP_LOAD` attachments, required by tile-based GPUs to order prior tile writes against the next pass's tile load.
- **framebuffer_fetch snapshot**: restores each attachment's tracked `VkImageLayout` instead of assuming `COLOR_ATTACHMENT_OPTIMAL`, and includes `TRANSFER_BIT` in the post-snapshot barrier.
- **A8 format mapping**: `MTLPixelFormatA8Unorm` maps to core `VK_FORMAT_R8_UNORM` with a `(0,0,0,R)` image-view swizzle instead of the non-core `VK_FORMAT_A8_UNORM_KHR` extension format rejected by Mali.
- **Finite sampler `maxLod`** (clamped to 16.0) matching Vulkan requirements instead of Metal's `FLT_MAX` default.
- **GPU-aware adaptive virtual drawable**: high-DPI screens are capped by a vendor-aware pixel budget (1.7M on Mali, 2.4M elsewhere), keeping 720p on 1080p phones while avoiding a blurry upscale on tall tablets.
- **Multi-build symbol coverage**: resolves `_strnlen` and `_os_proc_available_memory` (via `/proc/meminfo`), plus `UIStoryboard` and `UNTimeIntervalNotificationTrigger` ObjC classes; removed a hardcoded `LowLevelOutputDebugString` call that was only valid for the reference IPA.

These compatibility fixes were diagnosed and implemented with **AI assistance**, and were verified on a real **vivo Pad 2 (MediaTek Dimensity 9000 / Mali-G710 MC10, Vulkan 1.1)** as well as on a Qualcomm Adreno phone.

### Diagnostic Build (Opt-In)

`src/metal_vk/mtl_vk_diag.h` / `.cpp` provide compile-time-gated diagnostic tracing for the Metal→Vulkan layer:

- **Debug / RelWithDebInfo builds**: diagnostic tracing is **ON by default** (`OH2_ENABLE_DIAG=ON`).
- **Release builds**: diagnostic tracing is **OFF by default** — tracing code and format strings are removed at compile time, so the shipping APK has zero diagnostic overhead.
- **Troubleshooting a Release build**: pass `-Diag`, e.g. `powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -Release -Diag -BuildOnly`. This writes a separate `build/m5/oh2_android-diag.apk` and never overwrites the Release APK.
- Output goes only to `logcat` (tag `OH2_DIAG`), with a per-category line cap so long sessions are not flooded; no files are written to device storage.

```bash
adb logcat -s OH2_DIAG
```

Categories: `BUFMEM` (actual VMA memory properties), `RENDERPASS`, `TEXTURE`, `A8` (glyph uploads), `SAMPLER`, `BIND`. For example, `BUFMEM ... host_visible=1 host_coherent=0` was the decisive evidence that pinpointed the missing `VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` on Mali; after the fix it reads `host_coherent=1`.

### Optional Chinese UI Build (`-Zh`)

The launcher UI is English by default. To build an APK with a Simplified Chinese UI (independent of the device system language), pass `-Zh`:

```powershell
powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -Release -Zh -BuildOnly
```

Outputs `build/m5/oh2_android-zh-release.apk` (or `oh2_android-zh-diag.apk` when combined with `-Diag`). Translations live in `scripts/m5/l10n_zh.json` and are generated into `L10nTable.java` at build time by `scripts/m5/gen_l10n.py`; default builds contain no translation strings. Game titles and technical identifiers (`.ipa`, `oh2-ios.pak`, `spirv_cache.bin`) are intentionally left unchanged.

---

## Repository Structure

| Path | Description |
|---|---|
| `src/loader/` | Mach-O ARM64 loader, dyld fixups, 805-symbol resolver, variadic trampolines, ARM64 unwind bridge |
| `src/libc_wrapper/` | Darwin ↔ Android Bionic POSIX ABI shims (`errno`, `stat`, `fcntl`, `socket`, `mmap`, `pthread`) |
| `src/runtime/` | Objective-C runtime (`objc_msgSend_arm64.S`), Foundation, UIKit, `CADisplayLink`, GCD & Blocks |
| `src/vk_foundation/` | Standalone Vulkan 1.1 context, swapchain, VMA allocator, 64 MiB staging ring, ASTC upload |
| `src/metal_vk/` | Metal 2.0 → Vulkan 1.1 device, resources, pipelines, command encoders, and `SPVC v1` cache loader |
| `src/platform/` | Android NativeActivity bridges (AAudio mixer, multi-touch input, Choreographer VSync) |
| `src/air2spirv_cpp/` | Native C++17 UE4 PAK v8 reader, AIR 2.0 → SPIR-V 1.3 compiler, and `SPVC v1` binary packer |
| `tools/air2spirv/` | Offline Python reference AIR 2.0 → SPIR-V 1.3 translator & `spirv-val` test suite |
| `android/` | Standalone Arcadian Launcher (`java/`), JNI bridge, NativeActivity entry, manifest & CMake |
| `scripts/` | Portable environment setup (`env.ps1`), APK packager, and milestone gates (`gate_m0.py` .. `gate_m5.ps1`) |
| `docs/` | Architecture plan, ADRs/decisions, chronological progress log, and Mach-O/ObjC/AIR/PAK analysis |
| `third_party/` | Vendored Vulkan Memory Allocator (VMA) & Khronos Vulkan Validation Layer (`arm64-v8a`) |

---

## Prerequisites (Building from Source)

- **OS:** Windows 10/11 (PowerShell 5.1+ / PowerShell 7)
- **Android SDK & NDK:** Android SDK (`platform-tools`, `build-tools` 35/36, `cmake` 3.22.1+) and Android NDK r28+ (`28.2.13676358` recommended)
- **JDK:** JDK 11+ (`javac`, `java` on `PATH` or `JAVA_HOME`)
- **Vulkan SDK:** 1.3/1.4+ (`spirv-val`, `glslc` — required only for offline shader/sandbox gates)
- **Python:** 3.10+

---

## Quick Start (Build from Source)

1. **Clone the repository:**
   ```powershell
   git clone https://github.com/HanVian-06/OH2Recomp.git
   cd OH2Recomp
   ```
   `scripts/env.ps1` automatically detects `ANDROID_HOME` / `%LOCALAPPDATA%\Android\Sdk`, installed NDK/CMake versions, and `VULKAN_SDK`. To override paths locally without modifying tracked files, create `scripts/env.local.ps1` (git-ignored).

2. **Build the Clean Open-Source Release APK (No Game Assets Required):**
   ```powershell
   powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -Release -BuildOnly
   ```
   Outputs the signed, stripped, 16 KiB-aligned asset-free APK at `build/m5/oh2_android-release.apk` (~2.7 MB). Install via:
   ```powershell
   adb install -r build/m5/oh2_android-release.apk
   ```

3. **Developer Verification Gates (optional):**
   ```powershell
   # Gate M0: Verify repository structure & documentation metrics
   python scripts/gate_m0.py

   # Gate M4: Offline Python AIR -> SPIR-V validation (requires local Payload/OH2.app/)
   powershell -ExecutionPolicy Bypass -File scripts/gate_m4.ps1 -Workers 8

   # Gate M5: Debug APK build (with Khronos validation layer when local Payload/OH2.app/ is present)
   powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -BuildOnly
   ```

---

## Documentation

- [docs/PLAN.md](docs/PLAN.md) — Milestone roadmap & acceptance criteria
- [docs/DECISIONS.md](docs/DECISIONS.md) — Architectural decision records (ADRs) & root-cause notes
- [docs/PROGRESS.md](docs/PROGRESS.md) — Chronological engineering progress log
- [docs/BLOCKERS.md](docs/BLOCKERS.md) — Active blocker tracker
- [docs/analysis/macho_binary.md](docs/analysis/macho_binary.md) — Mach-O ARM64 binary & symbol analysis
- [docs/analysis/objc_metadata.md](docs/analysis/objc_metadata.md) — Objective-C classes & selectors
- [docs/analysis/shaders_air.md](docs/analysis/shaders_air.md) — AIR 2.0 bitcode shader archive analysis
- [docs/analysis/pak_textures_audio.md](docs/analysis/pak_textures_audio.md) — UE4 PAK v8, ASTC texture & audio analysis
- [docs/analysis/toolchain_device.md](docs/analysis/toolchain_device.md) — Toolchain & reference device capabilities

---

## Contributing

Contributions, device compatibility reports, and pull requests are welcome! Please read [CONTRIBUTING.md](CONTRIBUTING.md) before submitting changes.

---

## License

Original source code in this repository is licensed under the [MIT License](LICENSE).
Third-party components under `third_party/` remain under their respective licenses.
*Oceanhorn 2: Knights of the Lost Realm* is a trademark of Cornfox & Bros. Ltd.; this project is an independent, non-commercial compatibility runtime research project and is not affiliated with or endorsed by Cornfox & Bros. Ltd. or Apple Inc.

---

## 简体中文版

**OH2Recomp** 是一个开源原生兼容运行环境：包含 ARM64 Mach-O 加载器、**设备端 C++17 Apple AIR 2.0 → SPIR-V 1.3 着色器编译器**、Metal 2.0 → Vulkan 1.1 转换层，以及 Arcadian 风格的 Android 启动器，可让《海之号角 2：失落王国的骑士》（Unreal Engine 4.23）已解密的 iOS ARM64 程序在 Android ARM64 设备上原生运行。

> [!IMPORTANT]
> **法律与资源声明：** 本仓库及其 Release APK **不包含任何受版权保护的游戏文件、二进制、图标、纹理、音频或着色器**。用户需通过启动器内的 **导入 .IPA（IMPORT .IPA）** 自行提供合法取得且已解密的《海之号角 2》iOS `.ipa`（`LC_ENCRYPTION_INFO_64.cryptid == 0`）。

### 终端用户安装（无需电脑）

1. 在 Android ARM64 设备上从 [**GitHub Releases**](https://github.com/HanVian-06/OH2Recomp/releases) 下载安装 **`oh2_android-release.apk`**（约 2.7 MB）：
   - **最低要求：** `arm64-v8a`、Android 10+（API 29+）、6 GB 以上内存、支持硬件 **ASTC LDR** 的 Vulkan 1.1+ GPU。
2. 打开 **Oceanhorn 2** 进入 **Arcadian 启动器**。
3. 点击 **IMPORT .IPA**，选择你自己合法持有且已解密的 `.ipa`。
4. 启动器会自动完成：
   - 从 `.ipa` 流式解压 `OH2` 与 `cookeddata/` 到应用数据目录；
   - 校验 ARM64 Mach-O 文件头（`cryptid == 0`）；
   - 在设备上把该 IPA 内的 AIR 2.0 着色器编译成 Vulkan 1.1 `SPVC v1` 二进制缓存（多线程约 3 秒；参考版 IPA 有 **4,544 个着色器 / 4,482 个独立 MTLB 模块**，其他版本数量不同，例如 4,609 或 4,734）。
5. 点击 **PLAY OCEANHORN 2** 开始游戏！

### 架构总览

```mermaid
flowchart TD
    IPA["用户提供的已解密 .IPA"] --> L["Arcadian 启动器与 SAF 导入 (android/app/java/)"]
    L --> C["设备端 C++17 AIR 2.0 -> SPIR-V 1.3 编译器 (src/air2spirv_cpp/)"]
    C --> H["SPVC v1 二进制着色器缓存 (spirv_cache.bin)"]
    L --> A["已解密的 iOS ARM64 Mach-O 主程序 (OH2)"]
    A --> B["Mach-O 加载器与 dyld 修正 (src/loader/)"]
    B --> RT["Darwin / ObjC / Foundation / UIKit / GCD 桥接 (src/runtime/, src/libc_wrapper/)"]
    RT --> D["Metal 2.0 -> Vulkan 1.1 转换层 (src/metal_vk/)"]
    H --> D
    D --> E["Vulkan 1.1 基础层与 VMA 暂存环 (src/vk_foundation/)"]
    RT --> I["Android 平台桥接：NativeActivity、触控、AAudio、VSync (src/platform/, android/)"]
    E --> J["Android GPU（Vulkan 1.1+ / 原生 ASTC LDR）"]
```

### 核心技术亮点

- **无头 Mach-O ARM64 运行加载器（`src/loader/`）**：解析 `MH_MAGIC_64` 段（`__TEXT`、`__DATA`、`__LINKEDIT`），执行 `LC_DYLD_INFO_ONLY` rebase/bind 修正（参考版 **520,119** 项），解析未定义的 Darwin/ObjC/C++ 符号（参考版 **805** 个，含 Darwin→AAPCS64 可变参数跳板），并从 `__unwind_info` 合成 ARM64 DWARF `.eh_frame` 展开表。
- **Darwin、Objective-C 与 Foundation 运行时（`src/runtime/`、`src/libc_wrapper/`）**：无锁快缓存 ARM64 `objc_msgSend` / `objc_msgSendSuper2` 派发（`objc_msgSend_arm64.S`）、ARC 引用计数与零分配 `NSAutoreleasePool`、Apple Blocks、libdispatch GCD、`NSThread`/`NSRunLoop`/`NSCondition`/`NSData`/`NSString`/`UIKit` 桥接，以及 Darwin→Bionic POSIX 兼容层；为 UE4 的 GameThread / RenderThread / RHIThread / TaskGraph 自动设置大核亲和性与优先级。
- **设备端 C++17 AIR 2.0 → SPIR-V 1.3 着色器编译器（`src/air2spirv_cpp/` 与 `tools/air2spirv/`）**：读取 UE4 PAK v8 着色器归档，约 3 秒在 Android 上编译全部 **4,544 个着色器（4,482 个独立 MTLB 位码模块）**；**4,544 / 4,544（100%）** 通过 `spirv-val --target-env vulkan1.1`，输出与离线 Python 参考编译器逐字节一致；完整支持 Apple 可编程混合 / framebuffer fetch、向量转换、`air.gather_texture_2d`、显式 `Lod`/`Bias`/`ConstOffset` 采样及无冲突的 Vulkan 1.1 `Location 0..15` 阶段 I/O 映射。
- **Metal 2.0 → Vulkan 1.1 转换层（`src/metal_vk/`、`src/vk_foundation/`）**：全系列 Apple `MTLPixelFormatASTC_*` 零拷贝硬件 ASTC LDR/sRGB 直通；`VK_KHR_dynamic_rendering`（含 `VkRenderPass` 回退）、动态 UBO 描述符、跨帧描述符集缓存、分桶 `MTLBuffer` 回收池（4 KiB..1 MiB）、多分辨率/多格式 `fb_fetch` 快照池、缓存附件 `VkImageView`、缓冲纹理按需 GPU 前导 DMA、硬件遮挡查询、持久化 `VkPipelineCache` 与 Android ADPF 性能提示。
- **Android 平台集成（`src/platform/`、`android/`）**：`ANativeActivity` 生命周期、沉浸式全屏、返回键拦截、Home/Recents 状态保持；`AU3DMixerEmbedded` / CoreAudio → **AAudio** 低延迟立体声混音；`AChoreographer` → `CADisplayLink` 硬件 VSync 分频，支持游戏内 30 FPS / 60 FPS 两种模式（适配 60/90/120 Hz 屏幕）以及完整多点触控事件转换。

### 已验证设备与 IPA 版本

| 设备 | SoC / GPU | Vulkan | 已验证 IPA 版本 |
|---|---|---|---|
| Samsung Galaxy A56 (`SM-A566B`) | Exynos 1580 / Xclipse 540 | 1.3 | 参考版（4,544 着色器） |
| 高通 Adreno Android 手机 | Snapdragon / Adreno | 1.1+ | `100.87173.221121`（4,609 着色器） |
| vivo Pad 2（`PA2373` / `DPD2221`） | 联发科天玑 9000 / Mali-G710 MC10 | 1.1 | `100.86574.220622`（4,734 着色器）、`100.87173.221121`（4,609 着色器） |

所有已验证设备均为 `arm64-v8a`、Android 10+（API 29+）并支持硬件 ASTC LDR。其他芯片（Immortalis、较旧 Mali、PowerVR 等）在结构上同样通过标准 Vulkan 1.1 + ASTC LDR 支持，但尚待社区验证。启动器在运行时从用户提供的 Mach-O 解析符号，不硬编码绑定某一参考版 IPA 的函数偏移。

### GPU 兼容性修复（Tile-Based / Mali）

iOS Metal 假设 CPU/GPU 统一内存天然一致，Android Vulkan 在 ARM Mali（天玑）上并非如此。以下修复让 Metal→Vulkan 转换层在立即模式（Adreno、Xclipse）与分块渲染（Mali）GPU 上都符合 Vulkan 规范：

- **`MTLBuffer` 强制一致内存**：VMA 分配要求 `VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`，`impl->host_coherent` 反映实际内存属性。否则 Mali 会分配 `HOST_VISIBLE | NON-COHERENT` 内存，CPU 直接写入顶点/索引/uniform 数据后 GPU 读不到，导致字形错乱、画面异常与剧情崩溃。
- **显式 `HOST_BIT` → `TRANSFER_BIT` 内存屏障**：在暂存/纹理上传与命令缓冲提交前补齐，叠加在初始屏障的 `HOST_WRITE_BIT` 之上。
- **subpass 外部依赖**：对含 `LOAD_OP_LOAD` 附件的 render pass 补齐外部依赖，这是分块 GPU 保证前一次 tile 写入与本次 tile 加载顺序的必要条件。
- **framebuffer_fetch 快照**：恢复每个附件实际记录的 `VkImageLayout`，不再假定为 `COLOR_ATTACHMENT_OPTIMAL`，并在快照后屏障中包含 `TRANSFER_BIT`。
- **A8 格式映射**：`MTLPixelFormatA8Unorm` 映射为核心格式 `VK_FORMAT_R8_UNORM` 加 `(0,0,0,R)` 视图 swizzle，替代 Mali 拒绝的非核心扩展格式 `VK_FORMAT_A8_UNORM_KHR`。
- **有限采样器 `maxLod`**：按 Vulkan 要求限幅到 16.0，替代 Metal 默认的 `FLT_MAX`。
- **GPU 感知的自适应虚拟画布**：按厂商像素预算限制高分辨率屏幕（Mali 1.7M、其他 2.4M），在 1080p 手机上保持 720p，同时避免高屏平板过度模糊放大。
- **多版本 IPA 符号覆盖**：补齐 `_strnlen` 与 `_os_proc_available_memory`（通过 `/proc/meminfo` 实现），以及 `UIStoryboard`、`UNTimeIntervalNotificationTrigger` 两个 ObjC 类；移除仅在参考版 IPA 有效的硬编码 `LowLevelOutputDebugString` 调用。

上述兼容性修复由 **AI 辅助定位与实现**，并在真实的 **vivo Pad 2（联发科天玑 9000 / Mali-G710 MC10，Vulkan 1.1）** 及高通 Adreno 手机上完成实测验证。

### 可选诊断构建（默认跳过正式包）

`src/metal_vk/mtl_vk_diag.h` / `.cpp` 提供编译期可控的 Metal→Vulkan 诊断日志：

- **Debug / RelWithDebInfo 构建**：诊断**默认开启**（`OH2_ENABLE_DIAG=ON`），名副其实地用于调试。
- **Release 构建**：诊断**默认关闭**，诊断代码与格式串在编译期整段裁掉，正式包零额外开销。
- **排查正式包问题时**：加 `-Diag`，例如 `powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -Release -Diag -BuildOnly`，会单独生成 `build/m5/oh2_android-diag.apk`，不会覆盖正式包。
- 日志只输出到 `logcat`（标签 `OH2_DIAG`），每类有条数上限避免刷屏，不向设备存储写文件。

```bash
adb logcat -s OH2_DIAG
```

日志分类：`BUFMEM`（VMA 实际内存属性）、`RENDERPASS`、`TEXTURE`、`A8`（字形上传）、`SAMPLER`、`BIND`。本次案例中 `BUFMEM ... host_visible=1 host_coherent=0` 正是锁定 Mali 缺少 `VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` 的决定性证据，修复后该行变为 `host_coherent=1`。

### 可选中文界面构建（`-Zh`）

启动器界面默认为英文。如需与设备系统语言无关的简体中文界面包，加 `-Zh`：

```powershell
powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -Release -Zh -BuildOnly
```

输出 `build/m5/oh2_android-zh-release.apk`（与 `-Diag` 同时使用时为 `oh2_android-zh-diag.apk`）。译文保存在 `scripts/m5/l10n_zh.json`，由 `scripts/m5/gen_l10n.py` 在构建时生成 `L10nTable.java`；默认英文包不含任何翻译字符串。游戏标题与技术标识（`.ipa`、`oh2-ios.pak`、`spirv_cache.bin`）有意保持原文不变。

### 目录结构

| 路径 | 说明 |
|---|---|
| `src/loader/` | Mach-O ARM64 加载器、dyld 修正、805 符号解析、可变参数跳板、ARM64 展开桥接 |
| `src/libc_wrapper/` | Darwin ↔ Android Bionic POSIX ABI 兼容层（`errno`、`stat`、`fcntl`、`socket`、`mmap`、`pthread`） |
| `src/runtime/` | Objective-C 运行时（`objc_msgSend_arm64.S`）、Foundation、UIKit、`CADisplayLink`、GCD 与 Blocks |
| `src/vk_foundation/` | 独立 Vulkan 1.1 上下文、交换链、VMA 分配器、64 MiB 暂存环、ASTC 上传 |
| `src/metal_vk/` | Metal 2.0 → Vulkan 1.1 设备、资源、管线、命令编码器与 `SPVC v1` 缓存加载 |
| `src/platform/` | Android NativeActivity 桥接（AAudio 混音、多点触控、Choreographer VSync） |
| `src/air2spirv_cpp/` | 原生 C++17 UE4 PAK v8 读取、AIR 2.0 → SPIR-V 1.3 编译器、`SPVC v1` 打包器 |
| `tools/air2spirv/` | 离线 Python 参考 AIR 2.0 → SPIR-V 1.3 翻译器与 `spirv-val` 测试集 |
| `android/` | 独立 Arcadian 启动器（`java/`）、JNI 桥接、NativeActivity 入口、清单与 CMake |
| `scripts/` | 环境脚本（`env.ps1`）、APK 打包器、里程碑门禁（`gate_m0.py` .. `gate_m5.ps1`） |
| `docs/` | 架构计划、决策记录、进度日志及 Mach-O/ObjC/AIR/PAK 分析 |
| `third_party/` | 内置 Vulkan Memory Allocator（VMA）与 Khronos Vulkan 验证层（`arm64-v8a`） |

### 从源码构建的环境要求

- **操作系统：** Windows 10/11（PowerShell 5.1+ / PowerShell 7）
- **Android SDK 与 NDK：** SDK（`platform-tools`、`build-tools` 35/36、`cmake` 3.22.1+）与 NDK r28+（推荐 `28.2.13676358`）
- **JDK：** JDK 11+（`javac`、`java` 在 `PATH` 或 `JAVA_HOME`）
- **Vulkan SDK：** 1.3/1.4+（`spirv-val`、`glslc`，仅离线着色器/沙盒门禁需要）
- **Python：** 3.10+

### 快速开始（从源码构建）

1. **克隆仓库：**
   ```powershell
   git clone https://github.com/HanVian-06/OH2Recomp.git
   cd OH2Recomp
   ```
   `scripts/env.ps1` 会自动检测 `ANDROID_HOME` / `%LOCALAPPDATA%\Android\Sdk`、已安装的 NDK/CMake 与 `VULKAN_SDK`。如需覆盖路径而不改动已跟踪文件，可创建 `scripts/env.local.ps1`（已 git 忽略）。

2. **构建不含游戏资源的开源 Release APK：**
   ```powershell
   powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -Release -BuildOnly
   ```
   输出签名、去符号、16 KiB 对齐的无游戏资源 APK：`build/m5/oh2_android-release.apk`（约 2.7 MB）。安装命令：
   ```powershell
   adb install -r build/m5/oh2_android-release.apk
   ```

3. **开发者验证门禁（可选）：**
   ```powershell
   # M0：仓库结构与文档指标检查
   python scripts/gate_m0.py

   # M4：离线 Python AIR -> SPIR-V 验证（需本地 Payload/OH2.app/）
   powershell -ExecutionPolicy Bypass -File scripts/gate_m4.ps1 -Workers 8

   # M5：调试 APK 构建（存在本地 Payload/OH2.app/ 时附带 Khronos 验证层）
   powershell -ExecutionPolicy Bypass -File scripts/gate_m5.ps1 -BuildOnly
   ```

### 文档

- [docs/PLAN.md](docs/PLAN.md) — 里程碑规划与验收标准
- [docs/DECISIONS.md](docs/DECISIONS.md) — 架构决策记录（ADR）与根因分析
- [docs/PROGRESS.md](docs/PROGRESS.md) — 按时间顺序的工程进展日志
- [docs/BLOCKERS.md](docs/BLOCKERS.md) — 当前阻塞项跟踪
- [docs/analysis/macho_binary.md](docs/analysis/macho_binary.md) — Mach-O ARM64 二进制与符号分析
- [docs/analysis/objc_metadata.md](docs/analysis/objc_metadata.md) — Objective-C 类与选择器
- [docs/analysis/shaders_air.md](docs/analysis/shaders_air.md) — AIR 2.0 位码着色器归档分析
- [docs/analysis/pak_textures_audio.md](docs/analysis/pak_textures_audio.md) — UE4 PAK v8、ASTC 纹理与音频分析
- [docs/analysis/toolchain_device.md](docs/analysis/toolchain_device.md) — 工具链与参考设备能力

### 参与贡献

欢迎贡献代码、设备兼容性报告与 Pull Request，提交前请阅读 [CONTRIBUTING.md](CONTRIBUTING.md)。

### 许可协议

本仓库原始源码以 [MIT 许可证](LICENSE) 发布，`third_party/` 下的第三方组件沿用各自许可。*Oceanhorn 2: Knights of the Lost Realm* 是 Cornfox & Bros. Ltd. 的商标；本项目为独立、非商业的兼容运行研究项目，与 Cornfox & Bros. Ltd. 及 Apple Inc. 无隶属或背书关系。
