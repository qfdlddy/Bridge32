#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

#include "zb/host_gl.h"

namespace zb {

struct GlPixelStore {
    GLint alignment = 4;
    GLint row_length = 0;
    GLint skip_rows = 0;
    GLint skip_pixels = 0;
    GLint image_height = 0;
    GLint skip_images = 0;
};

// Context-owned GL state partitioned per EGLContext so switching contexts via eglMakeCurrent
// never leaks VBO/EBO/PBO/VAO/pixel-store/attribute state between contexts.
struct GlContextState {
    static constexpr std::size_t kFastAttributeCount = 16;
    static constexpr std::size_t kGl1TexCoordUnits = 16;
    static constexpr std::size_t kArrayBufferIndex = 0;
    static constexpr std::size_t kElementArrayBufferIndex = 1;
    static constexpr std::size_t kPixelPackBufferIndex = 2;
    static constexpr std::size_t kPixelUnpackBufferIndex = 3;

    struct Attribute {
        bool defined = false;
        bool enabled = false;
        GLint size = 4;
        GLenum type = 0x1406;
        GLboolean normalized = 0;
        GLsizei stride = 0;
        std::uint32_t guest_pointer = 0;
        GLuint buffer = 0;
        GLuint divisor = 0;
        // GLES 3.0 glVertexAttribIPointer: the attribute must be re-issued through the integer
        // entry point when its client array is materialized.
        bool integer = false;
    };

    struct VaoAttributes {
        std::array<Attribute, kFastAttributeCount> fast_attributes{};
        std::unordered_map<GLuint, Attribute> overflow_attributes;
        std::uint16_t fast_client_mask = 0;
        std::uint32_t overflow_client_count = 0;
    };

    struct Gl1ClientArray {
        bool defined = false;
        bool enabled = false;
        GLint size = 4;
        GLenum type = 0x1406;
        GLsizei stride = 0;
        std::uint32_t guest_pointer = 0;
        GLuint buffer = 0;
    };

    GlPixelStore pack_store{};
    GlPixelStore unpack_store{};
    GLuint array_buffer = 0;
    GLuint element_array_buffer = 0;
    GLuint pixel_pack_buffer = 0;
    GLuint pixel_unpack_buffer = 0;
    std::array<GLuint, 8> bound_buffers{};
    std::uint8_t known_bindings = 0;

    GLuint current_vao = 0;
    GLuint vao0_ebo = 0;
    std::unordered_map<GLuint, GLuint> vao_element_buffers;
    std::unordered_map<GLuint, VaoAttributes> vao_attributes;
    std::array<Attribute, kFastAttributeCount> fast_attributes{};
    std::unordered_map<GLuint, Attribute> overflow_attributes;
    std::uint16_t fast_client_mask = 0;
    std::uint32_t overflow_client_count = 0;
    std::unordered_map<GLuint, std::unordered_map<GLint, std::uint64_t>> uniforms;

    // GLES 1.1 client arrays (vertex/normal/color/point-size + per-unit texcoord).
    GLuint gl1_client_active_tex = 0;
    Gl1ClientArray gl1_vertex{false, false, 4, 0x1406, 0, 0, 0};
    Gl1ClientArray gl1_normal{false, false, 3, 0x1406, 0, 0, 0};
    Gl1ClientArray gl1_color{false, false, 4, 0x1406, 0, 0, 0};
    Gl1ClientArray gl1_point_size{false, false, 1, 0x1406, 0, 0, 0};
    std::array<Gl1ClientArray, kGl1TexCoordUnits> gl1_texcoords{};
    std::uint32_t gl1_client_mask = 0;

    void switch_vao_attributes(GLuint next_vao, bool save_current = true) {
        if (next_vao == current_vao && save_current) return;
        if (save_current) {
            VaoAttributes& saved = vao_attributes[current_vao];
            saved.fast_attributes = fast_attributes;
            saved.overflow_attributes = std::move(overflow_attributes);
            saved.fast_client_mask = fast_client_mask;
            saved.overflow_client_count = overflow_client_count;
        }
        current_vao = next_vao;
        const auto found = vao_attributes.find(next_vao);
        if (found != vao_attributes.end()) {
            fast_attributes = found->second.fast_attributes;
            overflow_attributes = found->second.overflow_attributes;
            fast_client_mask = found->second.fast_client_mask;
            overflow_client_count = found->second.overflow_client_count;
        } else {
            fast_attributes = {};
            overflow_attributes.clear();
            fast_client_mask = 0;
            overflow_client_count = 0;
        }
    }

    static bool is_client_array(const Attribute& attr) {
        return attr.enabled && attr.defined && attr.buffer == 0;
    }

    static bool is_gl1_client_array(const Gl1ClientArray& arr) {
        return arr.enabled && arr.buffer == 0;
    }

    Attribute& attribute_mut(GLuint index) {
        if (index < kFastAttributeCount) return fast_attributes[index];
        return overflow_attributes[index];
    }

    const Attribute* find_attribute(GLuint index) const {
        if (index < kFastAttributeCount) return &fast_attributes[index];
        const auto found = overflow_attributes.find(index);
        return found == overflow_attributes.end() ? nullptr : &found->second;
    }

    void refresh_client_flag(GLuint index, const Attribute& attr) {
        const bool active = is_client_array(attr);
        if (index < kFastAttributeCount) {
            const std::uint16_t bit = static_cast<std::uint16_t>(1u << index);
            if (active) {
                fast_client_mask |= bit;
            } else {
                fast_client_mask &= static_cast<std::uint16_t>(~bit);
            }
            return;
        }
        std::uint32_t count = 0;
        for (const auto& [_, entry] : overflow_attributes) {
            if (is_client_array(entry)) ++count;
        }
        overflow_client_count = count;
    }

    void refresh_gl1_client_mask() {
        std::uint32_t mask = 0;
        if (is_gl1_client_array(gl1_vertex)) mask |= (1u << 0);
        if (is_gl1_client_array(gl1_normal)) mask |= (1u << 1);
        if (is_gl1_client_array(gl1_color)) mask |= (1u << 2);
        if (is_gl1_client_array(gl1_point_size)) mask |= (1u << 3);
        for (std::size_t u = 0; u < kGl1TexCoordUnits; ++u) {
            if (is_gl1_client_array(gl1_texcoords[u])) mask |= (1u << (4u + u));
        }
        gl1_client_mask = mask;
    }

    bool has_client_arrays() const {
        return fast_client_mask != 0 || overflow_client_count != 0 || gl1_client_mask != 0;
    }

    void sync_legacy_binding_fields() {
        array_buffer = bound_buffers[kArrayBufferIndex];
        element_array_buffer = bound_buffers[kElementArrayBufferIndex];
        pixel_pack_buffer = bound_buffers[kPixelPackBufferIndex];
        pixel_unpack_buffer = bound_buffers[kPixelUnpackBufferIndex];
    }
};

inline int gl_buffer_target_index(GLenum target) {
    switch (target) {
    case 0x8892: return 0;  // GL_ARRAY_BUFFER
    case 0x8893: return 1;  // GL_ELEMENT_ARRAY_BUFFER
    case 0x88EB: return 2;  // GL_PIXEL_PACK_BUFFER
    case 0x88EC: return 3;  // GL_PIXEL_UNPACK_BUFFER
    case 0x8A11: return 4;  // GL_UNIFORM_BUFFER
    case 0x8C8E: return 5;  // GL_TRANSFORM_FEEDBACK_BUFFER
    case 0x8F36: return 6;  // GL_COPY_READ_BUFFER
    case 0x8F37: return 7;  // GL_COPY_WRITE_BUFFER
    default: return -1;
    }
}

// Internal hoisted-context helpers shared between gl_manual.cpp and host_gl.cpp so
// HostGl::flush_batch_impl resolves GlContextState once per batch instead of per command.
GlContextState& gl_current_context_state(const HostGl& host);

inline void gl_ctx_note_bind_buffer(GlContextState& current, GLenum target, GLuint buffer) {
    const int idx = gl_buffer_target_index(target);
    if (idx < 0) return;
    current.bound_buffers[static_cast<std::size_t>(idx)] = buffer;
    current.known_bindings |= static_cast<std::uint8_t>(1u << idx);
    if (static_cast<std::size_t>(idx) == GlContextState::kElementArrayBufferIndex) {
        if (__builtin_expect(current.current_vao == 0, 1)) {
            current.vao0_ebo = buffer;
        } else {
            current.vao_element_buffers[current.current_vao] = buffer;
        }
    }
    current.sync_legacy_binding_fields();
}

inline void gl_ctx_note_bind_vertex_array(GlContextState& current, GLuint array) {
    current.switch_vao_attributes(array, true);
    if (array == 0) {
        current.bound_buffers[GlContextState::kElementArrayBufferIndex] = current.vao0_ebo;
    } else {
        const auto it = current.vao_element_buffers.find(array);
        current.bound_buffers[GlContextState::kElementArrayBufferIndex] =
            it != current.vao_element_buffers.end() ? it->second : 0;
    }
    current.known_bindings |= static_cast<std::uint8_t>(1u << GlContextState::kElementArrayBufferIndex);
    current.sync_legacy_binding_fields();
}

inline void gl_ctx_note_vertex_attrib_enabled(GlContextState& current, GLuint index, bool enabled) {
    GlContextState::Attribute& attribute = current.attribute_mut(index);
    attribute.enabled = enabled;
    current.refresh_client_flag(index, attribute);
}

inline void gl_ctx_note_vertex_attrib_divisor(GlContextState& current, GLuint index, GLuint divisor) {
    current.attribute_mut(index).divisor = divisor;
}

inline void gl_ctx_apply_batched_vertex_attrib_pointer(GlBackend& backend, GlContextState& current,
                                                       GLuint index, GLint size, GLenum type,
                                                       GLboolean normalized, GLsizei stride,
                                                       std::uint32_t pointer) {
    GlContextState::Attribute& attribute = current.attribute_mut(index);
    attribute.defined = true;
    attribute.size = size;
    attribute.type = type;
    attribute.normalized = normalized;
    attribute.stride = stride;
    attribute.guest_pointer = pointer;
    attribute.integer = false;
    attribute.buffer = current.array_buffer;
    current.refresh_client_flag(index, attribute);
    if (attribute.buffer != 0) {
        backend.glVertexAttribPointer(
            index, size, type, normalized, stride,
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(pointer)));
    }
}

void gl_ctx_note_pixel_store(GlContextState& current, GLenum pname, GLint param);
void gl_ctx_note_buffer_sub_data(HostGl& host, const GlContextState& current, GLenum target,
                                 GLintptr offset, GLsizeiptr size, const void* data);
void gl_ctx_apply_batched_draw_arrays(HostGl& host, const GlContextState& current,
                                      GuestThread& thread, GLenum mode, GLint first, GLsizei count);
void gl_ctx_apply_batched_draw_elements(HostGl& host, const GlContextState& current,
                                        GuestThread& thread, GLenum mode, GLsizei count,
                                        GLenum type, std::uint32_t guest_indices);
void gl_ctx_apply_batched_draw_arrays_instanced(HostGl& host, const GlContextState& current,
                                                GuestThread& thread, GLenum mode, GLint first,
                                                GLsizei count, GLsizei instancecount);
void gl_ctx_apply_batched_draw_elements_instanced(HostGl& host, const GlContextState& current,
                                                  GuestThread& thread, GLenum mode, GLsizei count,
                                                  GLenum type, std::uint32_t guest_indices,
                                                  GLsizei instancecount);
void gl_ctx_note_gl1_client_active_texture(GlContextState& current, GLenum texture);
void gl_ctx_note_gl1_client_state(GlContextState& current, GLenum array, bool enabled);
void gl_ctx_note_gl1_array_pointer(GlContextState& current, Gl1ClientArrayKind kind, GLint size,
                                   GLenum type, GLsizei stride, std::uint32_t guest_pointer,
                                   GLuint buffer);

}  // namespace zb
