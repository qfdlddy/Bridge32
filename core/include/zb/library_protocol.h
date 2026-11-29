#pragma once

/* Library-mode handshake between the host LibraryRuntime and guest/zbhost/zbhost.c.
 * C-compatible: the arm32 guest includes this header too. */

#include <stdint.h>

#define ZB_SERVICE_PROTOCOL_VERSION 2u

/* Host-call indices 0xFE00-0xFEFF belong to the library runtime; tools/gen_stubs.py keeps
 * generated stub indices below this range. */
#define ZB_RUNTIME_HOST_CALL_FIRST 0xFE00u
#define ZB_RUNTIME_HOST_CALL_LAST 0xFEFFu
#define ZB_SERVICE_READY_INDEX 0xFE00u
#define ZB_CARRIER_PARK_INDEX 0xFE01u
#define ZB_GL_EPOCH_REGISTER_INDEX 0xFE02u
#define ZB_GL_BATCH_REGISTER_INDEX 0xFE03u
#define ZB_GL_BATCH_FLUSH_INDEX 0xFE04u

/* Fast-SVC native host memory operations (handled inline inside Process::try_fast_svc without
 * leaving Dynarmic::Jit::Run). Guest libzbcompat.so invokes these for buffers >= 128 bytes so
 * bulk memcpy/memmove/memset/memcmp run at native AArch64 NEON bandwidth instead of translated
 * arm32 loops. */
#define ZB_FAST_MEMCPY_INDEX 0xFE10u
#define ZB_FAST_MEMMOVE_INDEX 0xFE11u
#define ZB_FAST_MEMSET_INDEX 0xFE12u
#define ZB_FAST_MEMCMP_INDEX 0xFE13u

/* Fast-SVC native host zlib acceleration (handled inline inside Process::try_fast_svc using the
 * host ARM64 libz.so with hardware CRC32/NEON). Guest libzbcompat.so falls back cleanly to
 * sysroot/system/lib/libz.so via RTLD_NEXT whenever r3 == 0. */
#define ZB_FAST_ZLIB_CRC32_INDEX 0xFE14u
#define ZB_FAST_ZLIB_ADLER32_INDEX 0xFE15u
#define ZB_FAST_ZLIB_OP_INDEX 0xFE16u

/* Fast-SVC native host transcendental math (host ARM64 libm) and bulk string scans
 * (strlen/strnlen/memchr/strchr). Math ops pass the opcode in r12 (ip) and return the result
 * in r0 (float) or r0:r1 (double), with r12 = 1 if handled or 0 to fall back to guest libm.
 * String ops pass the opcode in r12 (ip) and return the result in r0 with r3 = 1 if handled. */
#define ZB_FAST_MATH_F32_INDEX 0xFE17u
#define ZB_FAST_MATH_F64_INDEX 0xFE18u
#define ZB_FAST_STR_OP_INDEX 0xFE19u

enum zb_math_f32_op {
    ZB_MATH_F32_SINF = 1,
    ZB_MATH_F32_COSF = 2,
    ZB_MATH_F32_TANF = 3,
    ZB_MATH_F32_ASINF = 4,
    ZB_MATH_F32_ACOSF = 5,
    ZB_MATH_F32_ATANF = 6,
    ZB_MATH_F32_EXPF = 7,
    ZB_MATH_F32_EXP2F = 8,
    ZB_MATH_F32_EXPM1F = 9,
    ZB_MATH_F32_LOGF = 10,
    ZB_MATH_F32_LOG2F = 11,
    ZB_MATH_F32_LOG10F = 12,
    ZB_MATH_F32_LOG1PF = 13,
    ZB_MATH_F32_SINHF = 14,
    ZB_MATH_F32_COSHF = 15,
    ZB_MATH_F32_TANHF = 16,
    ZB_MATH_F32_CBRTF = 17,
    ZB_MATH_F32_ATAN2F = 18,
    ZB_MATH_F32_POWF = 19,
    ZB_MATH_F32_FMODF = 20,
    ZB_MATH_F32_HYPOTF = 21,
    ZB_MATH_F32_SINCOSF = 22,
};

enum zb_math_f64_op {
    ZB_MATH_F64_SIN = 1,
    ZB_MATH_F64_COS = 2,
    ZB_MATH_F64_TAN = 3,
    ZB_MATH_F64_ASIN = 4,
    ZB_MATH_F64_ACOS = 5,
    ZB_MATH_F64_ATAN = 6,
    ZB_MATH_F64_EXP = 7,
    ZB_MATH_F64_EXP2 = 8,
    ZB_MATH_F64_EXPM1 = 9,
    ZB_MATH_F64_LOG = 10,
    ZB_MATH_F64_LOG2 = 11,
    ZB_MATH_F64_LOG10 = 12,
    ZB_MATH_F64_LOG1P = 13,
    ZB_MATH_F64_SINH = 14,
    ZB_MATH_F64_COSH = 15,
    ZB_MATH_F64_TANH = 16,
    ZB_MATH_F64_CBRT = 17,
    ZB_MATH_F64_ATAN2 = 18,
    ZB_MATH_F64_POW = 19,
    ZB_MATH_F64_FMOD = 20,
    ZB_MATH_F64_HYPOT = 21,
    ZB_MATH_F64_SINCOS = 22,
};

enum zb_str_op {
    ZB_STR_OP_STRLEN = 1,
    ZB_STR_OP_STRNLEN = 2,
    ZB_STR_OP_MEMCHR = 3,
    ZB_STR_OP_STRCHR = 4,
    ZB_STR_OP_STRCMP = 5,
    ZB_STR_OP_STRNCMP = 6,
    ZB_STR_OP_STRCPY = 7,
};

enum zb_zlib_op {
    ZB_ZLIB_OP_UNCOMPRESS2 = 1,
    ZB_ZLIB_OP_COMPRESS2 = 2,
    ZB_ZLIB_OP_INFLATE_INIT2 = 3,
    ZB_ZLIB_OP_INFLATE = 4,
    ZB_ZLIB_OP_INFLATE_RESET = 5,
    ZB_ZLIB_OP_INFLATE_RESET2 = 6,
    ZB_ZLIB_OP_INFLATE_END = 7,
    ZB_ZLIB_OP_INFLATE_SET_DICT = 8,
    ZB_ZLIB_OP_INFLATE_GET_DICT = 9,
    ZB_ZLIB_OP_INFLATE_SYNC = 10,
    ZB_ZLIB_OP_INFLATE_COPY = 11,
    ZB_ZLIB_OP_INFLATE_PRIME = 12,
    ZB_ZLIB_OP_INFLATE_PENDING = 13,
    ZB_ZLIB_OP_INFLATE_SYNC_POINT = 14,
    ZB_ZLIB_OP_INFLATE_MARK = 15,
    ZB_ZLIB_OP_INFLATE_CODES_USED = 16,
    ZB_ZLIB_OP_INFLATE_GET_HEADER = 17,
};

/* Exact ARM32 (ILP32) layout of zlib's z_stream (56 bytes). */
struct zb_zlib_stream32 {
    uint32_t next_in;
    uint32_t avail_in;
    uint32_t total_in;
    uint32_t next_out;
    uint32_t avail_out;
    uint32_t total_out;
    uint32_t msg;
    uint32_t state;
    uint32_t zalloc;
    uint32_t zfree;
    uint32_t opaque;
    int32_t data_type;
    uint32_t adler;
    uint32_t reserved;
};

/* Exact ARM32 (ILP32) layout of zlib's gz_header (52 bytes). */
struct zb_zlib_gz_header32 {
    int32_t text;
    uint32_t time;
    int32_t xflags;
    int32_t os;
    uint32_t extra;
    uint32_t extra_len;
    uint32_t extra_max;
    uint32_t name;
    uint32_t name_max;
    uint32_t comment;
    uint32_t comm_max;
    int32_t hcrc;
    int32_t done;
};

/* Shared per-thread GL void-command batch buffer allocated in guest static storage inside
 * libGLESv2.so. Guest appends packed commands without trapping; HostGl drains them on the next
 * unbatched GL/EGL host call or when the buffer triggers ZB_GL_BATCH_FLUSH_INDEX. */
#define ZB_GL_BATCH_WORDS 16384u

enum zb_gl_batch_op {
    ZB_GL_OP_ACTIVE_TEXTURE = 1,
    ZB_GL_OP_BIND_BUFFER = 2,
    ZB_GL_OP_BIND_FRAMEBUFFER = 3,
    ZB_GL_OP_BIND_TEXTURE = 4,
    ZB_GL_OP_USE_PROGRAM = 5,
    ZB_GL_OP_BIND_VAO = 6,
    ZB_GL_OP_BIND_VAO_OES = 7,
    ZB_GL_OP_ENABLE = 8,
    ZB_GL_OP_DISABLE = 9,
    ZB_GL_OP_ENABLE_ATTRIB = 10,
    ZB_GL_OP_DISABLE_ATTRIB = 11,
    ZB_GL_OP_PIXEL_STOREI = 12,
    ZB_GL_OP_DEPTH_MASK = 13,
    ZB_GL_OP_DEPTH_FUNC = 14,
    ZB_GL_OP_CLEAR_DEPTHF = 15,
    ZB_GL_OP_STENCIL_MASK = 16,
    ZB_GL_OP_STENCIL_MASK_SEP = 17,
    ZB_GL_OP_STENCIL_FUNC = 18,
    ZB_GL_OP_STENCIL_FUNC_SEP = 19,
    ZB_GL_OP_STENCIL_OP = 20,
    ZB_GL_OP_STENCIL_OP_SEP = 21,
    ZB_GL_OP_CULL_FACE = 22,
    ZB_GL_OP_FRONT_FACE = 23,
    ZB_GL_OP_BLEND_FUNC = 24,
    ZB_GL_OP_BLEND_FUNC_SEP = 25,
    ZB_GL_OP_BLEND_EQ = 26,
    ZB_GL_OP_BLEND_EQ_SEP = 27,
    ZB_GL_OP_COLOR_MASK = 28,
    ZB_GL_OP_VIEWPORT = 29,
    ZB_GL_OP_SCISSOR = 30,
    ZB_GL_OP_DEPTH_RANGEF = 31,
    ZB_GL_OP_CLEAR_COLOR = 32,
    ZB_GL_OP_VERTEX_ATTRIB_PTR = 33,
    ZB_GL_OP_UNIFORM_1I = 34,
    ZB_GL_OP_UNIFORM_1FV = 35,
    ZB_GL_OP_UNIFORM_3FV = 36,
    ZB_GL_OP_UNIFORM_4FV = 37,
    ZB_GL_OP_DRAW_ELEMENTS = 38,
    ZB_GL_OP_DRAW_ARRAYS = 39,
    ZB_GL_OP_CLEAR = 40,
    ZB_GL_OP_POLYGON_OFFSET = 41,
    ZB_GL_OP_VERTEX_ATTRIB_4FV = 42,
    ZB_GL_OP_INVALIDATE_FRAMEBUFFER = 43,
    ZB_GL_OP_BIND_SAMPLER = 44,
    ZB_GL_OP_BUFFER_SUB_DATA = 45,
    ZB_GL_OP_CLEAR_STENCIL = 46,
    ZB_GL_OP_TEX_PARAMETERI = 47,
    ZB_GL_OP_BIND_BUFFER_BASE = 48,
    ZB_GL_OP_BIND_BUFFER_RANGE = 49,
    ZB_GL_OP_UNIFORM_2I = 50,
    ZB_GL_OP_UNIFORM_2FV = 51,
    ZB_GL_OP_UNIFORM_MATRIX_3FV = 52,
    ZB_GL_OP_UNIFORM_MATRIX_4FV = 53,
    ZB_GL_OP_UNIFORM_1F = 54,
    ZB_GL_OP_UNIFORM_2F = 55,
    ZB_GL_OP_UNIFORM_3F = 56,
    ZB_GL_OP_UNIFORM_4F = 57,
    ZB_GL_OP_UNIFORM_3I = 58,
    ZB_GL_OP_UNIFORM_4I = 59,
    ZB_GL_OP_UNIFORM_1IV = 60,
    ZB_GL_OP_UNIFORM_MATRIX_2FV = 61,
    ZB_GL_OP_BLEND_COLOR = 62,
    ZB_GL_OP_LINE_WIDTH = 63,
    ZB_GL_OP_TEX_PARAMETERF = 64,
    ZB_GL_OP_VERTEX_ATTRIB_DIVISOR = 65,
    ZB_GL_OP_DRAW_ARRAYS_INSTANCED = 66,
    ZB_GL_OP_DRAW_ELEMENTS_INSTANCED = 67,
    /* GLES 1.1 fixed-function batched void ops (emitted by guest/stubs/libGLESv1_CM_cache.c). */
    ZB_GL_OP_GL1_PUSH_MATRIX = 68,
    ZB_GL_OP_GL1_POP_MATRIX = 69,
    ZB_GL_OP_GL1_LOAD_IDENTITY = 70,
    ZB_GL_OP_GL1_MATRIX_MODE = 71,
    ZB_GL_OP_GL1_MULT_MATRIXF = 72,
    ZB_GL_OP_GL1_LOAD_MATRIXF = 73,
    ZB_GL_OP_GL1_TRANSLATEF = 74,
    ZB_GL_OP_GL1_SCALEF = 75,
    ZB_GL_OP_GL1_ROTATEF = 76,
    ZB_GL_OP_GL1_ENABLE_CLIENT_STATE = 77,
    ZB_GL_OP_GL1_DISABLE_CLIENT_STATE = 78,
    ZB_GL_OP_GL1_COLOR_4F = 79,
    ZB_GL_OP_GL1_COLOR_4UB = 80,
    ZB_GL_OP_GL1_CLIENT_ACTIVE_TEXTURE = 81,
    ZB_GL_OP_GL1_VERTEX_PTR = 82,
    ZB_GL_OP_GL1_COLOR_PTR = 83,
    ZB_GL_OP_GL1_TEXCOORD_PTR = 84,
    ZB_GL_OP_GL1_NORMAL_PTR = 85,
};

struct zb_gl_batch_header {
    uint32_t count;
    uint32_t used_words;
    uint32_t disabled;
    uint32_t pending_active_tex; /* 0 = synced; non-zero = deferred glActiveTexture(enum) */
    uint32_t words[ZB_GL_BATCH_WORDS];
};

/* Shared process-wide GL cache invalidation epochs registered via ZB_GL_EPOCH_REGISTER_INDEX.
 * Hot guest paths only compare host_epoch and delete_epoch; slow paths inspect the per-resource
 * delete epochs so glDeleteTextures never wipes VBO/attrib/program/FBO caches. */
struct zb_gl_epochs {
    uint32_t host_epoch;        /* bumped by host on EGL context switch */
    uint32_t delete_epoch;      /* bumped on any resource delete or program link (fast-path check) */
    uint32_t tex_delete_epoch;  /* bumped on glDeleteTextures */
    uint32_t buf_delete_epoch;  /* bumped on glDeleteBuffers */
    uint32_t vao_delete_epoch;  /* bumped on glDeleteVertexArrays* */
    uint32_t prog_delete_epoch; /* bumped on glDeleteProgram / glLinkProgram / glProgramBinary */
    uint32_t fbo_delete_epoch;  /* bumped on glDeleteFramebuffers* */
    uint32_t reserved;
};

/* r0 from READY or PARK: return to guest code so pending signals are delivered, then make
 * the same host call again. */
#define ZB_SERVICE_AGAIN 0xFFFFFFF5u

#define ZB_SERVICE_SCRATCH_SIZE 4096u

/* zbhost exit statuses before READY. */
#define ZB_HOST_EXIT_USAGE 2
#define ZB_HOST_EXIT_TARGET_SDK 3
#define ZB_HOST_EXIT_PRELOAD 4

/* 32-bit bionic dlopen flags and handles. Host <dlfcn.h> values differ (host RTLD_NOW is 2,
 * RTLD_GLOBAL 0x100, RTLD_DEFAULT 0). */
#define ZB_GUEST_RTLD_NOW 0u
#define ZB_GUEST_RTLD_LAZY 1u
#define ZB_GUEST_RTLD_GLOBAL 2u
#define ZB_GUEST_RTLD_NOLOAD 4u
#define ZB_GUEST_RTLD_NODELETE 0x1000u
#define ZB_GUEST_RTLD_DEFAULT 0xffffffffu

struct zb_service_api {
    uint32_t size;
    uint32_t version;
    uint32_t dlopen_fn;        /* uint32_t (const char* path, uint32_t guest_flags) */
    uint32_t dlsym_fn;         /* uint32_t (uint32_t handle, const char* name) */
    uint32_t dlerror_fn;       /* uint32_t (void): const char* or 0, per guest thread */
    uint32_t spawn_carrier_fn; /* uint32_t (void): pthread_create result */
    uint32_t malloc_fn;        /* uint32_t (uint32_t size) */
    uint32_t free_fn;          /* void (uint32_t pointer) */
    uint32_t scratch;          /* service-thread string buffer */
    uint32_t scratch_size;
};
