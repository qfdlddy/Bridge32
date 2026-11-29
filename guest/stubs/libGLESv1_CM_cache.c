/* Guest-side per-thread void-command batching compiled into libGLESv1_CM.so (-nostdlib).
 * High-frequency GLES 1.1 fixed-function void calls (matrix stack, transforms, client array
 * pointers, client states, and shared texture/enable/clear calls) append directly into the
 * per-thread zb_gl_batch_header without trapping; HostGl drains the batch automatically before
 * any unbatched GL/EGL call (such as glDrawArrays, glDrawElements, glIsTexture, or eglSwapBuffers)
 * or when the buffer fills. */

#include <stdint.h>

#include "zb/library_protocol.h"

typedef uint8_t GLubyte;
typedef uint32_t GLenum;
typedef uint32_t GLuint;
typedef uint32_t GLbitfield;
typedef int32_t GLint;
typedef int32_t GLsizei;
typedef float GLfloat;

#define ZB_GL1_TLS_SLOTS 32u

/* Raw SVC thunks generated in guest/stubs/gen/libGLESv1_CM.S. */
extern void __zb_svc_glPushMatrix(void);
extern void __zb_svc_glPopMatrix(void);
extern void __zb_svc_glLoadIdentity(void);
extern void __zb_svc_glMatrixMode(GLenum mode);
extern void __zb_svc_glMultMatrixf(const GLfloat* m);
extern void __zb_svc_glLoadMatrixf(const GLfloat* m);
extern void __zb_svc_glTranslatef(GLfloat x, GLfloat y, GLfloat z);
extern void __zb_svc_glScalef(GLfloat x, GLfloat y, GLfloat z);
extern void __zb_svc_glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z);
extern void __zb_svc_glEnableClientState(GLenum array);
extern void __zb_svc_glDisableClientState(GLenum array);
extern void __zb_svc_glColor4f(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
extern void __zb_svc_glColor4ub(GLubyte red, GLubyte green, GLubyte blue, GLubyte alpha);
extern void __zb_svc_glClientActiveTexture(GLenum texture);
extern void __zb_svc_glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* ptr);
extern void __zb_svc_glColorPointer(GLint size, GLenum type, GLsizei stride, const void* ptr);
extern void __zb_svc_glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void* ptr);
extern void __zb_svc_glNormalPointer(GLenum type, GLsizei stride, const void* ptr);
extern void __zb_svc_glBindTexture(GLenum target, GLuint texture);
extern void __zb_svc_glEnable(GLenum cap);
extern void __zb_svc_glDisable(GLenum cap);
extern void __zb_svc_glClear(GLbitfield mask);

struct Gl1TlsSlot {
    uint32_t tag;
    uint32_t batch_registered;
    uint32_t pad0;
    uint32_t pad1;
    struct zb_gl_batch_header* batch_ptr;
    struct zb_gl_batch_header batch;
};

static struct Gl1TlsSlot g_gl1_slots[ZB_GL1_TLS_SLOTS];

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

static struct zb_gl_batch_header* current_batch(struct Gl1TlsSlot** slot_out) {
    const uint32_t tp = read_tpidruro();
    if (__builtin_expect(tp == 0u, 0)) return 0;

    struct Gl1TlsSlot* s = 0;
    const uint32_t start = (tp >> 6) & (ZB_GL1_TLS_SLOTS - 1u);
    for (uint32_t i = 0; i < ZB_GL1_TLS_SLOTS; ++i) {
        struct Gl1TlsSlot* cand = &g_gl1_slots[(start + i) & (ZB_GL1_TLS_SLOTS - 1u)];
        if (__atomic_load_n(&cand->tag, __ATOMIC_RELAXED) == tp) {
            s = cand;
            break;
        }
    }
    if (__builtin_expect(s == 0, 0)) {
        for (uint32_t i = 0; i < ZB_GL1_TLS_SLOTS; ++i) {
            struct Gl1TlsSlot* cand = &g_gl1_slots[(start + i) & (ZB_GL1_TLS_SLOTS - 1u)];
            uint32_t zero = 0u;
            if (__atomic_compare_exchange_n(&cand->tag, &zero, tp, 0, __ATOMIC_ACQ_REL,
                                            __ATOMIC_RELAXED)) {
                cand->batch_registered = 0u;
                cand->batch_ptr = &cand->batch;
                s = cand;
                break;
            }
        }
        if (s == 0) return 0;
    }
    if (__builtin_expect(s->batch_registered == 0u, 0)) {
        s->batch.count = 0u;
        s->batch.used_words = 0u;
        s->batch.disabled = 0u;
        s->batch_ptr = &s->batch;
        if (register_batch_svc(&s->batch, &s->tag, &s->batch_ptr) != 0u) {
            s->batch.disabled = 1u;
        }
        s->batch_registered = 1u;
    }
    *slot_out = s;
    struct zb_gl_batch_header* hdr = s->batch_ptr;
    if (__builtin_expect(hdr == 0 || hdr->disabled != 0u, 0)) return 0;
    return hdr;
}

static uint32_t* batch_reserve(uint32_t op, uint32_t nwords) {
    struct Gl1TlsSlot* s = 0;
    struct zb_gl_batch_header* hdr = current_batch(&s);
    if (__builtin_expect(hdr == 0, 0)) return 0;
    const uint32_t need = 1u + nwords;
    if (__builtin_expect(hdr->used_words + need > ZB_GL_BATCH_WORDS, 0)) {
        batch_flush_svc();
        if (__builtin_expect(hdr->used_words + need > ZB_GL_BATCH_WORDS, 0)) {
            if (register_batch_svc(&s->batch, &s->tag, &s->batch_ptr) == 0u) {
                hdr = s->batch_ptr;
                batch_flush_svc();
            }
            if (hdr->used_words + need > ZB_GL_BATCH_WORDS) {
                hdr->count = 0u;
                hdr->used_words = 0u;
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

void glPushMatrix(void) {
    if (batch_reserve(ZB_GL_OP_GL1_PUSH_MATRIX, 0u) != 0) return;
    __zb_svc_glPushMatrix();
}

void glPopMatrix(void) {
    if (batch_reserve(ZB_GL_OP_GL1_POP_MATRIX, 0u) != 0) return;
    __zb_svc_glPopMatrix();
}

void glLoadIdentity(void) {
    if (batch_reserve(ZB_GL_OP_GL1_LOAD_IDENTITY, 0u) != 0) return;
    __zb_svc_glLoadIdentity();
}

void glMatrixMode(GLenum mode) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_MATRIX_MODE, 1u);
    if (dst != 0) {
        dst[0] = mode;
        return;
    }
    __zb_svc_glMatrixMode(mode);
}

void glMultMatrixf(const GLfloat* m) {
    if (__builtin_expect(m != 0, 1)) {
        uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_MULT_MATRIXF, 16u);
        if (dst != 0) {
            const uint32_t* src = (const uint32_t*)m;
            for (uint32_t i = 0; i < 16u; ++i) dst[i] = src[i];
            return;
        }
    }
    __zb_svc_glMultMatrixf(m);
}

void glLoadMatrixf(const GLfloat* m) {
    if (__builtin_expect(m != 0, 1)) {
        uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_LOAD_MATRIXF, 16u);
        if (dst != 0) {
            const uint32_t* src = (const uint32_t*)m;
            for (uint32_t i = 0; i < 16u; ++i) dst[i] = src[i];
            return;
        }
    }
    __zb_svc_glLoadMatrixf(m);
}

void glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_TRANSLATEF, 3u);
    if (dst != 0) {
        dst[0] = f32_bits(x);
        dst[1] = f32_bits(y);
        dst[2] = f32_bits(z);
        return;
    }
    __zb_svc_glTranslatef(x, y, z);
}

void glScalef(GLfloat x, GLfloat y, GLfloat z) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_SCALEF, 3u);
    if (dst != 0) {
        dst[0] = f32_bits(x);
        dst[1] = f32_bits(y);
        dst[2] = f32_bits(z);
        return;
    }
    __zb_svc_glScalef(x, y, z);
}

void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_ROTATEF, 4u);
    if (dst != 0) {
        dst[0] = f32_bits(angle);
        dst[1] = f32_bits(x);
        dst[2] = f32_bits(y);
        dst[3] = f32_bits(z);
        return;
    }
    __zb_svc_glRotatef(angle, x, y, z);
}

void glEnableClientState(GLenum array) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_ENABLE_CLIENT_STATE, 1u);
    if (dst != 0) {
        dst[0] = array;
        return;
    }
    __zb_svc_glEnableClientState(array);
}

void glDisableClientState(GLenum array) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_DISABLE_CLIENT_STATE, 1u);
    if (dst != 0) {
        dst[0] = array;
        return;
    }
    __zb_svc_glDisableClientState(array);
}

void glColor4f(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_COLOR_4F, 4u);
    if (dst != 0) {
        dst[0] = f32_bits(red);
        dst[1] = f32_bits(green);
        dst[2] = f32_bits(blue);
        dst[3] = f32_bits(alpha);
        return;
    }
    __zb_svc_glColor4f(red, green, blue, alpha);
}

void glColor4ub(GLubyte red, GLubyte green, GLubyte blue, GLubyte alpha) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_COLOR_4UB, 4u);
    if (dst != 0) {
        dst[0] = red;
        dst[1] = green;
        dst[2] = blue;
        dst[3] = alpha;
        return;
    }
    __zb_svc_glColor4ub(red, green, blue, alpha);
}

void glClientActiveTexture(GLenum texture) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_CLIENT_ACTIVE_TEXTURE, 1u);
    if (dst != 0) {
        dst[0] = texture;
        return;
    }
    __zb_svc_glClientActiveTexture(texture);
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* ptr) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_VERTEX_PTR, 4u);
    if (dst != 0) {
        dst[0] = (uint32_t)size;
        dst[1] = type;
        dst[2] = (uint32_t)stride;
        dst[3] = (uint32_t)(uintptr_t)ptr;
        return;
    }
    __zb_svc_glVertexPointer(size, type, stride, ptr);
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const void* ptr) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_COLOR_PTR, 4u);
    if (dst != 0) {
        dst[0] = (uint32_t)size;
        dst[1] = type;
        dst[2] = (uint32_t)stride;
        dst[3] = (uint32_t)(uintptr_t)ptr;
        return;
    }
    __zb_svc_glColorPointer(size, type, stride, ptr);
}

void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void* ptr) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_TEXCOORD_PTR, 4u);
    if (dst != 0) {
        dst[0] = (uint32_t)size;
        dst[1] = type;
        dst[2] = (uint32_t)stride;
        dst[3] = (uint32_t)(uintptr_t)ptr;
        return;
    }
    __zb_svc_glTexCoordPointer(size, type, stride, ptr);
}

void glNormalPointer(GLenum type, GLsizei stride, const void* ptr) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_GL1_NORMAL_PTR, 3u);
    if (dst != 0) {
        dst[0] = type;
        dst[1] = (uint32_t)stride;
        dst[2] = (uint32_t)(uintptr_t)ptr;
        return;
    }
    __zb_svc_glNormalPointer(type, stride, ptr);
}

void glBindTexture(GLenum target, GLuint texture) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_BIND_TEXTURE, 2u);
    if (dst != 0) {
        dst[0] = target;
        dst[1] = texture;
        return;
    }
    __zb_svc_glBindTexture(target, texture);
}

void glEnable(GLenum cap) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_ENABLE, 1u);
    if (dst != 0) {
        dst[0] = cap;
        return;
    }
    __zb_svc_glEnable(cap);
}

void glDisable(GLenum cap) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_DISABLE, 1u);
    if (dst != 0) {
        dst[0] = cap;
        return;
    }
    __zb_svc_glDisable(cap);
}

void glClear(GLbitfield mask) {
    uint32_t* dst = batch_reserve(ZB_GL_OP_CLEAR, 1u);
    if (dst != 0) {
        dst[0] = mask;
        return;
    }
    __zb_svc_glClear(mask);
}
