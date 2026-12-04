# Bridge32

[中文文档](README.cn.md) | [Changelog / 更改列表](CHANGELOG.md)

> **Package ID:** `com.bridge32.launcher`
>
> **Upstream Attribution:** This project is forked from and built upon [ZailoxTT/ZettaBridge: Run 32-bit Android apps on 64-bit-only ARM phones: source-available ARM32 -> ARM64 native code translator and app launcher](https://github.com/ZailoxTT/ZettaBridge).

An ARM32-to-ARM64 userspace native code translator, runtime bridge, and Android launcher for running legacy 32-bit Android apps and games on 64-bit-only ARMv8/ARMv9 Android devices — no root required.

> [!WARNING]
> All modifications and documentation in this fork beyond the original upstream project (`ZailoxTT/ZettaBridge`) come from **Gemini 4**, **DeepSeek V4 Flash 1017**, and **GLM 5.3 Flash**. Neither usability/stability nor documentation accuracy is guaranteed — please evaluate, verify, and use at your own discretion and responsibility.

---

## Highlights Over Upstream

Compared with the original upstream codebase (`ZailoxTT/ZettaBridge`), this fork makes some modifications. See [CHANGELOG.md](CHANGELOG.md) for the complete file-level and feature-level list.

- **Dynarmic ARM64 JIT & Shared Code Cache (`dynarmic-0003` – `0030`)**
  - Thread-safe 128 MiB shared code cache across concurrent guest threads with lock-free async-signal-safe fastmem fault lookup, safepoint `ClearCache`, epoch-guarded fast-dispatch refills, and reduced `cache_mutex` / `IC IVAU` contention.
  - Cross-block register pinning for 14/15 ARM32 GPRs (`r0..r11, sp, lr`) and 4 full 128-bit VFP/NEON quad registers (`Q0..Q3` / `D0..D7` / `S0..S15` in `V24..V27`), deterministic LRU allocation, 32-entry RSB (`RSBCount = 32`), and per-site inline `FastDispatch` + `FastDispatchMiss`.
  - Safe fast-path intra-block `LDAXR`/`STLXR` exclusive RMW even with global monitor enabled (plus full lock-free mode under `Unsafe_IgnoreGlobalMonitor`) and `DMB`/`DSB ISH` inner-shareable barriers.
  - Extensive ARM64 codegen optimizations: ARM / scalar VFP `VMOV` (`FCSEL`) / Thumb-16 / Thumb-32 `IT`/`ITE` conditional inlining, host `NZCV` & carry-flag reuse (including zero-stall `VCMP -> FPSCR -> CPSR -> B.cc`), signed & unsigned `LDUR`/`STUR`/`LDP`/`STP` fastmem folding (including `PUSH`/`STMDB`/`VPUSH` base pairing), `Xscratch1` base-pointer caching, native `RBIT`/`REV16`, NEON `VLD1`/`VST1` 64-bit vectorization, `BSL`/`BIT`/`BIF`, integer `MLA`/`MLS`, indexed `FMUL`/`MUL .S[idx]`, `FMLS`, and `ConstantPropagation`-before-`A32ConstantMemoryReads` literal-pool folding.
- **Graphics (`OpenGL ES 1.1 / 2.0 / 3.0` & `EGL`)**
  - Full OpenGL ES 1.1 fixed-function pipeline (`libGLESv1_CM.so`, 145 exports) with guest state caching.
  - Zero-barrier per-thread GLES 2.0/3.0 state cache and 16,384-word (64 KiB) command batching (`libGLESv2_cache.c`) with 4 KiB power-of-two `GlTlsSlot` metadata, lazy `glActiveTexture` emission, split per-resource delete epochs, 64-slot `glUniform4fv`/`glUniform4f` dedup cache, `ZB_FAST_MEMCPY_INDEX` large copies, and OES/EXT/QCOM/APPLE/NV extension coverage (host-call indices 595–713).
  - Multi-context share-group-isolated `glMapBufferRange` shadow-buffer mirroring (4 MiB power-of-two pool, ultra-light `shadow_only && flush_explicit` unmap), lazy CPU EBO shadowing, hoisted `GlContextState` + scalar `vao0_ebo` in `flush_batch_impl`, harmless unimplemented EGL stubs, and accurate `"glBatchFlush"` `FrameProbe` accounting.
- **Audio (`OpenSL ES`)**
  - Full ARM32 `libOpenSLES.so` bridge (`HostOpenSl` / `AndroidOpenSlBackend`) with `SL_IID_*` exports and in-JIT fast-host-call dispatch for `Enqueue`/`GetState`.
  - Decoupled host-side playback pipeline (`HostOpenSl::DecoupledStream`): 128 KiB lock-free SPSC PCM ring buffer, dedicated high-priority `zb-audio-pump` thread with pre-borrowed `Carrier` and paced adaptive jitter cushion (default `96 ms` → up to `220 ms` on guest stalls), 3 ms linear anti-click fade-in/fade-out on extreme underruns, `>= 6` hardware buffer floor preserving Android FastTrack RT scheduling, stepped audio `setpriority` (`-19 -> -8`, including `SCHED_FIFO` `EPERM` fallback), and non-blocking ADPF CPU boost during slow audio callbacks.
- **Core Runtime, Syscalls & Host Acceleration**
  - In-JIT fast SVC paths (`clock_gettime`, `gettid`, `futex`, cached `read`/`pread64`, `prctl(PR_SET_VMA)`, non-exec `madvise`), user-space APK/OBB I/O cache, host-accelerated `libc` (`zbcompat.c`), zero-SVC ARMv8 single-instruction `libm` wrappers (`floor`/`ceil`/`trunc`/`round`/`rint`/`nearbyint`/`sqrt`/`fabs` `f32`/`f64`), host `libm` (`host_math`) & `libz` (`host_zlib`, including `RTLD_LOCAL`-safe `crc32`/`adler32`), full `libjnigraphics.so` (`AndroidBitmap_*`) host bridge with ARM64 TBI/Scudo pointer-tag-safe writable range checks, O(1) `GuestMemory::find_free()`, 64 KiB bidirectional fastmem `PROT_NONE` guards, Android ADPF performance hints, ThinLTO + `-moutline-atomics`, 16 KiB ELF alignment, and telemetry-free `ZB_DISABLE_TELEMETRY=ON` release builds.
  - Loader fixups for packed/spoofed ELFs, overlapping `PT_LOAD` segments, import-time symbol precheck, and improved hang watchdog / runtime reporting.
- **Launcher, Compatibility & Standalone APK Exporter**
  - On-device **Standalone ARM64 APK Exporter** (repackages a 32-bit guest APK + multi-OBB assets + ARM64 runtime into a self-contained installable APK signed with `apksig`).
  - XAPK & OBB import, API 26–35 compatibility, per-plugin runtime toggles (`Fast FP`, `Unity MT`, `Hide ads`, `Precise faults`, `GL diagnostics`, custom `Application` override), in-process plugin `ContentProvider` resolution (`IActivityManager.getContentProvider*` & `PackageManager.resolveContentProvider`), Android 10+ `TelephonyManager` device-ID fallback (`GuestDeviceIdCompat`), API 30+ `MANAGE_EXTERNAL_STORAGE` legacy storage permission bridging, `PlayLicensingShim`, and legacy Android UI/menu/notification compatibility shims.

---

## Repository Layout

| Path | Description |
| --- | --- |
| `core/` | ARM64 native translator core (`libzbridge.so`), syscall/signal runtime, ELF loader, fastmem, JNI, EGL/GLES 1–3, OpenSL ES, and Android NDK bridges |
| `guest/` | ARM32 guest runtime stubs (`libzbjni.so`, `libzbcompat.so`, `libEGL.so`, `libGLESv1_CM.so`, `libGLESv2.so`, `libOpenSLES.so`, `libandroid.so`, `libjnigraphics.so`, `zbhost`) |
| `android/launcher/` | Android launcher app (plain Java, no AndroidX), guest plugin sandbox, compatibility shims, and on-device standalone APK exporter |
| `cli/` | Command-line runners and utilities (`zbrun`, `zbfix`) |
| `third_party/` | Bundled Khronos registries, `dynarmic` submodule, and local patches (`third_party/patches/dynarmic-0001..0030`) — see [third_party/README.md](third_party/README.md) |
| `tools/` | Code generators, guest/release build scripts, bundle verifier, and platform export checkers |
| `tests/` | Host C++ unit/integration tests (`tests/host/`) and launcher contract tests (`tests/launcher/`) |

---

## Building

### Prerequisites

- **Android NDK r29** (or compatible Clang toolchain supporting ARMv8-A / ARM64)
- **CMake >= 3.22** & **Ninja**
- **JDK 17** & **Android SDK** (`compileSdk 35`, `minSdk 26`)
- **Python 3** (for code generation and bundle verification scripts)
- **ARM32 Android sysroot** placed under `sysroot/` (Bionic `linker`, `libc.so`, `libm.so`, `libdl.so`, `liblog.so`, `libc++.so`, `libz.so`, etc.)
- **Boost headers** under `build/boost-headers/boost/` (required by Dynarmic)

### 1. Build Guest ARM32 Artifacts

```sh
./tools/build_guest.sh
```

### 2. Build ARM64 Core & Launcher Bundle

**Diagnostic / Debug bundle** (`build/android-arm64` -> `build/launcher`, keeps runtime report, hang watchdog, and GL/frame diagnostics):

```sh
cmake -S . -B build/android-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 \
  -DCMAKE_BUILD_TYPE=Release \
  -DZB_BUILD_TESTS=OFF \
  -DBoost_INCLUDE_DIR="$PWD/build/boost-headers"
ninja -C build/android-arm64 zbridge zbproxy
./tools/make_launcher_bundle.sh
```

**Telemetry-free Release bundle** (`build/android-arm64-release` -> `build/launcher-release`, compiles with `-DZB_DISABLE_TELEMETRY=ON` and ThinLTO):

```sh
./tools/build_release_core.sh
```

### 3. Build the Launcher APK

```sh
cd android/launcher
./gradlew assembleLauncherDebug     # consumes build/launcher
./gradlew assembleLauncherRelease   # consumes build/launcher-release
```

### 4. Run Tests

```sh
# Host unit & integration tests (Linux/macOS/WSL host build)
cmake -S . -B build/host -G Ninja -DBoost_INCLUDE_DIR="$PWD/build/boost-headers"
ninja -C build/host
ctest --test-dir build/host --output-on-failure

# Off-device launcher contract tests
./tests/launcher/run_tests.sh
```

### Runtime & Build Tuning Environment Variables

| Variable | Default | Purpose |
| --- | --- | --- |
| `ZB_AUDIO_BUFFER_MS` | `96` (`32..240`) | Base host PCM ring-buffer jitter cushion (ms) for decoupled OpenSL playback (adapts up to `220 ms` on guest spikes) |
| `ZB_AUDIO_DIRECT` | `0` | Set to `1` to bypass decoupled host audio buffering and invoke guest OpenSL callbacks directly on Android's RT thread |
| `ZB_LOCKFREE_EXCLUSIVE` | `0` | Set to `1` to enable `Unsafe_IgnoreGlobalMonitor` across cross-block `LDREX`/`STREX` (intra-block RMWs already use a safe lock-free fast path by default) |
| `ZB_EMBED_STANDALONE_CORE` | `0` | Build-time flag for `tools/make_launcher_bundle.sh` to embed prebuilt standalone exporter runtime assets |

---

## Thanks

- Original upstream fork: [ZailoxTT/ZettaBridge: Run 32-bit Android apps on 64-bit-only ARM phones: source-available ARM32 -> ARM64 native code translator and app launcher](https://github.com/zailoxtt/zettabridge) — sincere thanks to [ZailoxTT](https://github.com/ZailoxTT) for building this remarkable ARM32-to-ARM64 userspace translator, runtime bridge, and launcher foundation from the ground up; all work in this fork builds upon the original project.
- [@kxiserino](https://github.com/kxiserino), whose fix/unity-startup branch and its write-up mapped the Unity startup chain on real hardware: the missing sensor ABI, the IL2CPP path mapping, the Boehm collector's stop-the-world handshake and the extension list an Adreno driver advertises. The work here is independent, but the findings shortened it considerably, and the branch named its limits as carefully as its results.
- [@zzahkaboom24](https://github.com/zzahkaboom24), the project's first supporter on Boosty.
- Everyone else who starred the repository or supported it on Boosty in its first weeks. A project like this one is a long stretch of black screens; knowing someone is waiting for it helps.

## License

ZettaBridge is source-available, not open source. Two licences apply cumulatively (see [LICENSE](https://github.com/ZailoxTT/ZettaBridge/blob/main/LICENSE)): PolyForm Noncommercial 1.0.0 and PolyForm Perimeter 1.0.1. Read it, change it, share it for noncommercial purposes. What both together forbid: making money from it, and providing others a competing product - a competing product counts even when it is free.

Commercial use of any kind - selling it, shipping it inside a product, preinstalling it in a device ROM - needs a separate licence from the author, which is available on request.

Contributions are accepted with a copyright assignment; see [CONTRIBUTING.md](https://github.com/ZailoxTT/ZettaBridge/blob/main/CONTRIBUTING.md).

Third-party code keeps its own licence; see [third_party/README.md](third_party/README.md). Dynarmic is 0BSD and the Khronos registry files are Apache-2.0. AOSP system libraries used at run time are Apache-2.0 and are not part of this repository.
