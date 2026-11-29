/* Guest-side per-thread GL state cache and void-command batch buffer compiled into libGLESv2.so
 * (-nostdlib). Redundant state calls stay completely inside translated arm32 guest code with zero
 * SVC exit; non-redundant void state/attrib/uniform calls append to a per-thread batch header that
 * HostGl drains automatically before any unbatched GL/EGL call or when the buffer fills. */

#include <stdint.h>

#include "zb/library_protocol.h"

typedef uint8_t GLboolean;
typedef uint32_t GLenum;
typedef uint32_t GLuint;
typedef uint32_t GLbitfield;
typedef int32_t GLint;
typedef int32_t GLsizei;
typedef int32_t GLintptr;
typedef int32_t GLsizeiptr;
typedef float GLfloat;

#define ZB_GL_TLS_SLOTS 32u
#define ZB_GL_TEX_UNITS 32u
#define ZB_GL_TEX_TARGETS 4u
#define ZB_GL_BUF_TARGETS 8u
#define ZB_GL_ATTRIB_SLOTS 16u
#define ZB_GL_VAO_CACHE_SLOTS 16u
#define ZB_GL_SCALAR_SLOTS 19u
#define ZB_GL_UNIFORM4_SLOTS 64u

#define MISC_ACTIVE_TEX  (1u << 0)
#define MISC_PROGRAM     (1u << 1)
#define MISC_VAO         (1u << 2)
#define MISC_FB_DRAW     (1u << 3)
#define MISC_FB_READ     (1u << 4)
#define MISC_EMITTED_TEX (1u << 5)

#define CLIENT_RISK_EVER_BOUND_VBO  (1u << 0)
#define CLIENT_RISK_EVER_CLIENT_PTR (1u << 1)
#define CLIENT_RISK_POST_RESET      (1u << 2)

#define SCALAR_DEPTH_MASK     0u
#define SCALAR_DEPTH_FUNC     1u
#define SCALAR_CULL_FACE      2u
#define SCALAR_FRONT_FACE     3u
#define SCALAR_BLEND_EQ       4u
#define SCALAR_BLEND_FUNC     5u
#define SCALAR_COLOR_MASK     6u
#define SCALAR_VIEWPORT       7u
#define SCALAR_SCISSOR        8u
#define SCALAR_DEPTH_RNG      9u
#define SCALAR_CLEAR_COL      10u
#define SCALAR_CLEAR_DEPTH    11u
#define SCALAR_STENCIL_MASK_F 12u
#define SCALAR_STENCIL_MASK_B 13u
#define SCALAR_STENCIL_FUNC_F 14u
#define SCALAR_STENCIL_FUNC_B 15u
#define SCALAR_STENCIL_OP_F   16u
#define SCALAR_STENCIL_OP_B   17u
#define SCALAR_CLEAR_STENCIL  18u

/* Raw SVC thunks generated in guest/stubs/gen/libGLESv2.S. */
extern void __zb_svc_glActiveTexture(GLenum texture);
extern void __zb_svc_glBindBuffer(GLenum target, GLuint buffer);
extern void __zb_svc_glBindFramebuffer(GLenum target, GLuint framebuffer);
extern void __zb_svc_glBindTexture(GLenum target, GLuint texture);
extern void __zb_svc_glUseProgram(GLuint program);
extern void __zb_svc_glBindVertexArray(GLuint array);
extern void __zb_svc_glBindVertexArrayOES(GLuint array);
extern void __zb_svc_glDeleteBuffers(GLsizei n, const GLuint* buffers);
extern void __zb_svc_glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers);
extern void __zb_svc_glDeleteTextures(GLsizei n, const GLuint* textures);
extern void __zb_svc_glDeleteProgram(GLuint program);
extern void __zb_svc_glDeleteVertexArrays(GLsizei n, const GLuint* arrays);
extern void __zb_svc_glDeleteVertexArraysOES(GLsizei n, const GLuint* arrays);
extern void __zb_svc_glEnable(GLenum cap);
extern void __zb_svc_glDisable(GLenum cap);
extern void __zb_svc_glEnableVertexAttribArray(GLuint index);
extern void __zb_svc_glDisableVertexAttribArray(GLuint index);
extern void __zb_svc_glPixelStorei(GLenum pname, GLint param);
extern void __zb_svc_glDepthMask(GLboolean flag);
extern void __zb_svc_glDepthFunc(GLenum func);
extern void __zb_svc_glClearDepthf(GLfloat d);
extern void __zb_svc_glStencilMask(GLuint mask);
extern void __zb_svc_glStencilMaskSeparate(GLenum face, GLuint mask);
extern void __zb_svc_glStencilFunc(GLenum func, GLint ref, GLuint mask);
extern void __zb_svc_glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask);
extern void __zb_svc_glStencilOp(GLenum fail, GLenum zfail, GLenum zpass);
extern void __zb_svc_glStencilOpSeparate(GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass);
extern void __zb_svc_glCullFace(GLenum mode);
extern void __zb_svc_glFrontFace(GLenum mode);
extern void __zb_svc_glBlendFunc(GLenum sfactor, GLenum dfactor);
extern void __zb_svc_glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa, GLenum da);
extern void __zb_svc_glBlendEquation(GLenum mode);
extern void __zb_svc_glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha);
extern void __zb_svc_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
extern void __zb_svc_glViewport(GLint x, GLint y, GLsizei w, GLsizei h);
extern void __zb_svc_glScissor(GLint x, GLint y, GLsizei w, GLsizei h);
extern void __zb_svc_glDepthRangef(GLfloat n, GLfloat f);
extern void __zb_svc_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
extern void __zb_svc_glVertexAttribPointer(GLuint index, GLint size, GLenum type,
                                           GLboolean normalized, GLsizei stride,
                                           const void* pointer);
extern void __zb_svc_glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride,
                                            const void* pointer);
extern void __zb_svc_glUniform1i(GLint location, GLint v0);
extern void __zb_svc_glUniform2i(GLint location, GLint v0, GLint v1);
extern void __zb_svc_glUniform3i(GLint location, GLint v0, GLint v1, GLint v2);
extern void __zb_svc_glUniform4i(GLint location, GLint v0, GLint v1, GLint v2, GLint v3);
extern void __zb_svc_glUniform1iv(GLint location, GLsizei count, const GLint* value);
extern void __zb_svc_glUniform1f(GLint location, GLfloat v0);
extern void __zb_svc_glUniform2f(GLint location, GLfloat v0, GLfloat v1);
extern void __zb_svc_glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2);
extern void __zb_svc_glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
extern void __zb_svc_glUniform1fv(GLint location, GLsizei count, const GLfloat* value);
extern void __zb_svc_glUniform2fv(GLint location, GLsizei count, const GLfloat* value);
extern void __zb_svc_glUniform3fv(GLint location, GLsizei count, const GLfloat* value);
extern void __zb_svc_glUniform4fv(GLint location, GLsizei count, const GLfloat* value);
extern void __zb_svc_glUniformMatrix2fv(GLint location, GLsizei count, GLboolean transpose,
                                       const GLfloat* value);
extern void __zb_svc_glUniformMatrix3fv(GLint location, GLsizei count, GLboolean transpose,
                                        const GLfloat* value);
extern void __zb_svc_glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose,
                                        const GLfloat* value);
extern void __zb_svc_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices);
extern void __zb_svc_glDrawArrays(GLenum mode, GLint first, GLsizei count);
extern void __zb_svc_glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count,
                                           GLsizei instancecount);
extern void __zb_svc_glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type,
                                             const void* indices, GLsizei instancecount);
extern void __zb_svc_glVertexAttribDivisor(GLuint index, GLuint divisor);
extern void __zb_svc_glClear(GLbitfield mask);
extern void __zb_svc_glPolygonOffset(GLfloat factor, GLfloat units);
extern void __zb_svc_glBlendColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
extern void __zb_svc_glLineWidth(GLfloat width);
extern void __zb_svc_glVertexAttrib4fv(GLuint index, const GLfloat* v);
extern void __zb_svc_glInvalidateFramebuffer(GLenum target, GLsizei numAttachments,
                                             const GLenum* attachments);
extern void __zb_svc_glBindSampler(GLuint unit, GLuint sampler);
extern void __zb_svc_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size,
                                     const void* data);
extern void __zb_svc_glClearStencil(GLint s);
extern void __zb_svc_glTexParameteri(GLenum target, GLenum pname, GLint param);
extern void __zb_svc_glTexParameterf(GLenum target, GLenum pname, GLfloat param);

struct GlAttribPtr {
    uint32_t buffer;
    int32_t size;
    uint32_t type;
    uint32_t normalized;
    int32_t stride;
    uint32_t pointer;
};

struct GlVaoState {
    uint32_t vao;
    uint8_t valid;
    uint8_t ebo_known;
    uint8_t high_client_attrib;
    uint8_t reserved;
    uint32_t ebo;
    uint32_t attrib_known;
    uint32_t attrib_enabled;
    uint32_t vbo_attrib_mask;
    uint32_t client_attrib_mask;
};

struct GlUniform4Entry {
    uint32_t gen;
    uint32_t program;
    uint32_t location;
    uint32_t pad;
    uint32_t v[4];
};

/* Keep tag, batch_registered, host_epoch, delete_epoch at byte offsets 0, 4, 8, 12 to match
 * Process::release_gl_slot() in core/src/process.cpp. Padded to 4096 bytes (power of two) and
 * separated from g_batches so acquire_slot() indexes with a bit-shift and avoids false sharing. */
struct GlTlsSlot {
    union {
        struct {
            uint32_t tag;
            uint32_t batch_registered;
            uint32_t host_epoch;
            uint32_t delete_epoch;
            uint32_t tex_delete_epoch;
            uint32_t buf_delete_epoch;
            uint32_t vao_delete_epoch;
            uint32_t prog_delete_epoch;
            uint32_t fbo_delete_epoch;
            uint32_t misc_known;
            uint32_t active_tex;
            uint32_t emitted_active_tex;
            uint32_t program;
            uint32_t vao;
            uint8_t non_zero_vao;
            uint8_t vao_next;
            uint8_t vao_ever_evicted_client;
            uint8_t client_risk_flags;
            uint32_t fb_draw;
            uint32_t fb_read;
            uint32_t attrib_known;
            uint32_t attrib_enabled;
            uint32_t attrib_ptr_known;
            uint32_t vbo_attrib_mask;
            uint32_t client_attrib_mask;
            uint32_t high_client_attrib;
            uint32_t uniform4_gen;
            struct zb_gl_batch_header* batch_ptr;
            uint32_t px_known;
            int32_t px_val[3];
            uint32_t buf_known;
            uint32_t buf[ZB_GL_BUF_TARGETS];
            uint32_t cap_known;
            uint32_t cap_val;
            uint32_t scalar_known;
            uint32_t scalar[ZB_GL_SCALAR_SLOTS][4];
            uint32_t tex[ZB_GL_TEX_UNITS][ZB_GL_TEX_TARGETS];
            uint8_t tex_known[ZB_GL_TEX_UNITS];
            struct GlAttribPtr attrib_ptr[ZB_GL_ATTRIB_SLOTS];
            struct GlVaoState vao_cache[ZB_GL_VAO_CACHE_SLOTS];
            struct GlUniform4Entry uniform4_cache[ZB_GL_UNIFORM4_SLOTS];
        };
        uint8_t _slot_pad[4096u];
    };
};

_Static_assert(sizeof(struct GlUniform4Entry) == 32u, "GlUniform4Entry must be 32 bytes");
_Static_assert(sizeof(struct GlTlsSlot) == 4096u, "GlTlsSlot must be 4096 bytes");
_Static_assert(__builtin_offsetof(struct GlTlsSlot, tag) == 0u, "tag offset mismatch");
_Static_assert(__builtin_offsetof(struct GlTlsSlot, batch_registered) == 4u,
               "batch_registered offset mismatch");
_Static_assert(__builtin_offsetof(struct GlTlsSlot, host_epoch) == 8u, "host_epoch offset mismatch");
_Static_assert(__builtin_offsetof(struct GlTlsSlot, delete_epoch) == 12u,
               "delete_epoch offset mismatch");

static struct zb_gl_epochs g_epochs __attribute__((aligned(8))) = {1u, 1u, 1u, 1u, 1u, 1u, 1u, 0u};
static uint32_t g_epoch_registered = 0u;
static uint32_t g_ever_saw_client_attrib = 0u;
static uint32_t g_ever_client_attrib_mask = 0u;
static uint32_t g_ever_high_client_attrib = 0u;
static struct GlTlsSlot g_slots[ZB_GL_TLS_SLOTS] __attribute__((aligned(64)));
static struct zb_gl_batch_header g_batches[ZB_GL_TLS_SLOTS] __attribute__((aligned(64)));

static inline uint32_t read_tpidruro(void) {
    uint32_t tp;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tp));
    return tp;
}

static inline uint32_t f32_bits(GLfloat v) {
    union {
        GLfloat f;
        uint32_t u;
    } u = {v};
    return u.u;
}

__attribute__((target("arm"), noinline)) static uint32_t fast_memcpy_svc(void* dst, const void* src,
                                                                         uint32_t bytes) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)dst;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)src;
    register uint32_t r2 __asm__("r2") = bytes;
    register uint32_t r3 __asm__("r3") = 0u;
    __asm__ volatile("svc %1"
                     : "+r"(r3)
                     : "i"(0x5A0000u | ZB_FAST_MEMCPY_INDEX), "r"(r0), "r"(r1), "r"(r2)
                     : "memory");
    return r3;
}

static inline void copy_words_fast(uint32_t* dst, const void* src_ptr, uint32_t count) {
    if (__builtin_expect(count >= 32u, 0)) {
        if (__builtin_expect(fast_memcpy_svc(dst, src_ptr, count << 2) != 0u, 1)) return;
    }
    const uint32_t* src = (const uint32_t*)src_ptr;
    uint32_t i = 0u;
    for (; i + 8u <= count; i += 8u) {
        const uint32_t w0 = src[i];
        const uint32_t w1 = src[i + 1u];
        const uint32_t w2 = src[i + 2u];
        const uint32_t w3 = src[i + 3u];
        const uint32_t w4 = src[i + 4u];
        const uint32_t w5 = src[i + 5u];
        const uint32_t w6 = src[i + 6u];
        const uint32_t w7 = src[i + 7u];
        dst[i] = w0;
        dst[i + 1u] = w1;
        dst[i + 2u] = w2;
        dst[i + 3u] = w3;
        dst[i + 4u] = w4;
        dst[i + 5u] = w5;
        dst[i + 6u] = w6;
        dst[i + 7u] = w7;
    }
    for (; i + 4u <= count; i += 4u) {
        const uint32_t w0 = src[i];
        const uint32_t w1 = src[i + 1u];
        const uint32_t w2 = src[i + 2u];
        const uint32_t w3 = src[i + 3u];
        dst[i] = w0;
        dst[i + 1u] = w1;
        dst[i + 2u] = w2;
        dst[i + 3u] = w3;
    }
    for (; i < count; ++i) dst[i] = src[i];
}

static inline void copy_bytes_fast(uint32_t* dst_words, const void* src_ptr, uint32_t bytes) {
    if (__builtin_expect(bytes >= 128u, 0)) {
        if (__builtin_expect(fast_memcpy_svc(dst_words, src_ptr, bytes) != 0u, 1)) return;
    }
    const uint8_t* src = (const uint8_t*)src_ptr;
    uint32_t full_words = bytes >> 2;
    if (full_words != 0u) {
        const uint32_t* sw = (const uint32_t*)src;
        uint32_t i = 0u;
        for (; i + 8u <= full_words; i += 8u) {
            const uint32_t w0 = sw[i];
            const uint32_t w1 = sw[i + 1u];
            const uint32_t w2 = sw[i + 2u];
            const uint32_t w3 = sw[i + 3u];
            const uint32_t w4 = sw[i + 4u];
            const uint32_t w5 = sw[i + 5u];
            const uint32_t w6 = sw[i + 6u];
            const uint32_t w7 = sw[i + 7u];
            dst_words[i] = w0;
            dst_words[i + 1u] = w1;
            dst_words[i + 2u] = w2;
            dst_words[i + 3u] = w3;
            dst_words[i + 4u] = w4;
            dst_words[i + 5u] = w5;
            dst_words[i + 6u] = w6;
            dst_words[i + 7u] = w7;
        }
        for (; i + 4u <= full_words; i += 4u) {
            const uint32_t w0 = sw[i];
            const uint32_t w1 = sw[i + 1u];
            const uint32_t w2 = sw[i + 2u];
            const uint32_t w3 = sw[i + 3u];
            dst_words[i] = w0;
            dst_words[i + 1u] = w1;
            dst_words[i + 2u] = w2;
            dst_words[i + 3u] = w3;
        }
        for (; i < full_words; ++i) dst_words[i] = sw[i];
    }
    uint32_t rem = bytes & 3u;
    if (rem != 0u) {
        uint8_t* dst_tail = (uint8_t*)&dst_words[full_words];
        const uint8_t* src_tail = src + (full_words << 2);
        for (uint32_t j = 0u; j < rem; ++j) dst_tail[j] = src_tail[j];
    }
}

__attribute__((target("arm"), noinline)) static void register_epoch_once(void) {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&g_epoch_registered, &expected, 1u, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_epoch_registered, __ATOMIC_ACQUIRE) == 1u) {
            __asm__ volatile("" ::: "memory");
        }
        return;
    }
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)&g_epochs.host_epoch;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)&g_epochs.delete_epoch;
    register uint32_t r2 __asm__("r2") = (uint32_t)sizeof(g_epochs);
    __asm__ volatile("svc %2"
                     : "+r"(r0)
                     : "r"(r1), "i"(0x5A0000u | ZB_GL_EPOCH_REGISTER_INDEX), "r"(r2)
                     : "memory");
    __atomic_store_n(&g_epoch_registered, 2u, __ATOMIC_RELEASE);
}

__attribute__((target("arm"), noinline)) static uint32_t register_batch_svc(
    struct zb_gl_batch_header* hdr, uint32_t* slot_tag, struct zb_gl_batch_header** active_out) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)hdr;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)slot_tag;
    __asm__ volatile("svc %2"
                     : "+r"(r0), "+r"(r1)
                     : "i"(0x5A0000u | ZB_GL_BATCH_REGISTER_INDEX)
                     : "memory");
    if (r0 == 0u && r1 != 0u) {
        *active_out = (struct zb_gl_batch_header*)(uintptr_t)r1;
    } else {
        *active_out = hdr;
    }
    return r0;
}

__attribute__((target("arm"), noinline)) static void batch_flush_svc(void) {
    __asm__ volatile("svc %0" : : "i"(0x5A0000u | ZB_GL_BATCH_FLUSH_INDEX) : "memory");
}

static inline void reset_vao_cache(struct GlTlsSlot* s) {
    s->vao_next = 0u;
    for (uint32_t i = 0; i < ZB_GL_VAO_CACHE_SLOTS; ++i) s->vao_cache[i].valid = 0u;
}

static inline void invalidate_uniform4_cache(struct GlTlsSlot* s) {
    if (++s->uniform4_gen == 0u) {
        s->uniform4_gen = 1u;
        for (uint32_t i = 0u; i < ZB_GL_UNIFORM4_SLOTS; ++i) {
            s->uniform4_cache[i].gen = 0u;
        }
    }
}

static inline void reset_slot(struct GlTlsSlot* s, uint32_t he, uint32_t de, uint32_t tex_de,
                              uint32_t buf_de, uint32_t vao_de, uint32_t prog_de, uint32_t fbo_de) {
    s->host_epoch = he;
    s->delete_epoch = de;
    s->tex_delete_epoch = tex_de;
    s->buf_delete_epoch = buf_de;
    s->vao_delete_epoch = vao_de;
    s->prog_delete_epoch = prog_de;
    s->fbo_delete_epoch = fbo_de;
    if ((s->client_risk_flags & CLIENT_RISK_EVER_CLIENT_PTR) != 0u ||
        __atomic_load_n(&g_ever_saw_client_attrib, __ATOMIC_RELAXED) != 0u) {
        s->client_risk_flags |= CLIENT_RISK_POST_RESET;
    }
    s->misc_known = 0u;
    s->vao = 0u;
    s->non_zero_vao = 0u;
    s->vao_ever_evicted_client = 0u;
    s->attrib_known = 0u;
    s->attrib_enabled = 0u;
    s->attrib_ptr_known = 0u;
    s->vbo_attrib_mask = 0u;
    s->client_attrib_mask = 0xFFFFFFFFu;
    s->high_client_attrib = 0u;
    s->px_known = 0u;
    s->buf_known = 0u;
    s->cap_known = 0u;
    s->cap_val = 0u;
    s->scalar_known = 0u;
    invalidate_uniform4_cache(s);
    reset_vao_cache(s);
    for (uint32_t i = 0; i < ZB_GL_TEX_UNITS; ++i) s->tex_known[i] = 0u;
}

static inline void apply_split_delete_epochs(struct GlTlsSlot* s, uint32_t de) {
    const uint32_t tex_de = __atomic_load_n(&g_epochs.tex_delete_epoch, __ATOMIC_ACQUIRE);
    const uint32_t buf_de = __atomic_load_n(&g_epochs.buf_delete_epoch, __ATOMIC_ACQUIRE);
    const uint32_t vao_de = __atomic_load_n(&g_epochs.vao_delete_epoch, __ATOMIC_ACQUIRE);
    const uint32_t prog_de = __atomic_load_n(&g_epochs.prog_delete_epoch, __ATOMIC_ACQUIRE);
    const uint32_t fbo_de = __atomic_load_n(&g_epochs.fbo_delete_epoch, __ATOMIC_ACQUIRE);

    if (s->tex_delete_epoch != tex_de) {
        s->tex_delete_epoch = tex_de;
        for (uint32_t i = 0u; i < ZB_GL_TEX_UNITS; ++i) s->tex_known[i] = 0u;
    }
    if (s->buf_delete_epoch != buf_de) {
        s->buf_delete_epoch = buf_de;
        /* Deleting buffers cannot enable/disable vertex attrib arrays or change textures/program/FBOs,
         * only bound buffer IDs and VBO-backed attribute assumptions. */
        s->buf_known = 0u;
        s->attrib_ptr_known = 0u;
        s->vbo_attrib_mask = 0u;
        s->client_attrib_mask = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < ZB_GL_VAO_CACHE_SLOTS; ++i) {
            if (s->vao_cache[i].valid != 0u) {
                s->vao_cache[i].ebo_known = 0u;
                s->vao_cache[i].vbo_attrib_mask = 0u;
                s->vao_cache[i].client_attrib_mask = 0xFFFFFFFFu;
            }
        }
    }
    if (s->vao_delete_epoch != vao_de) {
        s->vao_delete_epoch = vao_de;
        if ((s->client_risk_flags & CLIENT_RISK_EVER_CLIENT_PTR) != 0u ||
            __atomic_load_n(&g_ever_saw_client_attrib, __ATOMIC_RELAXED) != 0u) {
            s->client_risk_flags |= CLIENT_RISK_POST_RESET;
        }
        s->misc_known &= ~MISC_VAO;
        s->vao = 0u;
        s->non_zero_vao = 0u;
        s->buf_known &= ~(1u << 1);
        s->attrib_known = 0u;
        s->attrib_enabled = 0u;
        s->high_client_attrib = 0u;
        s->attrib_ptr_known = 0u;
        s->vbo_attrib_mask = 0u;
        s->client_attrib_mask = 0xFFFFFFFFu;
        reset_vao_cache(s);
    }
    if (s->prog_delete_epoch != prog_de) {
        s->prog_delete_epoch = prog_de;
        s->misc_known &= ~MISC_PROGRAM;
        invalidate_uniform4_cache(s);
    }
    if (s->fbo_delete_epoch != fbo_de) {
        s->fbo_delete_epoch = fbo_de;
        s->misc_known &= ~(MISC_FB_DRAW | MISC_FB_READ);
    }
    s->delete_epoch = de;
}

/* Slow path for acquire_slot(): handles first-time epoch/batch registration, TLS slot claims,
 * and host/delete epoch invalidations with full acquire ordering. */
__attribute__((noinline)) static struct GlTlsSlot* acquire_slot_slow(uint32_t tp) {
    if (__builtin_expect(tp == 0u, 0)) return (struct GlTlsSlot*)0;
    if (__builtin_expect(__atomic_load_n(&g_epoch_registered, __ATOMIC_ACQUIRE) != 2u, 0)) {
        register_epoch_once();
    }
    const uint32_t idx = ((tp >> 4) ^ (tp >> 11)) & (ZB_GL_TLS_SLOTS - 1u);
    struct GlTlsSlot* s = &g_slots[idx];
    uint32_t tag = __atomic_load_n(&s->tag, __ATOMIC_ACQUIRE);
    if (__builtin_expect(tag != tp, 0)) {
        if (tag != 0u) return (struct GlTlsSlot*)0;
        uint32_t expected = 0u;
        if (!__atomic_compare_exchange_n(&s->tag, &expected, tp, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return (struct GlTlsSlot*)0;
        }
        s->batch_registered = 0u;
        s->host_epoch = 0u;
        s->delete_epoch = 0u;
        s->tex_delete_epoch = 0u;
        s->buf_delete_epoch = 0u;
        s->vao_delete_epoch = 0u;
        s->prog_delete_epoch = 0u;
        s->fbo_delete_epoch = 0u;
        s->client_risk_flags = 0u;
    }
    if (__builtin_expect(s->batch_registered == 0u, 0)) {
        struct zb_gl_batch_header* own_batch = &g_batches[idx];
        own_batch->count = 0u;
        own_batch->used_words = 0u;
        own_batch->disabled = 0u;
        own_batch->pending_active_tex = 0u;
        s->batch_ptr = own_batch;
        if (register_batch_svc(own_batch, &s->tag, &s->batch_ptr) != 0u) own_batch->disabled = 1u;
        s->batch_registered = 1u;
    }
    const uint32_t he = __atomic_load_n(&g_epochs.host_epoch, __ATOMIC_ACQUIRE);
    const uint32_t de = __atomic_load_n(&g_epochs.delete_epoch, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s->host_epoch != he, 0)) {
        const uint32_t tex_de = __atomic_load_n(&g_epochs.tex_delete_epoch, __ATOMIC_ACQUIRE);
        const uint32_t buf_de = __atomic_load_n(&g_epochs.buf_delete_epoch, __ATOMIC_ACQUIRE);
        const uint32_t vao_de = __atomic_load_n(&g_epochs.vao_delete_epoch, __ATOMIC_ACQUIRE);
        const uint32_t prog_de = __atomic_load_n(&g_epochs.prog_delete_epoch, __ATOMIC_ACQUIRE);
        const uint32_t fbo_de = __atomic_load_n(&g_epochs.fbo_delete_epoch, __ATOMIC_ACQUIRE);
        reset_slot(s, he, de, tex_de, buf_de, vao_de, prog_de, fbo_de);
    } else if (__builtin_expect(s->delete_epoch != de, 0)) {
        apply_split_delete_epochs(s, de);
    }
    return s;
}

/* Returns this thread's cache slot, or NULL if TPIDRURO is 0 or the bucket belongs to another
 * live thread (collision-safe fallback directly to SVC). Slots are reclaimed automatically by the
 * host Process when a GuestThread exits or a borrower is destroyed.
 * Hot hit path stays completely inline with zero hardware DMB barriers: a live thread's own slot
 * tag is never mutated concurrently while alive, batch_registered == 1 implies register_epoch_once
 * already completed on this thread, and any epoch bump observed via relaxed loads falls through
 * to acquire_slot_slow() which enforces acquire ordering before resetting cached state. */
static __attribute__((always_inline)) inline struct GlTlsSlot* acquire_slot(void) {
    const uint32_t tp = read_tpidruro();
    const uint32_t idx = ((tp >> 4) ^ (tp >> 11)) & (ZB_GL_TLS_SLOTS - 1u);
    struct GlTlsSlot* s = &g_slots[idx];
    if (__builtin_expect(
            tp != 0u && __atomic_load_n(&s->tag, __ATOMIC_RELAXED) == tp &&
                s->batch_registered != 0u &&
                s->host_epoch == __atomic_load_n(&g_epochs.host_epoch, __ATOMIC_RELAXED) &&
                s->delete_epoch == __atomic_load_n(&g_epochs.delete_epoch, __ATOMIC_RELAXED),
            1)) {
        return s;
    }
    return acquire_slot_slow(tp);
}

static inline int batch_active(const struct GlTlsSlot* s) {
    return s != 0 && s->batch_ptr != 0 && s->batch_ptr->disabled == 0u;
}

static inline uint32_t* batch_reserve(struct GlTlsSlot* s, uint32_t op, uint32_t nwords) {
    struct zb_gl_batch_header* hdr = s->batch_ptr;
    if (__builtin_expect(hdr == 0, 0)) return 0;
    const uint32_t need = 1u + nwords;
    if (__builtin_expect(hdr->used_words + need > ZB_GL_BATCH_WORDS, 0)) {
        batch_flush_svc();
        if (__builtin_expect(hdr->used_words + need > ZB_GL_BATCH_WORDS, 0)) {
            /* Thread TLS address was reused before registration; re-register and flush once. */
            const uint32_t slot_idx = (uint32_t)(s - g_slots);
            if (register_batch_svc(&g_batches[slot_idx], &s->tag, &s->batch_ptr) == 0u) {
                hdr = s->batch_ptr;
                batch_flush_svc();
            }
            if (hdr->used_words + need > ZB_GL_BATCH_WORDS) {
                hdr->count = 0u;
                hdr->used_words = 0u;
                hdr->pending_active_tex = 0u;
                hdr->disabled = 1u;
                return 0;
            }
        }
    }
    if (__builtin_expect(hdr->disabled != 0u, 0)) return 0;
    uint32_t pos = hdr->used_words;
    hdr->words[pos] = (op & 0xFFu) | (nwords << 8);
    hdr->used_words = pos + need;
    hdr->count += 1u;
    return &hdr->words[pos + 1u];
}

static inline int batch_emit1(struct GlTlsSlot* s, uint32_t op, uint32_t a0) {
    uint32_t* p = batch_reserve(s, op, 1u);
    if (__builtin_expect(p == 0, 0)) return 0;
    p[0] = a0;
    return 1;
}

static inline int batch_emit2(struct GlTlsSlot* s, uint32_t op, uint32_t a0, uint32_t a1) {
    uint32_t* p = batch_reserve(s, op, 2u);
    if (__builtin_expect(p == 0, 0)) return 0;
    p[0] = a0;
    p[1] = a1;
    return 1;
}

static inline int batch_emit3(struct GlTlsSlot* s, uint32_t op, uint32_t a0, uint32_t a1,
                              uint32_t a2) {
    uint32_t* p = batch_reserve(s, op, 3u);
    if (__builtin_expect(p == 0, 0)) return 0;
    p[0] = a0;
    p[1] = a1;
    p[2] = a2;
    return 1;
}

static inline int batch_emit4(struct GlTlsSlot* s, uint32_t op, uint32_t a0, uint32_t a1,
                              uint32_t a2, uint32_t a3) {
    uint32_t* p = batch_reserve(s, op, 4u);
    if (__builtin_expect(p == 0, 0)) return 0;
    p[0] = a0;
    p[1] = a1;
    p[2] = a2;
    p[3] = a3;
    return 1;
}

static inline int batch_emit5(struct GlTlsSlot* s, uint32_t op, uint32_t a0, uint32_t a1,
                              uint32_t a2, uint32_t a3, uint32_t a4) {
    uint32_t* p = batch_reserve(s, op, 5u);
    if (__builtin_expect(p == 0, 0)) return 0;
    p[0] = a0;
    p[1] = a1;
    p[2] = a2;
    p[3] = a3;
    p[4] = a4;
    return 1;
}

static inline int batch_emit6(struct GlTlsSlot* s, uint32_t op, uint32_t a0, uint32_t a1,
                              uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5) {
    uint32_t* p = batch_reserve(s, op, 6u);
    if (__builtin_expect(p == 0, 0)) return 0;
    p[0] = a0;
    p[1] = a1;
    p[2] = a2;
    p[3] = a3;
    p[4] = a4;
    p[5] = a5;
    return 1;
}

static inline int buffer_target_idx(GLenum target) {
    switch (target) {
    case 0x8892u: return 0; /* GL_ARRAY_BUFFER */
    case 0x8893u: return 1; /* GL_ELEMENT_ARRAY_BUFFER */
    case 0x88EBu: return 2; /* GL_PIXEL_PACK_BUFFER */
    case 0x88ECu: return 3; /* GL_PIXEL_UNPACK_BUFFER */
    case 0x8A11u: return 4; /* GL_UNIFORM_BUFFER */
    case 0x8C8Eu: return 5; /* GL_TRANSFORM_FEEDBACK_BUFFER */
    case 0x8F36u: return 6; /* GL_COPY_READ_BUFFER */
    case 0x8F37u: return 7; /* GL_COPY_WRITE_BUFFER */
    default: return -1;
    }
}

static inline int texture_target_idx(GLenum target) {
    switch (target) {
    case 0x0DE1u: return 0; /* GL_TEXTURE_2D */
    case 0x8513u: return 1; /* GL_TEXTURE_CUBE_MAP */
    case 0x8C1Au: return 2; /* GL_TEXTURE_2D_ARRAY */
    case 0x806Fu: return 3; /* GL_TEXTURE_3D */
    default: return -1;
    }
}

static inline int cap_bit(GLenum cap) {
    switch (cap) {
    case 0x0BE2u: return 0; /* GL_BLEND */
    case 0x0B44u: return 1; /* GL_CULL_FACE */
    case 0x0B71u: return 2; /* GL_DEPTH_TEST */
    case 0x0C11u: return 3; /* GL_SCISSOR_TEST */
    case 0x0B90u: return 4; /* GL_STENCIL_TEST */
    case 0x0BD0u: return 5; /* GL_DITHER */
    case 0x8037u: return 6; /* GL_POLYGON_OFFSET_FILL */
    case 0x809Eu: return 7; /* GL_SAMPLE_ALPHA_TO_COVERAGE */
    case 0x80A0u: return 8; /* GL_SAMPLE_COVERAGE */
    default: return -1;
    }
}

static inline int scalar_hit_or_store(struct GlTlsSlot* s, uint32_t slot_id, uint32_t w0, uint32_t w1,
                                      uint32_t w2, uint32_t w3) {
    const uint32_t bit = 1u << slot_id;
    uint32_t* dst = s->scalar[slot_id];
    if ((s->scalar_known & bit) != 0u && dst[0] == w0 && dst[1] == w1 && dst[2] == w2 &&
        dst[3] == w3) {
        return 1;
    }
    dst[0] = w0;
    dst[1] = w1;
    dst[2] = w2;
    dst[3] = w3;
    s->scalar_known |= bit;
    return 0;
}

static inline int scalar_matches(const struct GlTlsSlot* s, uint32_t slot_id, uint32_t w0,
                                 uint32_t w1, uint32_t w2) {
    const uint32_t bit = 1u << slot_id;
    const uint32_t* dst = s->scalar[slot_id];
    return (s->scalar_known & bit) != 0u && dst[0] == w0 && dst[1] == w1 && dst[2] == w2;
}

static inline void materialize_active_tex(struct GlTlsSlot* s) {
    if (__builtin_expect(s == 0 || s->batch_ptr == 0, 0)) return;
    struct zb_gl_batch_header* hdr = s->batch_ptr;
    const uint32_t pending = hdr->pending_active_tex;
    if (__builtin_expect(pending == 0u, 1)) return;
    hdr->pending_active_tex = 0u;
    if (hdr->disabled != 0u || !batch_emit1(s, ZB_GL_OP_ACTIVE_TEXTURE, pending)) {
        __zb_svc_glActiveTexture(pending);
    }
    if ((s->misc_known & MISC_ACTIVE_TEX) != 0u) {
        s->emitted_active_tex = s->active_tex;
        s->misc_known |= MISC_EMITTED_TEX;
    }
}

__attribute__((visibility("default"))) void glActiveTexture(GLenum texture) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && texture >= 0x84C0u && texture < 0x84C0u + ZB_GL_TEX_UNITS) {
        const uint32_t unit = texture - 0x84C0u;
        if ((s->misc_known & MISC_ACTIVE_TEX) != 0u) {
            if (s->active_tex == unit) return;
            if (batch_active(s)) {
                struct zb_gl_batch_header* hdr = s->batch_ptr;
                if (hdr->pending_active_tex == 0u) {
                    /* Host already materialized the previous active_tex (via materialize or flush). */
                    s->emitted_active_tex = s->active_tex;
                    s->misc_known |= MISC_EMITTED_TEX;
                }
                s->active_tex = unit;
                if ((s->misc_known & MISC_EMITTED_TEX) != 0u && s->emitted_active_tex == unit) {
                    hdr->pending_active_tex = 0u;
                } else {
                    hdr->pending_active_tex = texture;
                }
                return;
            }
        } else if (batch_active(s)) {
            s->active_tex = unit;
            s->misc_known |= MISC_ACTIVE_TEX;
            s->misc_known &= ~MISC_EMITTED_TEX;
            s->batch_ptr->pending_active_tex = texture;
            return;
        }
        if (s->batch_ptr != 0) s->batch_ptr->pending_active_tex = 0u;
        __zb_svc_glActiveTexture(texture);
        s->active_tex = unit;
        s->emitted_active_tex = unit;
        s->misc_known |= (MISC_ACTIVE_TEX | MISC_EMITTED_TEX);
        return;
    }
    if (s != 0) {
        if (s->batch_ptr != 0) s->batch_ptr->pending_active_tex = 0u;
        s->misc_known &= ~(MISC_ACTIVE_TEX | MISC_EMITTED_TEX);
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_ACTIVE_TEXTURE, texture)) {
        __zb_svc_glActiveTexture(texture);
    }
}

__attribute__((visibility("default"))) void glBindBuffer(GLenum target, GLuint buffer) {
    struct GlTlsSlot* s = acquire_slot();
    const int idx = buffer_target_idx(target);
    if (s != 0 && idx >= 0) {
        if (idx == 0 && buffer != 0u) s->client_risk_flags |= CLIENT_RISK_EVER_BOUND_VBO;
        const uint32_t bit = 1u << (uint32_t)idx;
        if ((s->buf_known & bit) != 0u && s->buf[idx] == buffer) return;
        if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_BUFFER, target, buffer)) {
            __zb_svc_glBindBuffer(target, buffer);
        }
        s->buf[idx] = buffer;
        s->buf_known |= bit;
        return;
    }
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_BUFFER, target, buffer)) {
        __zb_svc_glBindBuffer(target, buffer);
    }
}

extern void __zb_svc_glBindBufferBase(GLenum target, GLuint index, GLuint buffer);
extern void __zb_svc_glBindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset,
                                       GLsizeiptr size);

__attribute__((visibility("default"))) void glBindBufferBase(GLenum target, GLuint index,
                                                             GLuint buffer) {
    struct GlTlsSlot* s = acquire_slot();
    const int idx = buffer_target_idx(target);
    if (s != 0 && idx >= 0) {
        s->buf[idx] = buffer;
        s->buf_known |= (1u << (uint32_t)idx);
    }
    if (batch_active(s) && batch_emit3(s, ZB_GL_OP_BIND_BUFFER_BASE, target, index, buffer)) {
        return;
    }
    __zb_svc_glBindBufferBase(target, index, buffer);
}

__attribute__((visibility("default"))) void glBindBufferRange(GLenum target, GLuint index,
                                                              GLuint buffer, GLintptr offset,
                                                              GLsizeiptr size) {
    struct GlTlsSlot* s = acquire_slot();
    const int idx = buffer_target_idx(target);
    if (s != 0 && idx >= 0) {
        s->buf[idx] = buffer;
        s->buf_known |= (1u << (uint32_t)idx);
    }
    if (batch_active(s) && offset >= 0 && size >= 0) {
        uint32_t* p = batch_reserve(s, ZB_GL_OP_BIND_BUFFER_RANGE, 5u);
        if (p != 0) {
            p[0] = target;
            p[1] = index;
            p[2] = buffer;
            p[3] = (uint32_t)offset;
            p[4] = (uint32_t)size;
            return;
        }
    }
    __zb_svc_glBindBufferRange(target, index, buffer, offset, size);
}

__attribute__((visibility("default"))) void glBindTexture(GLenum target, GLuint texture) {
    struct GlTlsSlot* s = acquire_slot();
    const int slot_idx = texture_target_idx(target);
    if (s != 0 && (s->misc_known & MISC_ACTIVE_TEX) != 0u && slot_idx >= 0) {
        const uint32_t unit = s->active_tex;
        const uint8_t bit = (uint8_t)(1u << (uint32_t)slot_idx);
        if ((s->tex_known[unit] & bit) != 0u && s->tex[unit][slot_idx] == texture) return;
        materialize_active_tex(s);
        if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_TEXTURE, target, texture)) {
            __zb_svc_glBindTexture(target, texture);
        }
        s->tex[unit][slot_idx] = texture;
        s->tex_known[unit] |= bit;
        return;
    }
    materialize_active_tex(s);
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_TEXTURE, target, texture)) {
        __zb_svc_glBindTexture(target, texture);
    }
}

__attribute__((visibility("default"))) void glUseProgram(GLuint program) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if ((s->misc_known & MISC_PROGRAM) != 0u && s->program == program) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_USE_PROGRAM, program)) {
            __zb_svc_glUseProgram(program);
        }
        s->program = program;
        s->misc_known |= MISC_PROGRAM;
        invalidate_uniform4_cache(s);
        return;
    }
    __zb_svc_glUseProgram(program);
}

static inline void vao_switch_state(struct GlTlsSlot* s, GLuint new_vao) {
    /* Save outgoing VAO's VBO/EBO/attrib-enable state only when the outgoing VAO ID is known. */
    if ((s->misc_known & MISC_VAO) != 0u) {
        const uint32_t old_vao = s->vao;
        int dst_idx = -1;
        for (uint32_t i = 0; i < ZB_GL_VAO_CACHE_SLOTS; ++i) {
            if (s->vao_cache[i].valid != 0u && s->vao_cache[i].vao == old_vao) {
                dst_idx = (int)i;
                break;
            }
            if (s->vao_cache[i].valid == 0u && dst_idx < 0) dst_idx = (int)i;
        }
        if (dst_idx < 0) {
            dst_idx = (int)s->vao_next;
            s->vao_next = (uint8_t)((s->vao_next + 1u) & (ZB_GL_VAO_CACHE_SLOTS - 1u));
            const struct GlVaoState* evicted = &s->vao_cache[dst_idx];
            if (evicted->valid != 0u &&
                (evicted->high_client_attrib != 0u ||
                 (evicted->attrib_enabled & evicted->client_attrib_mask) != 0u ||
                 (evicted->attrib_enabled & ~evicted->vbo_attrib_mask) != 0u)) {
                s->vao_ever_evicted_client = 1u;
            }
        }
        struct GlVaoState* out = &s->vao_cache[dst_idx];
        out->vao = old_vao;
        out->valid = 1u;
        out->ebo_known = (uint8_t)((s->buf_known >> 1) & 1u);
        out->high_client_attrib = (uint8_t)(s->high_client_attrib != 0u ? 1u : 0u);
        out->ebo = s->buf[1];
        out->attrib_known = s->attrib_known;
        out->attrib_enabled = s->attrib_enabled;
        out->vbo_attrib_mask = s->vbo_attrib_mask;
        out->client_attrib_mask = s->client_attrib_mask;
    }

    s->vao = new_vao;
    s->non_zero_vao = (new_vao != 0u) ? 1u : 0u;
    s->misc_known |= MISC_VAO;
    /* Dedup cache for glVertexAttribPointer always resets on VAO switch. */
    s->attrib_ptr_known = 0u;

    for (uint32_t i = 0; i < ZB_GL_VAO_CACHE_SLOTS; ++i) {
        const struct GlVaoState* in = &s->vao_cache[i];
        if (in->valid != 0u && in->vao == new_vao) {
            s->attrib_known = in->attrib_known;
            s->attrib_enabled = in->attrib_enabled;
            s->vbo_attrib_mask = in->vbo_attrib_mask;
            s->client_attrib_mask = in->client_attrib_mask;
            s->high_client_attrib = in->high_client_attrib;
            if (in->ebo_known != 0u) {
                s->buf[1] = in->ebo;
                s->buf_known |= (1u << 1);
            } else {
                s->buf_known &= ~(1u << 1);
            }
            return;
        }
    }
    s->buf_known &= ~(1u << 1);
    s->attrib_known = 0u;
    s->attrib_enabled = 0u;
    s->vbo_attrib_mask = 0u;
    s->client_attrib_mask = 0xFFFFFFFFu;
    s->high_client_attrib = s->vao_ever_evicted_client ? 1u : 0u;
    if ((s->client_risk_flags & CLIENT_RISK_EVER_CLIENT_PTR) != 0u ||
        __atomic_load_n(&g_ever_saw_client_attrib, __ATOMIC_RELAXED) != 0u) {
        s->client_risk_flags |= CLIENT_RISK_POST_RESET;
    }
}

__attribute__((visibility("default"))) void glBindVertexArray(GLuint array) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if ((s->misc_known & MISC_VAO) != 0u && s->vao == array) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_BIND_VAO, array)) {
            __zb_svc_glBindVertexArray(array);
        }
        vao_switch_state(s, array);
        return;
    }
    __zb_svc_glBindVertexArray(array);
}

__attribute__((visibility("default"))) void glBindVertexArrayOES(GLuint array) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if ((s->misc_known & MISC_VAO) != 0u && s->vao == array) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_BIND_VAO_OES, array)) {
            __zb_svc_glBindVertexArrayOES(array);
        }
        vao_switch_state(s, array);
        return;
    }
    __zb_svc_glBindVertexArrayOES(array);
}

__attribute__((visibility("default"))) void glBindFramebuffer(GLenum target, GLuint framebuffer) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if (target == 0x8D40u) { /* GL_FRAMEBUFFER */
            if ((s->misc_known & (MISC_FB_DRAW | MISC_FB_READ)) == (MISC_FB_DRAW | MISC_FB_READ) &&
                s->fb_draw == framebuffer && s->fb_read == framebuffer) {
                return;
            }
            if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_FRAMEBUFFER, target, framebuffer)) {
                __zb_svc_glBindFramebuffer(target, framebuffer);
            }
            s->fb_draw = framebuffer;
            s->fb_read = framebuffer;
            s->misc_known |= (MISC_FB_DRAW | MISC_FB_READ);
            return;
        }
        if (target == 0x8CA9u) { /* GL_DRAW_FRAMEBUFFER */
            if ((s->misc_known & MISC_FB_DRAW) != 0u && s->fb_draw == framebuffer) return;
            if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_FRAMEBUFFER, target, framebuffer)) {
                __zb_svc_glBindFramebuffer(target, framebuffer);
            }
            s->fb_draw = framebuffer;
            s->misc_known |= MISC_FB_DRAW;
            return;
        }
        if (target == 0x8CA8u) { /* GL_READ_FRAMEBUFFER */
            if ((s->misc_known & MISC_FB_READ) != 0u && s->fb_read == framebuffer) return;
            if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_FRAMEBUFFER, target, framebuffer)) {
                __zb_svc_glBindFramebuffer(target, framebuffer);
            }
            s->fb_read = framebuffer;
            s->misc_known |= MISC_FB_READ;
            return;
        }
    }
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BIND_FRAMEBUFFER, target, framebuffer)) {
        __zb_svc_glBindFramebuffer(target, framebuffer);
    }
}

/* GL_OES_framebuffer_object is the GLES 1 spelling of the same GLES 2 core call. It is a thin
 * wrapper on purpose: the generated alias thunk would jump straight to the host call and the
 * cache above would never learn about the new binding, so a later glBindFramebuffer could be
 * elided while the driver sits on a different framebuffer. */
__attribute__((visibility("default"))) void glBindFramebufferOES(GLenum target,
                                                                 GLuint framebuffer) {
    glBindFramebuffer(target, framebuffer);
}

__attribute__((visibility("default"))) void glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    __zb_svc_glDeleteBuffers(n, buffers);
    if (n > 0) {
        __atomic_fetch_add(&g_epochs.buf_delete_epoch, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_epochs.delete_epoch, 1u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("default"))) void glDeleteFramebuffers(GLsizei n,
                                                                 const GLuint* framebuffers) {
    __zb_svc_glDeleteFramebuffers(n, framebuffers);
    if (n > 0) {
        __atomic_fetch_add(&g_epochs.fbo_delete_epoch, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_epochs.delete_epoch, 1u, __ATOMIC_RELEASE);
    }
}

/* See glBindFramebufferOES: deleting through the ES1 name must bump the same delete epoch. */
__attribute__((visibility("default"))) void glDeleteFramebuffersOES(
    GLsizei n, const GLuint* framebuffers) {
    glDeleteFramebuffers(n, framebuffers);
}

__attribute__((visibility("default"))) void glDeleteTextures(GLsizei n, const GLuint* textures) {
    __zb_svc_glDeleteTextures(n, textures);
    if (n > 0) {
        __atomic_fetch_add(&g_epochs.tex_delete_epoch, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_epochs.delete_epoch, 1u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("default"))) void glDeleteProgram(GLuint program) {
    __zb_svc_glDeleteProgram(program);
    if (program != 0u) {
        __atomic_fetch_add(&g_epochs.prog_delete_epoch, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_epochs.delete_epoch, 1u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("default"))) void glDeleteVertexArrays(GLsizei n, const GLuint* arrays) {
    __zb_svc_glDeleteVertexArrays(n, arrays);
    if (n > 0) {
        __atomic_fetch_add(&g_epochs.vao_delete_epoch, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_epochs.delete_epoch, 1u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("default"))) void glDeleteVertexArraysOES(GLsizei n, const GLuint* arrays) {
    __zb_svc_glDeleteVertexArraysOES(n, arrays);
    if (n > 0) {
        __atomic_fetch_add(&g_epochs.vao_delete_epoch, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_epochs.delete_epoch, 1u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("default"))) void glEnableVertexAttribArray(GLuint index) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && index < 32u) {
        const uint32_t mask = 1u << index;
        if ((s->attrib_known & mask) != 0u && (s->attrib_enabled & mask) != 0u) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_ENABLE_ATTRIB, index)) {
            __zb_svc_glEnableVertexAttribArray(index);
        }
        s->attrib_known |= mask;
        s->attrib_enabled |= mask;
        return;
    }
    if (s != 0 && index >= 32u) s->high_client_attrib = 1u;
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_ENABLE_ATTRIB, index)) {
        __zb_svc_glEnableVertexAttribArray(index);
    }
}

__attribute__((visibility("default"))) void glDisableVertexAttribArray(GLuint index) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && index < 32u) {
        const uint32_t mask = 1u << index;
        if ((s->attrib_known & mask) != 0u && (s->attrib_enabled & mask) == 0u) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_DISABLE_ATTRIB, index)) {
            __zb_svc_glDisableVertexAttribArray(index);
        }
        s->attrib_known |= mask;
        s->attrib_enabled &= ~mask;
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_DISABLE_ATTRIB, index)) {
        __zb_svc_glDisableVertexAttribArray(index);
    }
}

__attribute__((visibility("default"))) void glVertexAttribPointer(GLuint index, GLint size,
                                                                  GLenum type,
                                                                  GLboolean normalized,
                                                                  GLsizei stride,
                                                                  const void* pointer) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && index < ZB_GL_ATTRIB_SLOTS && (s->buf_known & 1u) != 0u && s->buf[0] != 0u) {
        const uint32_t bit = 1u << index;
        const uint32_t buf = s->buf[0];
        const uint32_t norm = (normalized != 0u) ? 1u : 0u;
        const uint32_t ptr_u32 = (uint32_t)(uintptr_t)pointer;
        struct GlAttribPtr* ap = &s->attrib_ptr[index];
        if ((s->attrib_ptr_known & bit) != 0u && ap->buffer == buf && ap->size == size &&
            ap->type == type && ap->normalized == norm && ap->stride == stride &&
            ap->pointer == ptr_u32) {
            return;
        }
        if (!batch_active(s) ||
            !batch_emit6(s, ZB_GL_OP_VERTEX_ATTRIB_PTR, index, (uint32_t)size, type, norm,
                         (uint32_t)stride, ptr_u32)) {
            __zb_svc_glVertexAttribPointer(index, size, type, normalized, stride, pointer);
        }
        ap->buffer = buf;
        ap->size = size;
        ap->type = type;
        ap->normalized = norm;
        ap->stride = stride;
        ap->pointer = ptr_u32;
        s->attrib_ptr_known |= bit;
        s->vbo_attrib_mask |= bit;
        s->client_attrib_mask &= ~(1u << index);
        return;
    }
    if (s != 0) {
        if (((s->buf_known & 1u) != 0u && s->buf[0] == 0u) ||
            (s->client_risk_flags & CLIENT_RISK_EVER_BOUND_VBO) == 0u ||
            (uintptr_t)pointer >= 0x10000u) {
            s->client_risk_flags |= CLIENT_RISK_EVER_CLIENT_PTR;
            __atomic_store_n(&g_ever_saw_client_attrib, 1u, __ATOMIC_RELAXED);
            if (index < 32u) {
                __atomic_fetch_or(&g_ever_client_attrib_mask, 1u << index, __ATOMIC_RELAXED);
            } else {
                __atomic_store_n(&g_ever_high_client_attrib, 1u, __ATOMIC_RELAXED);
            }
        }
        if (index < ZB_GL_ATTRIB_SLOTS) s->attrib_ptr_known &= ~(1u << index);
        if (index < 32u) {
            s->vbo_attrib_mask &= ~(1u << index);
            s->client_attrib_mask |= (1u << index);
        } else {
            s->high_client_attrib = 1u;
        }
    }
    __zb_svc_glVertexAttribPointer(index, size, type, normalized, stride, pointer);
}

__attribute__((visibility("default"))) void glVertexAttribIPointer(GLuint index, GLint size,
                                                                   GLenum type, GLsizei stride,
                                                                   const void* pointer) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if (index < ZB_GL_ATTRIB_SLOTS) s->attrib_ptr_known &= ~(1u << index);
        if (index < ZB_GL_ATTRIB_SLOTS && (s->buf_known & 1u) != 0u && s->buf[0] != 0u) {
            s->vbo_attrib_mask |= (1u << index);
            s->client_attrib_mask &= ~(1u << index);
        } else {
            if (((s->buf_known & 1u) != 0u && s->buf[0] == 0u) ||
                (s->client_risk_flags & CLIENT_RISK_EVER_BOUND_VBO) == 0u ||
                (uintptr_t)pointer >= 0x10000u) {
                s->client_risk_flags |= CLIENT_RISK_EVER_CLIENT_PTR;
                __atomic_store_n(&g_ever_saw_client_attrib, 1u, __ATOMIC_RELAXED);
                if (index < 32u) {
                    __atomic_fetch_or(&g_ever_client_attrib_mask, 1u << index, __ATOMIC_RELAXED);
                } else {
                    __atomic_store_n(&g_ever_high_client_attrib, 1u, __ATOMIC_RELAXED);
                }
            }
            if (index < 32u) {
                s->vbo_attrib_mask &= ~(1u << index);
                s->client_attrib_mask |= (1u << index);
            } else {
                s->high_client_attrib = 1u;
            }
        }
    }
    __zb_svc_glVertexAttribIPointer(index, size, type, stride, pointer);
}

__attribute__((visibility("default"))) void glVertexAttribDivisor(GLuint index, GLuint divisor) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && batch_emit2(s, ZB_GL_OP_VERTEX_ATTRIB_DIVISOR, index, divisor)) {
        return;
    }
    __zb_svc_glVertexAttribDivisor(index, divisor);
}

__attribute__((visibility("default"))) void glUniform1i(GLint location, GLint v0) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && batch_emit2(s, ZB_GL_OP_UNIFORM_1I, (uint32_t)location, (uint32_t)v0)) {
        return;
    }
    __zb_svc_glUniform1i(location, v0);
}

__attribute__((visibility("default"))) void glUniform1fv(GLint location, GLsizei count,
                                                         const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 64 && value != 0) {
        const uint32_t n = (uint32_t)count;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_1FV, 2u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = n;
            copy_words_fast(&p[2], value, n);
            return;
        }
    }
    __zb_svc_glUniform1fv(location, count, value);
}

__attribute__((visibility("default"))) void glUniform3fv(GLint location, GLsizei count,
                                                         const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 128 && value != 0) {
        const uint32_t n = (uint32_t)count * 3u;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_3FV, 2u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = (uint32_t)count;
            copy_words_fast(&p[2], value, n);
            return;
        }
    }
    __zb_svc_glUniform3fv(location, count, value);
}

static inline uint32_t uniform4_slot_idx(uint32_t program, uint32_t location) {
    return ((program * 31u) ^ location) & (ZB_GL_UNIFORM4_SLOTS - 1u);
}

__attribute__((visibility("default"))) void glUniform4fv(GLint location, GLsizei count,
                                                         const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && value != 0) {
        if (count == 1 && location >= 0 && (s->misc_known & MISC_PROGRAM) != 0u &&
            s->program != 0u) {
            const uint32_t* src = (const uint32_t*)value;
            const uint32_t w0 = src[0];
            const uint32_t w1 = src[1];
            const uint32_t w2 = src[2];
            const uint32_t w3 = src[3];
            const uint32_t loc = (uint32_t)location;
            struct GlUniform4Entry* e = &s->uniform4_cache[uniform4_slot_idx(s->program, loc)];
            if (e->gen == s->uniform4_gen && e->program == s->program && e->location == loc &&
                e->v[0] == w0 && e->v[1] == w1 && e->v[2] == w2 && e->v[3] == w3) {
                return;
            }
            if (batch_active(s)) {
                uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_4FV, 6u);
                if (p != 0) {
                    p[0] = loc;
                    p[1] = 1u;
                    p[2] = w0;
                    p[3] = w1;
                    p[4] = w2;
                    p[5] = w3;
                    e->gen = s->uniform4_gen;
                    e->program = s->program;
                    e->location = loc;
                    e->v[0] = w0;
                    e->v[1] = w1;
                    e->v[2] = w2;
                    e->v[3] = w3;
                    return;
                }
            }
            __zb_svc_glUniform4fv(location, count, value);
            e->gen = s->uniform4_gen;
            e->program = s->program;
            e->location = loc;
            e->v[0] = w0;
            e->v[1] = w1;
            e->v[2] = w2;
            e->v[3] = w3;
            return;
        }
        if (count > 1) invalidate_uniform4_cache(s);
    }
    if (batch_active(s) && count >= 1 && count <= 256 && value != 0) {
        const uint32_t n = (uint32_t)count * 4u;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_4FV, 2u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = (uint32_t)count;
            copy_words_fast(&p[2], value, n);
            return;
        }
    }
    __zb_svc_glUniform4fv(location, count, value);
}

__attribute__((visibility("default"))) void glUniform2i(GLint location, GLint v0, GLint v1) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit3(s, ZB_GL_OP_UNIFORM_2I, (uint32_t)location, (uint32_t)v0, (uint32_t)v1)) {
        return;
    }
    __zb_svc_glUniform2i(location, v0, v1);
}

__attribute__((visibility("default"))) void glUniform2fv(GLint location, GLsizei count,
                                                         const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 64 && value != 0) {
        const uint32_t n = (uint32_t)count * 2u;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_2FV, 2u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = (uint32_t)count;
            copy_words_fast(&p[2], value, n);
            return;
        }
    }
    __zb_svc_glUniform2fv(location, count, value);
}

__attribute__((visibility("default"))) void glUniformMatrix3fv(GLint location, GLsizei count,
                                                               GLboolean transpose,
                                                               const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 64 && value != 0) {
        const uint32_t n = (uint32_t)count * 9u;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_MATRIX_3FV, 3u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = (uint32_t)count;
            p[2] = (transpose != 0u) ? 1u : 0u;
            copy_words_fast(&p[3], value, n);
            return;
        }
    }
    __zb_svc_glUniformMatrix3fv(location, count, transpose, value);
}

__attribute__((visibility("default"))) void glUniformMatrix4fv(GLint location, GLsizei count,
                                                               GLboolean transpose,
                                                               const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 64 && value != 0) {
        const uint32_t n = (uint32_t)count * 16u;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_MATRIX_4FV, 3u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = (uint32_t)count;
            p[2] = (transpose != 0u) ? 1u : 0u;
            copy_words_fast(&p[3], value, n);
            return;
        }
    }
    __zb_svc_glUniformMatrix4fv(location, count, transpose, value);
}

__attribute__((visibility("default"))) void glUniform3i(GLint location, GLint v0, GLint v1,
                                                        GLint v2) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit4(s, ZB_GL_OP_UNIFORM_3I, (uint32_t)location, (uint32_t)v0, (uint32_t)v1,
                    (uint32_t)v2)) {
        return;
    }
    __zb_svc_glUniform3i(location, v0, v1, v2);
}

__attribute__((visibility("default"))) void glUniform4i(GLint location, GLint v0, GLint v1,
                                                        GLint v2, GLint v3) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit5(s, ZB_GL_OP_UNIFORM_4I, (uint32_t)location, (uint32_t)v0, (uint32_t)v1,
                    (uint32_t)v2, (uint32_t)v3)) {
        return;
    }
    __zb_svc_glUniform4i(location, v0, v1, v2, v3);
}

__attribute__((visibility("default"))) void glUniform1iv(GLint location, GLsizei count,
                                                         const GLint* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 64 && value != 0) {
        const uint32_t n = (uint32_t)count;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_1IV, 2u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = n;
            copy_words_fast(&p[2], value, n);
            return;
        }
    }
    __zb_svc_glUniform1iv(location, count, value);
}

__attribute__((visibility("default"))) void glUniform1f(GLint location, GLfloat v0) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && batch_emit2(s, ZB_GL_OP_UNIFORM_1F, (uint32_t)location, f32_bits(v0))) {
        return;
    }
    __zb_svc_glUniform1f(location, v0);
}

__attribute__((visibility("default"))) void glUniform2f(GLint location, GLfloat v0, GLfloat v1) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit3(s, ZB_GL_OP_UNIFORM_2F, (uint32_t)location, f32_bits(v0), f32_bits(v1))) {
        return;
    }
    __zb_svc_glUniform2f(location, v0, v1);
}

__attribute__((visibility("default"))) void glUniform3f(GLint location, GLfloat v0, GLfloat v1,
                                                        GLfloat v2) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit4(s, ZB_GL_OP_UNIFORM_3F, (uint32_t)location, f32_bits(v0), f32_bits(v1),
                    f32_bits(v2))) {
        return;
    }
    __zb_svc_glUniform3f(location, v0, v1, v2);
}

__attribute__((visibility("default"))) void glUniform4f(GLint location, GLfloat v0, GLfloat v1,
                                                        GLfloat v2, GLfloat v3) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t w0 = f32_bits(v0);
    const uint32_t w1 = f32_bits(v1);
    const uint32_t w2 = f32_bits(v2);
    const uint32_t w3 = f32_bits(v3);
    struct GlUniform4Entry* e = (struct GlUniform4Entry*)0;
    const uint32_t loc = (uint32_t)location;
    if (s != 0 && location >= 0 && (s->misc_known & MISC_PROGRAM) != 0u && s->program != 0u) {
        e = &s->uniform4_cache[uniform4_slot_idx(s->program, loc)];
        if (e->gen == s->uniform4_gen && e->program == s->program && e->location == loc &&
            e->v[0] == w0 && e->v[1] == w1 && e->v[2] == w2 && e->v[3] == w3) {
            return;
        }
    }
    if (!batch_active(s) || !batch_emit5(s, ZB_GL_OP_UNIFORM_4F, loc, w0, w1, w2, w3)) {
        __zb_svc_glUniform4f(location, v0, v1, v2, v3);
    }
    if (e != 0) {
        e->gen = s->uniform4_gen;
        e->program = s->program;
        e->location = loc;
        e->v[0] = w0;
        e->v[1] = w1;
        e->v[2] = w2;
        e->v[3] = w3;
    }
}

__attribute__((visibility("default"))) void glUniformMatrix2fv(GLint location, GLsizei count,
                                                               GLboolean transpose,
                                                               const GLfloat* value) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && count >= 1 && count <= 16 && value != 0) {
        const uint32_t n = (uint32_t)count * 4u;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_UNIFORM_MATRIX_2FV, 3u + n);
        if (p != 0) {
            p[0] = (uint32_t)location;
            p[1] = (uint32_t)count;
            p[2] = (transpose != 0u) ? 1u : 0u;
            copy_words_fast(&p[3], value, n);
            return;
        }
    }
    __zb_svc_glUniformMatrix2fv(location, count, transpose, value);
}

static inline int can_batch_draw_state(struct GlTlsSlot* s) {
    if (!batch_active(s)) return 0;
    if (s->high_client_attrib != 0u || s->attrib_known == 0u) return 0;
    if ((s->attrib_enabled & ~s->attrib_known) != 0u) return 0;
    if ((s->attrib_enabled & s->client_attrib_mask) != 0u) return 0;
    if ((s->attrib_enabled & ~s->vbo_attrib_mask) != 0u) return 0;
    if (__builtin_expect((s->client_risk_flags & CLIENT_RISK_POST_RESET) != 0u, 0)) {
        /* Clear post-reset draw-batching block once every attrib index that ever held a client
         * pointer is known either disabled or bound to a non-zero VBO in the current VAO. */
        if (__atomic_load_n(&g_ever_high_client_attrib, __ATOMIC_RELAXED) != 0u) return 0;
        const uint32_t ever_mask = __atomic_load_n(&g_ever_client_attrib_mask, __ATOMIC_RELAXED);
        const uint32_t safe_mask = (s->attrib_known & ~s->attrib_enabled) | s->vbo_attrib_mask;
        if ((ever_mask & ~safe_mask) != 0u) return 0;
        s->client_risk_flags &= (uint8_t)~CLIENT_RISK_POST_RESET;
    }
    return 1;
}

__attribute__((visibility("default"))) void glDrawElements(GLenum mode, GLsizei count, GLenum type,
                                                           const void* indices) {
    struct GlTlsSlot* s = acquire_slot();
    if (can_batch_draw_state(s) && count >= 0 && (s->buf_known & (1u << 1)) != 0u &&
        s->buf[1] != 0u &&
        batch_emit4(s, ZB_GL_OP_DRAW_ELEMENTS, mode, (uint32_t)count, type,
                    (uint32_t)(uintptr_t)indices)) {
        return;
    }
    __zb_svc_glDrawElements(mode, count, type, indices);
}

__attribute__((visibility("default"))) void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    struct GlTlsSlot* s = acquire_slot();
    if (can_batch_draw_state(s) && first >= 0 && count >= 0 &&
        batch_emit3(s, ZB_GL_OP_DRAW_ARRAYS, mode, (uint32_t)first, (uint32_t)count)) {
        return;
    }
    __zb_svc_glDrawArrays(mode, first, count);
}

__attribute__((visibility("default"))) void glDrawArraysInstanced(GLenum mode, GLint first,
                                                                  GLsizei count,
                                                                  GLsizei instancecount) {
    struct GlTlsSlot* s = acquire_slot();
    if (can_batch_draw_state(s) && first >= 0 && count >= 0 && instancecount >= 0 &&
        batch_emit4(s, ZB_GL_OP_DRAW_ARRAYS_INSTANCED, mode, (uint32_t)first, (uint32_t)count,
                    (uint32_t)instancecount)) {
        return;
    }
    __zb_svc_glDrawArraysInstanced(mode, first, count, instancecount);
}

__attribute__((visibility("default"))) void glDrawElementsInstanced(GLenum mode, GLsizei count,
                                                                    GLenum type,
                                                                    const void* indices,
                                                                    GLsizei instancecount) {
    struct GlTlsSlot* s = acquire_slot();
    if (can_batch_draw_state(s) && count >= 0 && instancecount >= 0 &&
        (s->buf_known & (1u << 1)) != 0u && s->buf[1] != 0u &&
        batch_emit5(s, ZB_GL_OP_DRAW_ELEMENTS_INSTANCED, mode, (uint32_t)count, type,
                    (uint32_t)(uintptr_t)indices, (uint32_t)instancecount)) {
        return;
    }
    __zb_svc_glDrawElementsInstanced(mode, count, type, indices, instancecount);
}

__attribute__((visibility("default"))) void glBlendColor(GLfloat red, GLfloat green, GLfloat blue,
                                                         GLfloat alpha) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit4(s, ZB_GL_OP_BLEND_COLOR, f32_bits(red), f32_bits(green), f32_bits(blue),
                    f32_bits(alpha))) {
        return;
    }
    __zb_svc_glBlendColor(red, green, blue, alpha);
}

__attribute__((visibility("default"))) void glLineWidth(GLfloat width) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && width > 0.0f && batch_emit1(s, ZB_GL_OP_LINE_WIDTH, f32_bits(width))) {
        return;
    }
    __zb_svc_glLineWidth(width);
}

__attribute__((visibility("default"))) void glTexParameterf(GLenum target, GLenum pname,
                                                            GLfloat param) {
    struct GlTlsSlot* s = acquire_slot();
    materialize_active_tex(s);
    if (batch_active(s) && batch_emit3(s, ZB_GL_OP_TEX_PARAMETERF, target, pname, f32_bits(param))) {
        return;
    }
    __zb_svc_glTexParameterf(target, pname, param);
}

__attribute__((visibility("default"))) void glClear(GLbitfield mask) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && batch_emit1(s, ZB_GL_OP_CLEAR, mask)) {
        return;
    }
    __zb_svc_glClear(mask);
}

__attribute__((visibility("default"))) void glPolygonOffset(GLfloat factor, GLfloat units) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) &&
        batch_emit2(s, ZB_GL_OP_POLYGON_OFFSET, f32_bits(factor), f32_bits(units))) {
        return;
    }
    __zb_svc_glPolygonOffset(factor, units);
}

__attribute__((visibility("default"))) void glVertexAttrib4fv(GLuint index, const GLfloat* v) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && v != 0) {
        uint32_t* p = batch_reserve(s, ZB_GL_OP_VERTEX_ATTRIB_4FV, 5u);
        if (p != 0) {
            p[0] = index;
            p[1] = f32_bits(v[0]);
            p[2] = f32_bits(v[1]);
            p[3] = f32_bits(v[2]);
            p[4] = f32_bits(v[3]);
            return;
        }
    }
    __zb_svc_glVertexAttrib4fv(index, v);
}

__attribute__((visibility("default"))) void glInvalidateFramebuffer(GLenum target,
                                                                    GLsizei numAttachments,
                                                                    const GLenum* attachments) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && numAttachments >= 0 && numAttachments <= 8 &&
        (numAttachments == 0 || attachments != 0)) {
        const uint32_t n = (uint32_t)numAttachments;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_INVALIDATE_FRAMEBUFFER, 2u + n);
        if (p != 0) {
            p[0] = target;
            p[1] = n;
            for (uint32_t i = 0; i < n; ++i) p[2u + i] = attachments[i];
            return;
        }
    }
    __zb_svc_glInvalidateFramebuffer(target, numAttachments, attachments);
}

__attribute__((visibility("default"))) void glBindSampler(GLuint unit, GLuint sampler) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && batch_emit2(s, ZB_GL_OP_BIND_SAMPLER, unit, sampler)) {
        return;
    }
    __zb_svc_glBindSampler(unit, sampler);
}

__attribute__((visibility("default"))) void glBufferSubData(GLenum target, GLintptr offset,
                                                          GLsizeiptr size, const void* data) {
    struct GlTlsSlot* s = acquire_slot();
    if (batch_active(s) && offset >= 0 && size > 0 && size <= 1024 && data != 0) {
        const uint32_t bytes = (uint32_t)size;
        const uint32_t nwords = (bytes + 3u) >> 2;
        uint32_t* p = batch_reserve(s, ZB_GL_OP_BUFFER_SUB_DATA, 3u + nwords);
        if (p != 0) {
            p[0] = target;
            p[1] = (uint32_t)offset;
            p[2] = bytes;
            p[3u + nwords - 1u] = 0u;
            copy_bytes_fast(&p[3], data, bytes);
            return;
        }
    }
    __zb_svc_glBufferSubData(target, offset, size, data);
}

__attribute__((visibility("default"))) void glPixelStorei(GLenum pname, GLint param) {
    struct GlTlsSlot* s = acquire_slot();
    int idx = -1;
    if (pname == 0x0CF2u) idx = 0;      /* GL_UNPACK_ROW_LENGTH */
    else if (pname == 0x0D05u) idx = 1; /* GL_PACK_ALIGNMENT */
    else if (pname == 0x0CF5u) idx = 2; /* GL_UNPACK_ALIGNMENT */
    if (s != 0 && idx >= 0) {
        const uint32_t bit = 1u << (uint32_t)idx;
        if ((s->px_known & bit) != 0u && s->px_val[idx] == param) return;
        if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_PIXEL_STOREI, pname, (uint32_t)param)) {
            __zb_svc_glPixelStorei(pname, param);
        }
        s->px_val[idx] = param;
        s->px_known |= bit;
        return;
    }
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_PIXEL_STOREI, pname, (uint32_t)param)) {
        __zb_svc_glPixelStorei(pname, param);
    }
}

__attribute__((visibility("default"))) void glEnable(GLenum cap) {
    struct GlTlsSlot* s = acquire_slot();
    const int bit = cap_bit(cap);
    if (s != 0 && bit >= 0) {
        const uint32_t mask = 1u << (uint32_t)bit;
        if ((s->cap_known & mask) != 0u && (s->cap_val & mask) != 0u) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_ENABLE, cap)) {
            __zb_svc_glEnable(cap);
        }
        s->cap_known |= mask;
        s->cap_val |= mask;
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_ENABLE, cap)) {
        __zb_svc_glEnable(cap);
    }
}

__attribute__((visibility("default"))) void glDisable(GLenum cap) {
    struct GlTlsSlot* s = acquire_slot();
    const int bit = cap_bit(cap);
    if (s != 0 && bit >= 0) {
        const uint32_t mask = 1u << (uint32_t)bit;
        if ((s->cap_known & mask) != 0u && (s->cap_val & mask) == 0u) return;
        if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_DISABLE, cap)) {
            __zb_svc_glDisable(cap);
        }
        s->cap_known |= mask;
        s->cap_val &= ~mask;
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_DISABLE, cap)) {
        __zb_svc_glDisable(cap);
    }
}

__attribute__((visibility("default"))) void glDepthMask(GLboolean flag) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t v = (flag != 0u) ? 1u : 0u;
    if (s != 0 && (s->scalar_known & (1u << SCALAR_DEPTH_MASK)) != 0u &&
        s->scalar[SCALAR_DEPTH_MASK][0] == v) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_DEPTH_MASK, v)) {
        __zb_svc_glDepthMask(flag);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_DEPTH_MASK, v, 0u, 0u, 0u);
}

__attribute__((visibility("default"))) void glDepthFunc(GLenum func) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_DEPTH_FUNC)) != 0u &&
        s->scalar[SCALAR_DEPTH_FUNC][0] == func) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_DEPTH_FUNC, func)) {
        __zb_svc_glDepthFunc(func);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_DEPTH_FUNC, func, 0u, 0u, 0u);
}

__attribute__((visibility("default"))) void glCullFace(GLenum mode) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_CULL_FACE)) != 0u &&
        s->scalar[SCALAR_CULL_FACE][0] == mode) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_CULL_FACE, mode)) {
        __zb_svc_glCullFace(mode);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_CULL_FACE, mode, 0u, 0u, 0u);
}

__attribute__((visibility("default"))) void glFrontFace(GLenum mode) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_FRONT_FACE)) != 0u &&
        s->scalar[SCALAR_FRONT_FACE][0] == mode) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_FRONT_FACE, mode)) {
        __zb_svc_glFrontFace(mode);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_FRONT_FACE, mode, 0u, 0u, 0u);
}

__attribute__((visibility("default"))) void glBlendEquation(GLenum mode) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_BLEND_EQ)) != 0u &&
        s->scalar[SCALAR_BLEND_EQ][0] == mode && s->scalar[SCALAR_BLEND_EQ][1] == mode) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_BLEND_EQ, mode)) {
        __zb_svc_glBlendEquation(mode);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_BLEND_EQ, mode, mode, 0u, 0u);
}

/* ES1 spelling of glBlendEquation: goes through the cache so a later core call is still elided
 * only when the driver really holds this state. */
__attribute__((visibility("default"))) void glBlendEquationOES(GLenum mode) {
    glBlendEquation(mode);
}

__attribute__((visibility("default"))) void glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_BLEND_EQ)) != 0u &&
        s->scalar[SCALAR_BLEND_EQ][0] == modeRGB && s->scalar[SCALAR_BLEND_EQ][1] == modeAlpha) {
        return;
    }
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BLEND_EQ_SEP, modeRGB, modeAlpha)) {
        __zb_svc_glBlendEquationSeparate(modeRGB, modeAlpha);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_BLEND_EQ, modeRGB, modeAlpha, 0u, 0u);
}

__attribute__((visibility("default"))) void glBlendEquationSeparateOES(GLenum modeRGB,
                                                                       GLenum modeAlpha) {
    glBlendEquationSeparate(modeRGB, modeAlpha);
}

__attribute__((visibility("default"))) void glBlendFunc(GLenum sfactor, GLenum dfactor) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_BLEND_FUNC)) != 0u &&
        s->scalar[SCALAR_BLEND_FUNC][0] == sfactor && s->scalar[SCALAR_BLEND_FUNC][1] == dfactor &&
        s->scalar[SCALAR_BLEND_FUNC][2] == sfactor && s->scalar[SCALAR_BLEND_FUNC][3] == dfactor) {
        return;
    }
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_BLEND_FUNC, sfactor, dfactor)) {
        __zb_svc_glBlendFunc(sfactor, dfactor);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_BLEND_FUNC, sfactor, dfactor, sfactor, dfactor);
}

__attribute__((visibility("default"))) void glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa,
                                                                GLenum da) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && (s->scalar_known & (1u << SCALAR_BLEND_FUNC)) != 0u &&
        s->scalar[SCALAR_BLEND_FUNC][0] == sr && s->scalar[SCALAR_BLEND_FUNC][1] == dr &&
        s->scalar[SCALAR_BLEND_FUNC][2] == sa && s->scalar[SCALAR_BLEND_FUNC][3] == da) {
        return;
    }
    if (!batch_active(s) || !batch_emit4(s, ZB_GL_OP_BLEND_FUNC_SEP, sr, dr, sa, da)) {
        __zb_svc_glBlendFuncSeparate(sr, dr, sa, da);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_BLEND_FUNC, sr, dr, sa, da);
}

__attribute__((visibility("default"))) void glBlendFuncSeparateOES(GLenum sr, GLenum dr,
                                                                   GLenum sa, GLenum da) {
    glBlendFuncSeparate(sr, dr, sa, da);
}

__attribute__((visibility("default"))) void glColorMask(GLboolean r, GLboolean g, GLboolean b,
                                                        GLboolean a) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t wr = (r != 0u) ? 1u : 0u;
    const uint32_t wg = (g != 0u) ? 1u : 0u;
    const uint32_t wb = (b != 0u) ? 1u : 0u;
    const uint32_t wa = (a != 0u) ? 1u : 0u;
    if (s != 0 && (s->scalar_known & (1u << SCALAR_COLOR_MASK)) != 0u &&
        s->scalar[SCALAR_COLOR_MASK][0] == wr && s->scalar[SCALAR_COLOR_MASK][1] == wg &&
        s->scalar[SCALAR_COLOR_MASK][2] == wb && s->scalar[SCALAR_COLOR_MASK][3] == wa) {
        return;
    }
    if (!batch_active(s) || !batch_emit4(s, ZB_GL_OP_COLOR_MASK, wr, wg, wb, wa)) {
        __zb_svc_glColorMask(r, g, b, a);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_COLOR_MASK, wr, wg, wb, wa);
}

__attribute__((visibility("default"))) void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && w >= 0 && h >= 0 && (s->scalar_known & (1u << SCALAR_VIEWPORT)) != 0u &&
        s->scalar[SCALAR_VIEWPORT][0] == (uint32_t)x &&
        s->scalar[SCALAR_VIEWPORT][1] == (uint32_t)y &&
        s->scalar[SCALAR_VIEWPORT][2] == (uint32_t)w &&
        s->scalar[SCALAR_VIEWPORT][3] == (uint32_t)h) {
        return;
    }
    if (!(w >= 0 && h >= 0 && batch_active(s) &&
          batch_emit4(s, ZB_GL_OP_VIEWPORT, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h))) {
        __zb_svc_glViewport(x, y, w, h);
    }
    if (s != 0 && w >= 0 && h >= 0) {
        scalar_hit_or_store(s, SCALAR_VIEWPORT, (uint32_t)x, (uint32_t)y, (uint32_t)w,
                            (uint32_t)h);
    }
}

__attribute__((visibility("default"))) void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && w >= 0 && h >= 0 && (s->scalar_known & (1u << SCALAR_SCISSOR)) != 0u &&
        s->scalar[SCALAR_SCISSOR][0] == (uint32_t)x &&
        s->scalar[SCALAR_SCISSOR][1] == (uint32_t)y &&
        s->scalar[SCALAR_SCISSOR][2] == (uint32_t)w &&
        s->scalar[SCALAR_SCISSOR][3] == (uint32_t)h) {
        return;
    }
    if (!(w >= 0 && h >= 0 && batch_active(s) &&
          batch_emit4(s, ZB_GL_OP_SCISSOR, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h))) {
        __zb_svc_glScissor(x, y, w, h);
    }
    if (s != 0 && w >= 0 && h >= 0) {
        scalar_hit_or_store(s, SCALAR_SCISSOR, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h);
    }
}

__attribute__((visibility("default"))) void glDepthRangef(GLfloat n, GLfloat f) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t wn = f32_bits(n);
    const uint32_t wf = f32_bits(f);
    if (s != 0 && (s->scalar_known & (1u << SCALAR_DEPTH_RNG)) != 0u &&
        s->scalar[SCALAR_DEPTH_RNG][0] == wn && s->scalar[SCALAR_DEPTH_RNG][1] == wf) {
        return;
    }
    if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_DEPTH_RANGEF, wn, wf)) {
        __zb_svc_glDepthRangef(n, f);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_DEPTH_RNG, wn, wf, 0u, 0u);
}

__attribute__((visibility("default"))) void glClearColor(GLfloat r, GLfloat g, GLfloat b,
                                                         GLfloat a) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t wr = f32_bits(r);
    const uint32_t wg = f32_bits(g);
    const uint32_t wb = f32_bits(b);
    const uint32_t wa = f32_bits(a);
    if (s != 0 && (s->scalar_known & (1u << SCALAR_CLEAR_COL)) != 0u &&
        s->scalar[SCALAR_CLEAR_COL][0] == wr && s->scalar[SCALAR_CLEAR_COL][1] == wg &&
        s->scalar[SCALAR_CLEAR_COL][2] == wb && s->scalar[SCALAR_CLEAR_COL][3] == wa) {
        return;
    }
    if (!batch_active(s) || !batch_emit4(s, ZB_GL_OP_CLEAR_COLOR, wr, wg, wb, wa)) {
        __zb_svc_glClearColor(r, g, b, a);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_CLEAR_COL, wr, wg, wb, wa);
}

__attribute__((visibility("default"))) void glClearDepthf(GLfloat d) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t wd = f32_bits(d);
    if (s != 0 && (s->scalar_known & (1u << SCALAR_CLEAR_DEPTH)) != 0u &&
        s->scalar[SCALAR_CLEAR_DEPTH][0] == wd) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_CLEAR_DEPTHF, wd)) {
        __zb_svc_glClearDepthf(d);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_CLEAR_DEPTH, wd, 0u, 0u, 0u);
}

__attribute__((visibility("default"))) void glClearStencil(GLint stencil) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t ws = (uint32_t)stencil;
    if (s != 0 && (s->scalar_known & (1u << SCALAR_CLEAR_STENCIL)) != 0u &&
        s->scalar[SCALAR_CLEAR_STENCIL][0] == ws) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_CLEAR_STENCIL, ws)) {
        __zb_svc_glClearStencil(stencil);
    }
    if (s != 0) scalar_hit_or_store(s, SCALAR_CLEAR_STENCIL, ws, 0u, 0u, 0u);
}

__attribute__((visibility("default"))) void glTexParameteri(GLenum target, GLenum pname,
                                                            GLint param) {
    struct GlTlsSlot* s = acquire_slot();
    materialize_active_tex(s);
    if (batch_active(s) &&
        batch_emit3(s, ZB_GL_OP_TEX_PARAMETERI, target, pname, (uint32_t)param)) {
        return;
    }
    __zb_svc_glTexParameteri(target, pname, param);
}

__attribute__((visibility("default"))) void glStencilMask(GLuint mask) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && scalar_matches(s, SCALAR_STENCIL_MASK_F, mask, 0u, 0u) &&
        scalar_matches(s, SCALAR_STENCIL_MASK_B, mask, 0u, 0u)) {
        return;
    }
    if (!batch_active(s) || !batch_emit1(s, ZB_GL_OP_STENCIL_MASK, mask)) {
        __zb_svc_glStencilMask(mask);
    }
    if (s != 0) {
        scalar_hit_or_store(s, SCALAR_STENCIL_MASK_F, mask, 0u, 0u, 0u);
        scalar_hit_or_store(s, SCALAR_STENCIL_MASK_B, mask, 0u, 0u, 0u);
    }
}

__attribute__((visibility("default"))) void glStencilMaskSeparate(GLenum face, GLuint mask) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if (face == 0x0404u) {
            if (scalar_matches(s, SCALAR_STENCIL_MASK_F, mask, 0u, 0u)) return;
            if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_STENCIL_MASK_SEP, face, mask)) {
                __zb_svc_glStencilMaskSeparate(face, mask);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_MASK_F, mask, 0u, 0u, 0u);
            return;
        }
        if (face == 0x0405u) {
            if (scalar_matches(s, SCALAR_STENCIL_MASK_B, mask, 0u, 0u)) return;
            if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_STENCIL_MASK_SEP, face, mask)) {
                __zb_svc_glStencilMaskSeparate(face, mask);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_MASK_B, mask, 0u, 0u, 0u);
            return;
        }
        if (face == 0x0408u) {
            if (scalar_matches(s, SCALAR_STENCIL_MASK_F, mask, 0u, 0u) &&
                scalar_matches(s, SCALAR_STENCIL_MASK_B, mask, 0u, 0u)) {
                return;
            }
            if (!batch_active(s) || !batch_emit2(s, ZB_GL_OP_STENCIL_MASK_SEP, face, mask)) {
                __zb_svc_glStencilMaskSeparate(face, mask);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_MASK_F, mask, 0u, 0u, 0u);
            scalar_hit_or_store(s, SCALAR_STENCIL_MASK_B, mask, 0u, 0u, 0u);
            return;
        }
    }
    __zb_svc_glStencilMaskSeparate(face, mask);
}

__attribute__((visibility("default"))) void glStencilFunc(GLenum func, GLint ref, GLuint mask) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t r = (uint32_t)ref;
    if (s != 0 && scalar_matches(s, SCALAR_STENCIL_FUNC_F, func, r, mask) &&
        scalar_matches(s, SCALAR_STENCIL_FUNC_B, func, r, mask)) {
        return;
    }
    if (!batch_active(s) || !batch_emit3(s, ZB_GL_OP_STENCIL_FUNC, func, r, mask)) {
        __zb_svc_glStencilFunc(func, ref, mask);
    }
    if (s != 0) {
        scalar_hit_or_store(s, SCALAR_STENCIL_FUNC_F, func, r, mask, 0u);
        scalar_hit_or_store(s, SCALAR_STENCIL_FUNC_B, func, r, mask, 0u);
    }
}

__attribute__((visibility("default"))) void glStencilFuncSeparate(GLenum face, GLenum func,
                                                                  GLint ref, GLuint mask) {
    struct GlTlsSlot* s = acquire_slot();
    const uint32_t r = (uint32_t)ref;
    if (s != 0) {
        if (face == 0x0404u) {
            if (scalar_matches(s, SCALAR_STENCIL_FUNC_F, func, r, mask)) return;
            if (!batch_active(s) || !batch_emit4(s, ZB_GL_OP_STENCIL_FUNC_SEP, face, func, r, mask)) {
                __zb_svc_glStencilFuncSeparate(face, func, ref, mask);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_FUNC_F, func, r, mask, 0u);
            return;
        }
        if (face == 0x0405u) {
            if (scalar_matches(s, SCALAR_STENCIL_FUNC_B, func, r, mask)) return;
            if (!batch_active(s) || !batch_emit4(s, ZB_GL_OP_STENCIL_FUNC_SEP, face, func, r, mask)) {
                __zb_svc_glStencilFuncSeparate(face, func, ref, mask);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_FUNC_B, func, r, mask, 0u);
            return;
        }
        if (face == 0x0408u) {
            if (scalar_matches(s, SCALAR_STENCIL_FUNC_F, func, r, mask) &&
                scalar_matches(s, SCALAR_STENCIL_FUNC_B, func, r, mask)) {
                return;
            }
            if (!batch_active(s) || !batch_emit4(s, ZB_GL_OP_STENCIL_FUNC_SEP, face, func, r, mask)) {
                __zb_svc_glStencilFuncSeparate(face, func, ref, mask);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_FUNC_F, func, r, mask, 0u);
            scalar_hit_or_store(s, SCALAR_STENCIL_FUNC_B, func, r, mask, 0u);
            return;
        }
    }
    __zb_svc_glStencilFuncSeparate(face, func, ref, mask);
}

__attribute__((visibility("default"))) void glStencilOp(GLenum fail, GLenum zfail, GLenum zpass) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0 && scalar_matches(s, SCALAR_STENCIL_OP_F, fail, zfail, zpass) &&
        scalar_matches(s, SCALAR_STENCIL_OP_B, fail, zfail, zpass)) {
        return;
    }
    if (!batch_active(s) || !batch_emit3(s, ZB_GL_OP_STENCIL_OP, fail, zfail, zpass)) {
        __zb_svc_glStencilOp(fail, zfail, zpass);
    }
    if (s != 0) {
        scalar_hit_or_store(s, SCALAR_STENCIL_OP_F, fail, zfail, zpass, 0u);
        scalar_hit_or_store(s, SCALAR_STENCIL_OP_B, fail, zfail, zpass, 0u);
    }
}

__attribute__((visibility("default"))) void glStencilOpSeparate(GLenum face, GLenum sfail,
                                                                GLenum dpfail, GLenum dppass) {
    struct GlTlsSlot* s = acquire_slot();
    if (s != 0) {
        if (face == 0x0404u) {
            if (scalar_matches(s, SCALAR_STENCIL_OP_F, sfail, dpfail, dppass)) return;
            if (!batch_active(s) ||
                !batch_emit4(s, ZB_GL_OP_STENCIL_OP_SEP, face, sfail, dpfail, dppass)) {
                __zb_svc_glStencilOpSeparate(face, sfail, dpfail, dppass);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_OP_F, sfail, dpfail, dppass, 0u);
            return;
        }
        if (face == 0x0405u) {
            if (scalar_matches(s, SCALAR_STENCIL_OP_B, sfail, dpfail, dppass)) return;
            if (!batch_active(s) ||
                !batch_emit4(s, ZB_GL_OP_STENCIL_OP_SEP, face, sfail, dpfail, dppass)) {
                __zb_svc_glStencilOpSeparate(face, sfail, dpfail, dppass);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_OP_B, sfail, dpfail, dppass, 0u);
            return;
        }
        if (face == 0x0408u) {
            if (scalar_matches(s, SCALAR_STENCIL_OP_F, sfail, dpfail, dppass) &&
                scalar_matches(s, SCALAR_STENCIL_OP_B, sfail, dpfail, dppass)) {
                return;
            }
            if (!batch_active(s) ||
                !batch_emit4(s, ZB_GL_OP_STENCIL_OP_SEP, face, sfail, dpfail, dppass)) {
                __zb_svc_glStencilOpSeparate(face, sfail, dpfail, dppass);
            }
            scalar_hit_or_store(s, SCALAR_STENCIL_OP_F, sfail, dpfail, dppass, 0u);
            scalar_hit_or_store(s, SCALAR_STENCIL_OP_B, sfail, dpfail, dppass, 0u);
            return;
        }
    }
    __zb_svc_glStencilOpSeparate(face, sfail, dpfail, dppass);
}
