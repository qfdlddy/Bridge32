# Changelog / 更改列表

> **Project Name / 项目名称:** `Bridge32`（`com.bridge32.launcher`）
>
> **Base / 上游基线:** [ZailoxTT/ZettaBridge: Run 32-bit Android apps on 64-bit-only ARM phones: source-available ARM32 -> ARM64 native code translator and app launcher](https://github.com/ZailoxTT/ZettaBridge)

This document lists all modifications in this fork relative to the original upstream `ZettaBridge` codebase.
本文档记录本分支相较于原始上游 `ZettaBridge` 代码的全部主要改动。

---

## 1. Dynarmic ARM32 -> ARM64 JIT & Shared Code Cache / JIT 与共享代码缓存

All patches live under `third_party/patches/` (`dynarmic-0003` through `dynarmic-0030`) and are applied to `third_party/dynarmic` (on top of upstream's `0001` and `0002`).

### Concurrency, Shared Code Cache & Execution Pipeline / 并发、共享代码缓存与执行管线
- **`dynarmic-0003-relaxed-halt-poll.patch`**: Relaxed atomic ordering for hot-loop halt-reason polling. / 放宽热循环 `halt_reason` 轮询原子序，减少内存屏障开销。
- **`dynarmic-0004-skip-empty-invalidate.patch`**: Skip empty cache range invalidations (`InvalidateCacheRange`). / 跳过空区间的缓存失效操作。
- **`dynarmic-0005-arm64-ignore-standard-fpcr.patch`**: Support `Unsafe_IgnoreStandardFPCRValue` on the ARM64 backend to avoid redundant FPCR mode switches. / 在 ARM64 后端支持 `Unsafe_IgnoreStandardFPCRValue`，避免冗余 FPCR 切换。
- **`dynarmic-0006-skip-verification-in-release.patch`**: Skip expensive IR verification passes in Release builds. / Release 构建跳过昂贵的 IR 校验遍历。
- **`dynarmic-0007-arm64-lockfree-exclusive.patch`**: Implement lock-free hardware `LDAXR`/`STLXR` exclusive monitor under `Unsafe_IgnoreGlobalMonitor` with matching fallback trampolines. / 实现基于硬件 `LDAXR`/`STLXR` 的无锁独占访存路径，消除多线程全局条带自旋锁争用。
- **`dynarmic-0008-targeted-relink-icache-flush.patch`**: Flush only patched instruction cache lines during block relinking instead of coarse flushes. / 块重链接时仅刷新实际修补的指令缓存行。
- **`dynarmic-0009-decouple-a32-thread-bindings.patch`**: Decouple A32 code emission from per-thread state pointers to enable code sharing. / 解耦 A32 代码生成与单线程状态指针绑定。
- **`dynarmic-0010-shared-code-cache.patch`**: Add thread-safe 128 MiB `Dynarmic::A32::SharedCodeCache` with vtable-safe prelude trampolines, lock-free two-phase compilation, atomic fastmem fault table binary search, deferred `DoNotFastmem` recompilation, and Dekker safepoint quiescent barrier for `ClearCache`. / 新增多线程安全的 128 MiB 共享代码缓存、异步信号安全无锁 fastmem 缺页二分查找与 Safepoint 安全点清缓存。

### Register Allocation, Dispatch & ARM64 Code Generation / 寄存器分配、分发与 ARM64 代码生成
- **`dynarmic-0011-a32-host-nzcv-and-fastmem-flags.patch`**: Reuse host ARM64 `NZCV` flags across `EmitA32Cond` and eliminate unnecessary `SpillFlags` around fastmem accesses. / 在 `EmitA32Cond` 中复用宿主 `NZCV` 标志位并移除 fastmem 周围多余的标志位溢出。
- **`dynarmic-0012-a32-pin-hot-guest-regs.patch`**: Pin 7 hot ARM32 GPRs (`r0..r4, sp, lr`) into dedicated host ARM64 registers across blocks. / 将 7 个高频 ARM32 通用寄存器常驻绑定至宿主 ARM64 寄存器。
- **`dynarmic-0013-a32-vfp64-and-fastmem-coalescing.patch`**: Optimize 64-bit VFP accesses and coalesce consecutive fastmem loads/stores into `LDP`/`STP`. / 优化 64 位 VFP 访存并将相邻 fastmem 读写合并为 `LDP`/`STP`。
- **`dynarmic-0014-arm64-regalloc-lru-move-elim-and-nzcv.patch`**: Deterministic LRU register allocation, in-place move elimination, `FCSEL` emission, and tighter `NZCV` preservation. / 确定性 LRU 寄存器分配、原地移动消除、`FCSEL` 生成与更紧凑的 `NZCV` 保留。
- **`dynarmic-0015-a32-pc-alignment-rsb32-and-fast-dispatch.patch`**: 8-byte aligned `(r15, upper)` layout, 3-instruction `FastDispatch`, and optimized RSB entry sizing. / 8 字节对齐 `(r15, upper)` 布局、3 指令 `FastDispatch` 与 RSB 优化。
- **`dynarmic-0016-a32-xstate-reg-ldp-stp-pairing.patch`**: Pair adjacent `Xstate` guest register file loads/stores with `LDP`/`STP`. / 将相邻 `Xstate` 寄存器文件访问配对为 `LDP`/`STP`。
- **`dynarmic-0017-arm64-wzr-cmp-shifted-alu-and-madd-fusion.patch`**: Dead-result `WZR` `CMP`/`CMN`/`TST`, shifted-operand ALU fusion, and `MADD`/`MSUB` multiply-accumulate fusion. / 死结果 `WZR` 比较、移位操作数 ALU 融合与 `MADD`/`MSUB` 乘加融合。
- **`dynarmic-0018-a32-forward-link-cbz-fusion-and-rsb-sched.patch`**: Short forward `LinkBlockFast` emission, block-local Thumb `CBZ`/`CBNZ` fusion bypassing `IsZero32` + `StackLayout::check_bit`, and improved RSB instruction scheduling. / 短前向 `LinkBlockFast`、Thumb `CBZ`/`CBNZ` 直接融合与 RSB 指令调度优化。
- **`dynarmic-0019-arm64-fpr-imm-fastmem-bidir-and-ubfx-sbfx.patch`**: Direct FPR fastmem with immediate address folding, bidirectional `LDP`/`STP` coalescing, and `UBFX`/`SBFX` bitfield extraction fusion. / 直接 FPR 立即数偏移 fastmem、双向 `LDP`/`STP` 合并与 `UBFX`/`SBFX` 位域提取融合。
- **`dynarmic-0020-a32-bx-x0-forward-and-fpr-bank-cvt-zext.patch`**: Forward `A32BXWritePC` target directly in `X0` to `PopRSBHint`, and emit direct scalar FPR outputs for `ZeroExtendLongToQuad` and `FCVT*`. / `A32BXWritePC -> PopRSBHint` 的 `X0` 直传，以及 `ZeroExtendLongToQuad`、`FCVT*` 直接标量 FPR 输出。
- **`dynarmic-0021-arm64-fastmem-cache-wzr-cset-and-ldrsb.patch`**: Expand `Xscratch1` fastmem base-pointer cache whitelist, emit immediate-`0` `WZR`/`XZR` fastmem `STR`/`STP`, optimize `ConditionalSelect32/64` to `CSET`/`CSETM`/`WZR`, and fuse Pass 0b `LDRSB`/`LDRSH`. / 扩展 `Xscratch1` 基址缓存白名单、立即数 0 `WZR`/`XZR` 写内存、`CSET`/`CSETM` 优化与 `LDRSB`/`LDRSH` 融合。
- **`dynarmic-0022-arm64-cpsr-xscratch1-writeback-fold-neon-and-orn.patch`**: Guard `ConditionalSelectNZCV` from reading immediates on `NZCVFlags`, move `A32SetCpsrNZ`/`NZC` off `Xscratch1` to `Xscratch2`, extend `Xscratch1` preservation across audited VFP/NEON ops, fold multi-use `Add32(base, imm, 0)` writeback addressing via `RegAlloc::AddExtraExpectedUse`, and fuse `ORN`/`EON`/`BIC`/`BICS`. / 修复 `ConditionalSelectNZCV` 边界、释放 `A32SetCpsrNZ/NZC` 对 `Xscratch1` 的占用、扩展 VFP/NEON 基址缓存保留、多用途回写基址折叠与 `ORN`/`EON`/`BIC` 融合。
- **`dynarmic-0023-arm64-fp-nzcv-alu-imm-and-signed-fastmem.patch`**: Zero-stall `VCMP -> A32SetFpscrNZCV(Flags) -> A32SetCpsrNZCV -> B.cc` (`nzcv_in_wscratch0`), `EmitAddSub` negative-immediate `ADD<->SUB` flip + `NEG`/`NEGS` + zero-imm reuse + commutative `args[0]` imm, and negative-offset `LDUR`/`STUR`/`LDURSB`/`LDURSH` & signed `LDP`/`STP` fastmem folding. / 零停顿浮点比较分支路径、负立即数加减翻转/`NEG`/`NEGS`/可交换立即数折叠，以及负偏移 `LDUR`/`STUR`/`LDURSB`/`LDURSH` 与有符号 `LDP`/`STP` fastmem 折叠。
- **`dynarmic-0024-arm64-bank-fmov-shift-xscratch1-and-nzcv-preserve.patch`**: Direct GPR/FPR bank `FMOV` without memory round-trips, `Xscratch1` base-pointer preservation across immediate shifts, and expanded `preserves_host_nzcv` whitelist. / 寄存器组直连 `FMOV`、立即数移位保留 `Xscratch1` 基址缓存以及扩展宿主 `NZCV` 保留白名单。
- **`dynarmic-0025-arm64-neon-nzcv-zerovec-fpr-gpr-and-host-cflag.patch`**: NEON `NZCV` preservation, `MOVI #0` zero-vector elimination, direct FPR-to-GPR/GPR-to-FPR moves, and host carry-flag reuse (`A32GetCFlag`). / NEON 保留 `NZCV`、零向量消除、FPR↔GPR 直接移动与宿主进位标志复用。
- **`dynarmic-0026-arm64-shared-cache-sync-and-teardown-safety.patch`**: Sync `fast_dispatch_table` inside `EnterExecution()`, guard `fast_dispatch` miss slot writes with `CacheEpoch()`, upgrade Dekker safepoint loads to `seq_cst`, and unregister `ExceptionHandler` before `munmap(fastmem_table)` on teardown. / 修复共享缓存清理时的 `fast_dispatch_table` 竞态、miss 回填 epoch 校验、Dekker 安全点 `seq_cst` 序及析构期信号处理卸载顺序。
- **`dynarmic-0027-arm32-cond-branch-fpscr-flags-constprop-and-alu-pc.patch`**: Run `ConstantPropagation` before `A32ConstantMemoryReads` (unlocking `VLDR`/`LDRD` literal pool folding), forward `A32SetFpscrNZCV -> A32SetCpsrNZCV` in `FlagsPass`, emit `IR::Term::If` directly for ARM32 `B<cc>`, and switch ARM32 ALU-to-PC (`MOV pc, lr` / switch tables) from `ReturnToDispatch` to `PopRSBHint` / `FastDispatchHint`. / 修正常量折叠 pass 顺序解锁 `VLDR` 常量池折叠、打通 `VCMP + VMRS` 标志直传、消除 ARM32 `B<cc>` 拆块，并将 ARM32 ALU 写 `pc` 切至 `PopRSBHint`/`FastDispatchHint`。
- **`dynarmic-0028-arm64-neon-vld1-pinned-gprs-csel-fastdispatch-and-ish.patch`**: Vectorize little-endian NEON `VLD1`/`VST1` to 64-bit `LDP D`/`STP D` with type-safe `Double`/`VectorDouble`/`VectorQuad` FPR forwarding; expand pinned ARM32 GPRs to 14/15 (`r5..r11` in `W29, W10..W15`) and `FPR_ORDER` to 28 (`V4..V7`); inline `ConditionalSelect32` for ARM32 & Thumb-2 `IT` conditional ALU; add `FastDispatchHint` `X0` forwarding + per-site inline lookup/`BR`; switch barriers to `DMB ISH`/`DSB ISH`; fuse tight lock-free intra-block `LDREX..STREX` into native `LDAXR/STLXR`. / 小端 NEON `VLD1`/`VST1` 向量化与 FPR 跨类型转发、扩展至 14/15 ARM32 GPR 常驻与 28 FPR 分配、ARM32/Thumb-2 `IT` 条件 ALU 内联 `ConditionalSelect`、`FastDispatchHint` `X0` 直传与独立 `BR` 槽位、`DMB/DSB ISH` 屏障及无锁块内 `LDAXR/STLXR` 融合。
- **`dynarmic-0029-arm64-fastmem-rbit-rev16-rmw-rsb-cache-and-neon.patch`**: Fix multi-use `Sub32` fastmem base mismatch so `PUSH`/`STMDB`/`VPUSH`/`LDMDB` pair `mem[0]`+`mem[1]` into `STP`/`LDP`; add native ARM64 `RBIT` and `REV16` IR opcodes (replacing 18-op `RBIT` in Boehm GC & allocators); enable safe fast-path intra-block `LDAXR+ALU+STLXR` RMW even with global monitor enabled (`DMB ISH` + `LDAR lock` + `LDR stripe_active` check); expand `RSBCount` from 16 to 32 and route `FastDispatchHint` inline misses directly to `FastDispatchMiss`; shrink `SharedCodeCache` `cache_mutex` & `IC IVAU` overhead (self-loop pre-linking, sorted fastmem check, batched invalidation); fuse NEON `VBSL`/`VBIT`/`VBIF` (`BSL`/`BIT`/`BIF`), integer `VMLA`/`VMLS` (`MLA`/`MLS`), scalar-indexed `FMUL`/`MUL .S[idx]`, `VFMS` (`FMLS`), and 2-op `VMLS` (`FMUL+FSUB`). / 修复多用途 `Sub32` 导致 `PUSH`/`STMDB`/`VPUSH` 首对无法配对 `STP`/`LDP` 的问题；新增原生 `RBIT`/`REV16` 指令（大幅加速 Boehm GC 位图扫描）；在全局监控开启时启用安全块内 `LDAXR+ALU+STLXR` 无锁快速路径；`RSBCount` 扩至 32 并增加 `FastDispatchMiss` 直跳；缩减 `SharedCodeCache` 写锁与 `IC IVAU` 开销；融合 NEON `BSL`/`BIT`/`BIF`、`MLA`/`MLS`、标量索引 `FMUL/MUL .S[idx]`、`FMLS` 与 2 指令 `VMLS`。
- **`dynarmic-0030-arm64-pinned-q0-q3-and-arm-thumb-cond-inlining.patch`**: Pin ARM32 `Q0..Q3` (`D0..D7` / `S0..S15`) across basic blocks in host `V24..V27` with full 128-bit save/restore across all C++ exits/trampolines and direct register-to-register lane moves (`MOV`/`DUP`/`INS`/`FMOV`) solving cross-width aliasing; remove block-start restriction and expand ARM, scalar VFP `VMOV` (`FCSEL`), Thumb-16 shift, and Thumb-32 `IT`/`ITE` conditional ALU inlining. / 将 ARM32 `Q0..Q3`（`D0..D7`/`S0..S15`）跨基本块常驻于宿主 `V24..V27` 并通过寄存器间直传解决跨宽度转发断层，同时覆盖全部 C++ 退出/跳板的 128 位保存恢复；移除块首限制并大幅扩展 ARM、标量 VFP `VMOV`（`FCSEL`）、Thumb-16 移位及 Thumb-32 `IT`/`ITE` 条件指令内联。

---

## 2. Graphics (`OpenGL ES 1.1 / 2.0 / 3.0` & `EGL`) / 图形系统

- **OpenGL ES 1.1 Fixed-Function Pipeline / OpenGL ES 1.1 固定管线**:
  - Added `Gl1Backend` (`core/include/zb/gl1_backend.h`, `gles1_hostcalls.h`), `core/src/gl/host_gl1.cpp`, and Android driver backend (`core/android/gl1_driver_backend.*`).
  - Added guest-side `libGLESv1_CM` state cache (`guest/stubs/libGLESv1_CM_cache.c`) and 145 exported entry points (`guest/stubs/gen/libGLESv1_CM.S`), plus complete GLES 1.1 `pname` counts, fast-path state-filter notifications, and dual `libGLESv1_CM.so` + `libGLESv2.so` TLS slot release.
  - Added `tools/gen_gl1_driver.py` and `tools/check_gles1_hostcalls.py`.
- **OpenGL ES 2.0/3.0 Performance, Batching & Multi-Context Safety / GLES 2.0/3.0 性能、批处理与多上下文安全**:
  - Added per-thread guest-side GLES 2.0/3.0 state cache and 16,384-word batched command buffer (`guest/stubs/libGLESv2_cache.c`, `library_protocol.h`) with a zero-barrier (`0 dmb ish`) always-inlined `acquire_slot()` fast path, separated parallel batch storage + 4 KiB power-of-two `GlTlsSlot` metadata, lazy `glActiveTexture` emission (`pending_active_tex`), split per-resource delete epochs (`tex`/`buf`/`vao`/`prog`/`fbo`), cleared sticky `CLIENT_RISK_POST_RESET`, 64-slot `glUniform4fv(count==1)`/`glUniform4f` dedup cache, `ZB_FAST_MEMCPY_INDEX` large payload copies, safe `batch_emit*()` SVC fallbacks, VAO delete/switch cache safety, and automatic batch flushing on JNI return, thread/borrower teardown, and unsupported entry points.
  - Expanded OES/EXT/QCOM/APPLE/NV extension dispatch (host-call indices 595–713) and preserved `r0..r3` across batched instanced draws.
  - Implemented `glMapBufferRange` shadow-buffer mirroring (preserving `GL_MAP_UNSYNCHRONIZED_BIT` on the shadow fast path without driver-stalling orphaning), 4 MiB power-of-two mirror pooling, ultra-light `shadow_only && flush_explicit` unmap recycling, lazy CPU EBO shadowing (skipped until client vertex arrays are observed), EGL share-group isolation for mappings/EBO shadows/buffer sizes, `GL_MAP_FLUSH_EXPLICIT_BIT` & bounds validation, synthetic `glGetBufferParameteriv`/`i64v` mapped-state reporting, and safe host readback for unshadowed EBO + client arrays.
  - Added per-thread `(egl_ctx, share_group)` generation-keyed caching, hoisted single `GlContextState` resolution per `HostGl::flush_batch_impl()` + scalar `vao0_ebo` fast path, 4096-bit lock-free `ebo_shadows` bitset, 16-slot `buffer_size_cache`, multi-context fast-path `glMapBufferRange`/`glUnmapBuffer`, and accurate `"glBatchFlush"` `FrameProbe` accounting separated from triggering unbatched GL calls.
- **EGL & Diagnostics / EGL 与图形诊断**:
  - Added harmless stub fallback for unimplemented EGL entry points, removed unsafe `RTLD_DEFAULT` fallback in `eglGetProcAddress`, fixed `EGL_BAD_CONFIG`, added deferred `eglDestroyContext`/`eglTerminate` cleanup, and added external Java `GLSurfaceView` context switch detection (`sync_external_egl_context`).
  - Added thread-safe `FrameProbe` (`core/src/gl/frame_probe.h`, `egl_manual.cpp`) with accurate full-frame interval accounting (`after_ns - last_swap_end`) and enhanced GL diagnostics (`core/src/gl/gl_diagnostics.cpp`) compiled out cleanly under `ZB_DISABLE_TELEMETRY=ON`.

---

## 3. Audio (`OpenSL ES`) / 音频系统

- Added ARM32 guest `libOpenSLES.so` stub (`guest/stubs/libOpenSLES.S`, `guest/stubs/gen/libOpenSLES.S`) exporting `SL_IID_*` interface GUIDs and entry points (including `SL_DATALOCATOR_BUFFERQUEUE` / `SL_IID_BUFFERQUEUE` compatibility).
- Added host bridge `HostOpenSl` (`core/include/zb/host_opensl.h`, `opensl_backend.h`, `opensl_hostcalls.h`, `core/src/android/host_opensl.cpp`) and Android driver backend (`core/android/opensl_driver_backend.*`) with per-object `in_flight` destruction safety, `RegisterCallback` failure rollback, pre-enqueue sample inspection, and bounded guest C-string reads.
- Added in-JIT fast-host-call dispatch for `Enqueue`/`GetState`, lock-free atomic vtable reads, ADPF audio thread registration (`ensure_audio_thread_tuned`), and buffer/Bluetooth latency diagnostics.
- Added decoupled host-side OpenSL playback pipeline (`HostOpenSl::DecoupledStream`): 128 KiB lock-free SPSC PCM ring buffer, dedicated high-priority async guest pump thread (`zb-audio-pump`) with pre-borrowed `Carrier` and paced adaptive jitter cushion (default 96 ms → up to 220 ms on guest spikes, tunable via `ZB_AUDIO_BUFFER_MS` / `ZB_AUDIO_DIRECT=1`), 3 ms linear anti-click fade-in/fade-out on extreme underruns, expanded host hardware buffer floor (`>= 6` buffers while preserving Android FastTrack RT `AudioTrack` scheduling), stepped audio `setpriority` (`-19 -> -16 -> -12 -> -8`, including `SCHED_FIFO`/`SCHED_RR` `-EPERM` fallback), and non-blocking ADPF CPU boost during slow audio callbacks (`cpu_tuning.cpp`, `syscalls.cpp`). / 新增 OpenSL 宿主机解耦播放管线（128 KiB 无锁 SPSC PCM 环形缓冲、独立高优先级异步 `zb-audio-pump` 线程与预借 `Carrier`、平滑节拍自适应抗抖动垫层、极端欠载 3 ms 防爆音微淡入淡出、底层硬件队列保底 `>= 6` 块且保留 FastTrack 实时调度、音频线程阶梯 `setpriority` 与 `SCHED_FIFO` `EPERM` 自动降级，以及慢音频回调期非阻塞 ADPF 提频）。

---

## 4. Core Runtime, Syscalls, Memory, Loader & Host Acceleration / 核心运行时、系统调用与宿主加速

- **Fast In-JIT Paths / JIT 内联快速路径**:
  - Fast SVC handling (`clock_gettime`, `gettid`, `futex` wake & non-blocking `-EAGAIN`, cached `read`/`pread64`, `prctl(PR_SET_VMA)`, non-exec/non-folded private `madvise`) and leaf GL/JNI/OpenSL fast paths (`core/src/guest_thread.cpp`, `core/src/syscalls.cpp`, `proxy_runtime.cpp`), cached `thread_local` TID in `RunningThreadGuard`, lock-free `Process::flush_gl_batch` (skipping redundant `eglGetCurrentContext` on non-GL / HostEgl-managed threads), and zero-overhead JIT-exit diagnostic gating under `ZB_NO_TELEMETRY`.
- **Host-Accelerated Libraries & I/O Caching / 宿主库加速与 I/O 缓存**:
  - User-space APK/OBB I/O cache (`core/include/zb/guest_io.h`, `core/src/guest_io.cpp`) with hidden archive fds (`F_DUPFD_CLOEXEC >= 512`) reducing redundant guest file/zip reads.
  - Native ARM64 host-accelerated `libc` mem/string ops (`guest/compat/zbcompat.c`: 128 B threshold, inlined small copy/fill, shrink-wrapped fast-SVC prologues, `strcmp`/`strncmp`/`strcpy`/`strncpy`/`strrchr`/`memrchr`), zero-SVC ARMv8 single-instruction `libm` wrappers (`floor`/`ceil`/`trunc`/`round`/`rint`/`nearbyint`/`sqrt`/`fabs` `f32`/`f64`), host `libm` (`core/src/host_math.*` with zero-overhead default-FPCR fast path), and `libz` (`core/src/host_zlib.*` with host-staged `inflateGetHeader`/`inflateCopy`, zero-length dummy pointers, exact-length `inflateGetDictionary`, unconditional host `crc32`/`adler32` for all `len > 0` chunks, and `dlopen("libz.so"/"libm.so", RTLD_LAZY | RTLD_LOCAL)` fallback in `zbcompat.c` when `dlsym(RTLD_NEXT)` misses `RTLD_LOCAL` libraries).
- **Memory & Fastmem Safety / 内存管理与 Fastmem 保护**:
  - Added 64 KiB lower and upper `PROT_NONE` fastmem guard regions, O(1) roving-cursor `find_free()`, 256-page stack saved-flag buffers, single `protection_epoch_` bumps, `kPageExec` rodata-folded tracking, and 8-page batched `accessible_span()` validation (`core/src/guest_memory.cpp`).
- **ELF Loader & Symbol Checks / ELF 加载器与符号预检**:
  - Added fixups for packed ELFs, spoofed `e_phentsize`, and overlapping `PT_LOAD` segments (`core/src/elf_fixups.cpp`, `elf_loader.cpp`).
  - Added import-time guest symbol precheck (`core/include/zb/guest_symbols.h`, `core/src/guest_symbols.cpp`).
- **Platform Tuning, Build Options & Watchdog / 平台调优、构建选项与看门狗**:
  - Wired Android ADPF performance-hint sessions (`core/src/cpu_tuning.*`) into `eglSwapBuffers` (with `steady_clock` fallback under `ZB_NO_TELEMETRY`) and OpenSL mixer callbacks, plus borrower teardown unregistration.
  - Enabled `-moutline-atomics`, ThinLTO (`ZB_ENABLE_LTO=ON`), 16 KiB ELF page alignment, and clean `ZB_DISABLE_TELEMETRY=ON` release builds (`CMakeLists.txt`, `core/CMakeLists.txt`, `tools/build_release_core.sh`).
  - Expanded hang watchdog, deadlock-free `describe_code_address_trylock`, atomic `reporter_process` crash detail reporting, `SS_DISABLE` altstack reset on thread reuse, signal/syscall restart reporting, and undefined-instruction diagnostics (`core/src/hang_watchdog.cpp`, `runtime_report.cpp`, `signals.cpp`, `process.cpp`).

---

## 5. JNI Bridge & Android NDK / Legacy Guest Compatibility / JNI 与老旧应用兼容

- Added fallback `.so` resolution from `/system/lib/*.so` into guest library directories (`core/src/jni/loader.cpp`).
- Added `core/src/jni/host_jni_compat.cpp` (mutex-serialized notification channel init), `CallMethodA` mismatched return-type tolerance (`jni-result-mismatch`), deferred Java exception propagation across host calls (`jni-exception-deferred`), `Owned`/`Borrowed` JVM thread attach/detach tracking, non-leaking `resolve_ref` + `ScopedRef`, O(1) LRU `RetiredLocals` with 4-slot `SharedRef` global-ref deduplication, and improved handle/object/array marshaling (`core/src/jni/*`, `core/android/jni_env_backend.*`, `guest_jni_runtime.*`).
- Extended & hardened Android NDK bridges (`host_assets.cpp` with 64-bit asset lengths, `host_configuration.cpp`, `host_input.cpp` with unconditional `announced` clear on `getEvent`, `host_looper.cpp` with `shared_ptr<OwnedFd>` wake fd / `ALooper*` refcounting / concurrent-remove retry, `host_native_activity.cpp`, `host_native_window.cpp` with independent local ref in `toSurface` and single-lock handle release, `host_platform_compat.cpp`, `host_sensors.cpp`, `native_activity_glue.cpp`).
- Added full `libjnigraphics.so` (`AndroidBitmap_getInfo`, `AndroidBitmap_lockPixels`, `AndroidBitmap_unlockPixels`, host-call indices 217–219) host bridge (`core/include/zb/jnigraphics_backend.h`, `host_jnigraphics.h`, `core/src/android/host_jnigraphics.cpp`, `core/android/jnigraphics_driver_backend.*`, `HostJni::is_same_object`) with nested per-bitmap lock refcounting, direct guest-address mapping or shadow-buffer copy-back mirroring, and ARM64 TBI/Scudo 56-bit pointer-tag stripping in `host_range_writable()` (`host_jnigraphics.cpp`, `host_jni_data.cpp`). / 新增完整 `libjnigraphics.so`（`AndroidBitmap_getInfo`/`lockPixels`/`unlockPixels`）宿主桥接，支持嵌套锁引用计数、像素直通或影子缓冲回写镜像，并在 `host_range_writable()` 中剥离 ARM64 TBI/Scudo 高位指针标签。

---

## 6. Android Launcher & On-Device Standalone APK Exporter / 启动器与独立 APK 导出

- **On-Device Standalone ARM64 APK Exporter / 设备端独立 APK 导出**:
  - Added `ApkExporter.java`, `ApkSignerHelper.java` (using `com.android.tools.build:apksig:8.7.3`), `AxmlEditor.java`, `ArscIconFinder.java`, and `StandaloneLaunchActivity.java` to package a 32-bit guest app together with the ARM64 runtime into a standalone installable APK directly on device.
  - Preserved guest custom `<application android:name>`, packed/extracted all multi-OBB files (`main`/`patch`/`extras`), kept `PluginSwitchActivity` enabled for notification/process recovery, cleared `android:debuggable`, removed forced landscape/`noHistory`, added runtime `POST_NOTIFICATIONS` / `MANAGE_EXTERNAL_STORAGE` prompts, and gated optional prebuilt standalone core embedding behind `ZB_EMBED_STANDALONE_CORE=1` (`tools/make_launcher_bundle.sh`).
- **Archives, Packaging & API 26–35 Compatibility / 安装包、扩展包与跨版本兼容**:
  - Added XAPK & OBB archive import (`XapkArchive.java`, `PluginStore.java`, `PluginFiles.java`) with re-import OBB preservation, synchronized `importObb()` + UI refresh, OBB ownership checks, symlink-safe `deleteRecursive()`, `<pkg>__*.xml` SharedPreferences cleanup, and `libGLESv1_CM.so` bundle completeness check (`RuntimeBundle.java`).
  - Fixed API 26–29 compatibility (`List.of` -> `Collections.unmodifiableList`, guarded all `getLongVersionCode()` call sites), `Stubs.stopGuestService` `lastStartId` verification, and `GuestRuntime.pluginOf` stub-activity guard.
- **Per-Plugin Controls & Compatibility Shims / 单应用配置与兼容层**:
  - Added per-plugin runtime toggles (`Fast FP`, `Unity MT`, `Hide ads`, `Precise faults`, `GL diagnostics`, custom `Application` override) and `singleTask` launch slots (`AndroidManifest.xml`, `LibraryActivity.java`, `PluginRecord.java`, `GuestRuntime.java`).
  - Added `PlayLicensingShim.java`, `GuestCompat.java`, `GuestDeviceIdCompat.java`, `GuestUiCompat.java`, `GuestMenuCompat.java`, `GuestNotificationRelay.java`, `NotificationRelayReceiver.java`, `PluginRelayReceiver.java`, `PluginResources.java`, and enhanced `AdHider.java`.
  - Added in-process plugin `ContentProvider` resolution (`LoadedPlugin.providersByAuthority`, `GuestRuntime.findLocalProvider`, `GuestCompat.ActivityManagerHook` intercepting `IActivityManager.getContentProvider`/`getContentProviderExternal` across API 26–35, and `PackageManagerHook.resolveContentProvider`) so plugin-hosted providers work with `ContentResolver` (e.g., SAF export). / 新增进程内插件 `ContentProvider` 解析，使插件自托管 Provider 可通过 `ContentResolver` 正常访问（如 SAF 文件导出）。
  - Added Android 10+ `TelephonyManager` restricted device-identifier fallback (`GuestDeviceIdCompat.java`: wraps `ServiceManager.sCache` for `phone`/`iphonesubinfo`/`device_identifiers` and returns deterministic per-plugin SHA-256 synthetic IDs, including Luhn-valid 15-digit IMEI, only on `SecurityException`) and API 30+ `MANAGE_EXTERNAL_STORAGE` -> `READ/WRITE_EXTERNAL_STORAGE` permission bridging (`PluginContext.java`, `PackageManagerHook.java`). / 新增 Android 10+ 设备标识符 `SecurityException` 降级兼容（`GuestDeviceIdCompat.java`，仅在权限拒绝时生成确定性 Luhn 校验合成 IMEI/ID）以及 API 30+ 所有文件访问权限向旧版外部存储权限的映射。

---

## 7. Tooling & Tests / 构建工具与自动化测试

- **Tools / 工具脚本**:
  - Added `tools/build_release_core.sh`, `tools/check_platform_exports.py` (+ `tools/platform_exports/`), `tools/check_gles1_hostcalls.py`, `tools/gen_gl1_driver.py`, and updated code generators (`gen_egl.py`, `gen_gles.py`, `gen_ndk.py`, `gen_stubs.py`, `make_launcher_bundle.sh`, `check_launcher_bundle.py`, `build_guest.sh`, `scan_apk.py`).
- **Tests / 测试套件**:
  - Added host tests: `exclusive_aba_test.cpp`, `fast_svc_test.cpp`, `gl_state_cache_test.cpp`, `gles1_marshal_test.cpp`, `guest_io_apk_cache_test.cpp`, `guest_symbols_test.cpp`, `opensl_chain_test.cpp`, mock backends (`mock_gles1.*`, `mock_opensl.h`), and guest probe `guest/testlib/zbglcacheprobe.c`.
  - Expanded existing host tests and off-device launcher contract tests (`tests/launcher/LauncherContractsTest.java`, including `GuestDeviceIdCompat` synthetic IMEI/Luhn & binder-hook tests).
