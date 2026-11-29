# Third-party code

## Khronos registries

- `third_party/registry/gl.xml` and `third_party/registry/egl.xml`, copied from the Khronos
  OpenGL-Registry and EGL-Registry.
- Copyright The Khronos Group Inc., SPDX-License-Identifier: Apache-2.0 (the headers are in the
  files themselves).
- They are the input of `tools/gen_stubs.py`, `tools/gen_gles.py`, `tools/gen_gl1_driver.py`,
  and `tools/gen_egl.py`, which generate the guest trap stubs and host-side marshaling.

## Android launcher dependencies

- `org.lsposed.hiddenapibypass:hiddenapibypass:6.1` (Apache-2.0): lifts hidden API restrictions
  for framework hooks in the `:guest` process.
- `com.android.tools.build:apksig:8.7.3` (Apache-2.0): pure-Java v1/v2/v3 APK signer used by the
  on-device standalone APK exporter.

## dynarmic

- Source: https://github.com/Vita3K/dynarmic (git submodule `third_party/dynarmic`)
- Base pinned commit: `86458a0bd369d63ba4c2ef812cacbb6c9080c065` ("fix compilation with Clang 20")
- License: 0BSD
- Patch series & notes: `third_party/patches/dynarmic-0001-*.patch` through
  `third_party/patches/dynarmic-0030-*.patch`.

### Upstream baseline patches (`0001` – `0002`)

1. **`dynarmic-0001-thumb32-armv8.patch`** — Adds ARMv8 AArch32 T32 load-acquire / store-release
   instructions (`LDAB`, `LDAH`, `LDAEX*`, `STLB`, `STLH`, `STLEX*`), T32 `CRC32{B,H,W}` /
   `CRC32C{B,H,W}`, and precise memory aborts (`A32AddressSpace::GenerateIR` skips
   `A32GetSetElimination` when `check_halt_on_memory_access` is enabled).
2. **`dynarmic-0002-asimd-narrowing.patch`** — Implements A32 ASIMD high-half narrowing
   add/subtract (`VADDHN`, `VRADDHN`, `VSUBHN`, `VRSUBHN`).

### Fork optimization & shared-cache patches (`0003` – `0030`)

These patches extend Dynarmic's A32 frontend and ARM64 backend for multi-threaded Android games
and are tracked in `third_party/patches/` (note: `0007`–`0017` are summary patch headers whose
changes are present directly in the `third_party/dynarmic` tree; `0001`–`0006` and `0018`–`0030`
contain full unified diffs):

- **`0003-relaxed-halt-poll`**: Relaxed atomic halt-reason polling.
- **`0004-skip-empty-invalidate`**: Skip empty range invalidations.
- **`0005-arm64-ignore-standard-fpcr`**: Honor `Unsafe_IgnoreStandardFPCRValue` on ARM64.
- **`0006-skip-verification-in-release`**: Skip IR verification passes in Release builds.
- **`0007-arm64-lockfree-exclusive`**: Lock-free `LDAXR`/`STLXR` exclusive monitor under `Unsafe_IgnoreGlobalMonitor`.
- **`0008-targeted-relink-icache-flush`**: Flush only patched icache lines on relink.
- **`0009-decouple-a32-thread-bindings`**: Decouple A32 code emission from thread-specific state.
- **`0010-shared-code-cache`**: Thread-safe 128 MiB `SharedCodeCache`, lock-free fastmem lookup, and safepoint `ClearCache`.
- **`0011-a32-host-nzcv-and-fastmem-flags`**: Host `NZCV` reuse across `EmitA32Cond` and fastmem `SpillFlags` removal.
- **`0012-a32-pin-hot-guest-regs`**: Pin 7 hot ARM32 GPRs (`r0..r4, sp, lr`).
- **`0013-a32-vfp64-and-fastmem-coalescing`**: 64-bit VFP optimization and fastmem `LDP`/`STP` coalescing.
- **`0014-arm64-regalloc-lru-move-elim-and-nzcv`**: Deterministic LRU regalloc, move elimination, and `FCSEL`.
- **`0015-a32-pc-alignment-rsb32-and-fast-dispatch`**: 8-byte aligned `(r15, upper)`, 3-insn `FastDispatch`, and RSB tuning.
- **`0016-a32-xstate-reg-ldp-stp-pairing`**: `Xstate` register-file `LDP`/`STP` pairing.
- **`0017-arm64-wzr-cmp-shifted-alu-and-madd-fusion`**: `WZR` `CMP`/`CMN`/`TST`, shifted-ALU, and `MADD`/`MSUB` fusion.
- **`0018-a32-forward-link-cbz-fusion-and-rsb-sched`**: Short forward `LinkBlockFast`, Thumb `CBZ`/`CBNZ` fusion, and RSB scheduling.
- **`0019-arm64-fpr-imm-fastmem-bidir-and-ubfx-sbfx`**: Direct FPR immediate fastmem, bidirectional `LDP`/`STP`, and `UBFX`/`SBFX` fusion.
- **`0020-a32-bx-x0-forward-and-fpr-bank-cvt-zext`**: `A32BXWritePC -> PopRSBHint` `X0` forwarding and direct scalar FPR `ZeroExtendLongToQuad` / `FCVT*`.
- **`0021-arm64-fastmem-cache-wzr-cset-and-ldrsb`**: `Xscratch1` base-pointer cache whitelist, `WZR`/`XZR` fastmem stores, `CSET`/`CSETM`, and `LDRSB`/`LDRSH` fusion.
- **`0022-arm64-cpsr-xscratch1-writeback-fold-neon-and-orn`**: `A32SetCpsrNZ`/`NZC` off `Xscratch1`, VFP/NEON `Xscratch1` preservation, multi-use writeback base folding, and `ORN`/`EON`/`BIC`/`BICS` fusion.
- **`0023-arm64-fp-nzcv-alu-imm-and-signed-fastmem`**: Zero-stall `VCMP -> FPSCR -> CPSR -> B.cc`, negative-imm `ADD<->SUB` / `NEG`/`NEGS`, and negative-offset `LDUR`/`STUR`/`LDURSB`/`LDURSH` + signed `LDP`/`STP` fastmem folding.
- **`0024-arm64-bank-fmov-shift-xscratch1-and-nzcv-preserve`**: Direct GPR/FPR bank `FMOV`, `Xscratch1` base-pointer preservation across immediate shifts, and expanded `preserves_host_nzcv` whitelist.
- **`0025-arm64-neon-nzcv-zerovec-fpr-gpr-and-host-cflag`**: NEON `NZCV` preservation, `MOVI #0` zero-vector elimination, direct FPR/GPR transfers, and host carry-flag reuse (`A32GetCFlag`).
- **`0026-arm64-shared-cache-sync-and-teardown-safety`**: `EnterExecution()` fast-dispatch sync, epoch-guarded miss refills, `seq_cst` Dekker safepoint loads, and safe `ExceptionHandler` teardown order.
- **`0027-arm32-cond-branch-fpscr-flags-constprop-and-alu-pc`**: `ConstantPropagation` before `A32ConstantMemoryReads` (`VLDR`/`LDRD` literal folding), `A32SetFpscrNZCV -> A32SetCpsrNZCV` forwarding, ARM32 `B<cc>` `IR::Term::If`, and ARM32 ALU-to-PC `PopRSBHint`/`FastDispatchHint`.
- **`0028-arm64-neon-vld1-pinned-gprs-csel-fastdispatch-and-ish`**: NEON `VLD1`/`VST1` 64-bit vectorization, 14/15 pinned ARM32 GPRs (`r5..r11`), 28 `FPR_ORDER`, ARM32/Thumb-2 `IT` `ConditionalSelect32`, per-site inline `FastDispatchHint`, `DMB/DSB ISH`, and lock-free intra-block `LDAXR`/`STLXR`.
- **`0029-arm64-fastmem-rbit-rev16-rmw-rsb-cache-and-neon`**: Multi-use `Sub32` fastmem base pairing (`PUSH`/`STMDB`/`VPUSH`), native `RBIT`/`REV16`, safe fast-path intra-block `LDAXR+ALU+STLXR` with global monitor enabled, `RSBCount = 32` + `FastDispatchMiss`, reduced `SharedCodeCache` lock/`IC IVAU` overhead, and NEON `BSL`/`BIT`/`BIF`, `MLA`/`MLS`, indexed `FMUL`/`MUL .S[idx]`, `FMLS`, and 2-op `VMLS`.
- **`0030-arm64-pinned-q0-q3-and-arm-thumb-cond-inlining`**: Cross-block pinning of ARM32 `Q0..Q3` (`D0..D7` / `S0..S15`) in host `V24..V27` with 128-bit C++ exit save/restore and direct lane moves, plus expanded ARM, VFP `VMOV` (`FCSEL`), Thumb-16 shift, and Thumb-32 `IT`/`ITE` conditional inlining.
