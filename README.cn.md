# Bridge32

[English README](README.md) | [完整更改列表 (CHANGELOG)](CHANGELOG.md)

> **安装包名（Application ID）：** `com.bridge32.launcher`
>
> **上游来源声明：** 本项目 Fork 并修改自 [ZailoxTT/ZettaBridge: Run 32-bit Android apps on 64-bit-only ARM phones: source-available ARM32 -> ARM64 native code translator and app launcher](https://github.com/ZailoxTT/ZettaBridge)。

一个无需 Root 权限、面向仅支持 64 位（ARM64-only）Android 设备的用户态 ARM32 到 ARM64 原生指令转译运行时与启动器，用于在现代 64 位手机上运行旧版 32 位 Android 应用与游戏。

> [!WARNING]
> 本分支中所有脱离原始上游项目（`ZailoxTT/ZettaBridge`）的代码修改与文档均来自 **Gemini 4**、**DeepSeek V4 Flash 1017**、**GLM 5.3 Flash**，不保证代码可用性、稳定性及文档准确性，请自行鉴别、测试并承担使用风险与责任。

---

## 相对上游的主要变更概览

相较于原始上游代码（`ZailoxTT/ZettaBridge`），本分支进行了部分修改。按模块与补丁整理的完整变更记录请查看 [CHANGELOG.md](CHANGELOG.md)。

- **Dynarmic ARM64 JIT 与共享代码缓存（`dynarmic-0003` – `0030`）**
  - 实现多线程安全的 128 MiB **共享代码缓存（SharedCodeCache）**，配合无锁异步信号安全的 fastmem 缺页二分查找、Safepoint 安全点清缓存、epoch 校验快分发回填以及缩减后的 `cache_mutex` / `IC IVAU` 开销。
  - 跨基本块寄存器常驻扩展至 **14/15 个 ARM32 通用寄存器**（`r0..r11, sp, lr`）与 **4 个完整 128 位 VFP/NEON 向量寄存器**（`Q0..Q3` / `D0..D7` / `S0..S15` 常驻于 `V24..V27`），配合确定性 LRU 寄存器分配、32 槽 RSB（`RSBCount = 32`）以及每站内联 `FastDispatch` + `FastDispatchMiss` 直跳。
  - 默认启用全局监控下的**安全块内 `LDAXR`/`STLXR` 无锁快速路径**（同时保留 `Unsafe_IgnoreGlobalMonitor` 全无锁模式）与 `DMB`/`DSB ISH` 内存屏障。
  - 大规模 ARM64 代码生成优化：ARM / 标量 VFP `VMOV`（`FCSEL`）/ Thumb-16 / Thumb-32 `IT`/`ITE` 条件指令内联、宿主 `NZCV` 与进位标志复用（含 `VCMP -> FPSCR -> CPSR -> B.cc` 零停顿直连）、有符号/无符号 `LDUR`/`STUR`/`LDP`/`STP` fastmem 折叠（含 `PUSH`/`STMDB`/`VPUSH` 首对基址配对）、`Xscratch1` 基址缓存、原生 `RBIT`/`REV16`、NEON `VLD1`/`VST1` 64 位向量化、`BSL`/`BIT`/`BIF`、整数 `MLA`/`MLS`、标量索引 `FMUL`/`MUL .S[idx]`、`FMLS` 以及常量池 `VLDR`/`LDRD` 折叠。
- **图形桥接（`OpenGL ES 1.1 / 2.0 / 3.0` 与 `EGL`）**
  - 新增完整的 **OpenGL ES 1.1 固定管线** 支持（`libGLESv1_CM.so`，145 个导出函数）及 Guest 侧状态缓存。
  - 新增零内存屏障、按线程隔离的 GLES 2.0/3.0 状态缓存与 16,384-word（64 KiB）命令批处理（`libGLESv2_cache.c`）：4 KiB 2 次幂 `GlTlsSlot` 元数据、延迟 `glActiveTexture` 发射、按资源类型拆分的删除失效 epoch、64 槽 `glUniform4fv`/`glUniform4f` 去重缓存、`ZB_FAST_MEMCPY_INDEX` 大负载加速与 OES/EXT/QCOM/APPLE/NV 扩展覆盖（host-call 索引 595–713）。
  - 多上下文 / EGL share-group 隔离的 `glMapBufferRange` 影子缓冲镜像（4 MiB 2 次幂池、极简 `shadow_only && flush_explicit` 回收）、懒加载 CPU EBO 影子、`flush_batch_impl` 单次上下文解析与标量 `vao0_ebo`、未实现 EGL 入口无害兜底桩以及精确计入 `"glBatchFlush"` 的 `FrameProbe` 帧耗时统计。
- **音频桥接（`OpenSL ES`）**
  - 新增 ARM32 `libOpenSLES.so` 桩库（含 `SL_IID_*` 导出）、`HostOpenSl` / `AndroidOpenSlBackend` 及 `Enqueue`/`GetState` JIT 内联快速路径。
  - 新增**宿主机解耦播放管线（`HostOpenSl::DecoupledStream`）**：128 KiB 无锁 SPSC PCM 环形缓冲、独立高优先级异步 `zb-audio-pump` 线程与预借 `Carrier`、硬件节拍平滑自适应抗抖动垫层（默认 `96 ms` → 卡顿时最高平滑扩至 `220 ms`）、极端欠载 3 ms 线性防爆音微淡入/淡出、底层硬件队列保底 `≥6` 块且保留 Android FastTrack 实时调度、音频线程阶梯 `setpriority`（`-19 -> -8`，含 `SCHED_FIFO` `EPERM` 自动降级）与慢音频回调期非阻塞 ADPF 提频。
- **核心运行时、系统调用与宿主加速**
  - 引入 JIT 内联快速系统调用（`clock_gettime`、`gettid`、`futex` 唤醒与非阻塞 `-EAGAIN`、缓存 `read`/`pread64`、`prctl(PR_SET_VMA)`、非执行私有 `madvise`）、用户态 APK/OBB I/O 缓存、宿主原生加速 `libc`（`zbcompat.c`）、零 SVC 的 ARMv8 单指令 `libm` 封装（`floor`/`ceil`/`trunc`/`round`/`rint`/`nearbyint`/`sqrt`/`fabs` `f32`/`f64`）、宿主 `libm`（`host_math`）与 `libz`（`host_zlib`，含 `RTLD_LOCAL` 安全的 `crc32`/`adler32`），以及完整的 `libjnigraphics.so`（`AndroidBitmap_*`）宿主桥接（支持 ARM64 TBI/Scudo 标签指针安全的可写范围校验）。
  - 新增 O(1) `GuestMemory::find_free()`、双向 64 KiB `PROT_NONE` fastmem 保护页、Android ADPF 性能调度提示、ThinLTO 与 `-moutline-atomics`、16 KiB ELF 对齐，以及 `ZB_DISABLE_TELEMETRY=ON` 零诊断开销 Release 构建（跳过 JIT 退出期诊断寄存器发布）。
  - 增强 ELF 加载器（兼容加壳/伪造 `e_phentsize`、重叠 `PT_LOAD` 修复与导入前符号预检）以及卡死看门狗与运行报告。
- **启动器、兼容性增强与设备端独立 APK 导出**
  - 新增设备端 **独立 ARM64 APK 导出器（Standalone APK Exporter）**，支持在手机端直接将 32 位 Guest APK、多 OBB 扩展包与 ARM64 运行时封装并签名（基于 `apksig`）为可独立安装的 64 位 APK。
  - 新增 XAPK 与 OBB 导入支持、Android API 26–35 兼容修复、单应用独立开关（`Fast FP`、`Unity MT`、`Hide ads`、`Precise faults`、`GL diagnostics`、自定义 `Application` 覆盖）、进程内插件 `ContentProvider` 解析（拦截 `IActivityManager.getContentProvider*` 与 `PackageManager.resolveContentProvider`）、Android 10+ `TelephonyManager` 设备标识符降级（`GuestDeviceIdCompat`）、API 30+ `MANAGE_EXTERNAL_STORAGE` 映射旧版存储权限、`PlayLicensingShim` 以及老旧 Android 界面/菜单/通知兼容层。

---

## 目录结构

| 目录 | 说明 |
| --- | --- |
| `core/` | ARM64 原生转译核心（`libzbridge.so`）、系统调用/信号处理、ELF 加载器、fastmem、JNI、EGL/GLES 1–3、OpenSL ES 与 Android NDK 桥接 |
| `guest/` | ARM32 Guest 侧桩库与辅助二进制（`libzbjni.so`、`libzbcompat.so`、`libEGL.so`、`libGLESv1_CM.so`、`libGLESv2.so`、`libOpenSLES.so`、`libandroid.so`、`libjnigraphics.so`、`zbhost`） |
| `android/launcher/` | Android 启动器（纯 Java、无 AndroidX）、Guest 插件运行容器、兼容层与设备端独立 APK 导出器 |
| `cli/` | 命令行运行器与修复工具（`zbrun`、`zbfix`） |
| `third_party/` | Khronos 注册表、`dynarmic` 子模块与本地补丁集合（`third_party/patches/dynarmic-0001..0030`），详见 [third_party/README.md](third_party/README.md) |
| `tools/` | 桥接代码生成脚本、Guest/Release 构建脚本、Bundle 校验工具与平台导出检查脚本 |
| `tests/` | 宿主机 C++ 单元/集成测试（`tests/host/`）与启动器契约测试（`tests/launcher/`） |

---

## 构建说明

### 环境依赖

- **Android NDK r29**（或兼容 ARMv8-A / ARM64 的 Clang 工具链）
- **CMake >= 3.22** 与 **Ninja**
- **JDK 17** 与 **Android SDK**（`compileSdk 35`，`minSdk 26`）
- **Python 3**（用于代码生成与构建产物校验）
- 放置于 `sysroot/` 下的 **ARM32 Android sysroot**（包含 `linker`、`libc.so`、`libm.so`、`libdl.so`、`liblog.so`、`libc++.so`、`libz.so` 等）
- 放置于 `build/boost-headers/boost/` 下的 **Boost 头文件**（Dynarmic 编译所需）

### 1. 构建 ARM32 Guest 侧产物

```sh
./tools/build_guest.sh
```

### 2. 构建 ARM64 核心库与启动器 Bundle

**诊断 / Debug Bundle**（输出到 `build/launcher`，保留运行报告、卡死看门狗、GL 与帧耗时诊断）：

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

**无诊断开销 Release Bundle**（输出到 `build/launcher-release`，启用 `-DZB_DISABLE_TELEMETRY=ON` 与 ThinLTO）：

```sh
./tools/build_release_core.sh
```

### 3. 构建启动器 APK

```sh
cd android/launcher
./gradlew assembleLauncherDebug     # 使用 build/launcher
./gradlew assembleLauncherRelease   # 使用 build/launcher-release
```

### 4. 运行测试

```sh
# 宿主机单元与集成测试（Linux/macOS/WSL）
cmake -S . -B build/host -G Ninja -DBoost_INCLUDE_DIR="$PWD/build/boost-headers"
ninja -C build/host
ctest --test-dir build/host --output-on-failure

# 启动器离线契约测试
./tests/launcher/run_tests.sh
```

### 运行时与构建调优环境变量

| 环境变量 | 默认值 | 说明 |
| --- | --- | --- |
| `ZB_AUDIO_BUFFER_MS` | `96`（范围 `32..240`） | OpenSL 解耦环形缓冲基线抗抖动垫层（ms），遇 guest 尖峰时自适应扩至最高 `220 ms` |
| `ZB_AUDIO_DIRECT` | `0` | 设为 `1` 可关闭宿主机解耦缓冲，回退为在 Android RT 音频线程直接回调 guest（用于 A/B 对比） |
| `ZB_LOCKFREE_EXCLUSIVE` | `0` | 设为 `1` 对跨块 `LDREX`/`STREX` 启用 `Unsafe_IgnoreGlobalMonitor`（块内原子 RMW 默认已走安全无锁快路径） |
| `ZB_EMBED_STANDALONE_CORE` | `0` | `tools/make_launcher_bundle.sh` 构建期开关，控制是否内嵌预构建独立导出核心 |

---

## 致谢

- 该项目原始 Fork：[ZailoxTT/ZettaBridge: Run 32-bit Android apps on 64-bit-only ARM phones: source-available ARM32 -> ARM64 native code translator and app launcher](https://github.com/zailoxtt/zettabridge)，感谢原作者 [ZailoxTT](https://github.com/ZailoxTT) 从零打造了这套出色的 ARM32→ARM64 用户态转译器、桥接运行时与启动器基础架构，本分支的所有修改均建立在原始项目的扎实工作之上。
- [@kxiserino](https://github.com/kxiserino)，其 `fix/unity-startup` 分支与技术文章在真机上完整梳理了 Unity 启动链路：缺失的传感器 ABI、IL2CPP 路径映射、Boehm 垃圾回收器的 stop-the-world 握手以及 Adreno 驱动暴露的扩展列表。原始项目的工作系独立实现，但这些发现大幅缩短了开发周期，且该分支同样审慎地列出了其局限与成果。
- [@zzahkaboom24](https://github.com/zzahkaboom24)，原始项目在 Boosty 上的首位支持者。
- 其他所有在早期几周为仓库点 Star 或在 Boosty 上给予支持的朋友。这类项目往往要经历漫长的黑屏调试期，知道有人在等待它，本身就是莫大的鼓励。

## 许可证

ZettaBridge 是源码可用（source-available）而非开源（open source）项目。两份许可证同时累计适用（见 [LICENSE](https://github.com/ZailoxTT/ZettaBridge/blob/main/LICENSE)）：PolyForm Noncommercial 1.0.0 与 PolyForm Perimeter 1.0.1。你可以出于非商业目的阅读、修改和分享它。两份协议共同禁止的行为包括：借此盈利，以及向他人提供竞争性产品——即便该竞争性产品免费提供也同样受限。

任何形式的商业用途——包括出售、集成进商业产品发布、预装到设备 ROM 中——均需另行向作者申请商业许可（可按需联系获取）。

代码贡献需签署版权转让协议；详见 [CONTRIBUTING.md](https://github.com/ZailoxTT/ZettaBridge/blob/main/CONTRIBUTING.md)。

第三方代码保留其各自的许可证；详见 [third_party/README.md](third_party/README.md)。Dynarmic 采用 0BSD 协议，Khronos 注册表文件采用 Apache-2.0 协议。运行时使用的 AOSP 系统库采用 Apache-2.0 协议，不属于本仓库内容。
