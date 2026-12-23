#pragma once

#include <cstdint>

/* Optional diagnostic tracing for the Metal -> Vulkan translation layer.
 *
 * Controlled by the CMake option OH2_ENABLE_DIAG:
 *   - Debug / RelWithDebInfo builds: ON by default
 *   - Release builds:               OFF by default
 *   - scripts/gate_m5.ps1 -Diag:    forces ON (e.g. troubleshooting a Release build)
 *
 * When disabled, every OH2_DIAG_* macro expands to ((void)0) and mtl_vk_diag.cpp
 * is excluded from the build, so neither tracing logic nor format strings reach
 * the shipping library. When enabled, output goes only to logcat (tag OH2_DIAG),
 * with a per-category cap so gameplay is never flooded.
 */
#ifndef OH2_DIAG_ENABLE
#define OH2_DIAG_ENABLE 0
#endif

#if OH2_DIAG_ENABLE
namespace oh2::mtlvk::diag {

enum class Category : uint32_t {
    BUFMEM = 0,     /* Actual VMA memory properties for MTLBuffer allocations */
    RENDERPASS,     /* Render pass attachment formats, load ops and external deps */
    TEXTURE,        /* Texture creation: MTL pixel format, VkFormat, size, usage */
    A8,             /* A8 glyph / replaceRegion / buffer-texture uploads */
    SAMPLER,        /* Sampler LOD and addressing */
    BIND,           /* Bound textures and framebuffer_fetch state at draw time */
    COUNT
};

bool should_log(Category cat);
void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

} // namespace oh2::mtlvk::diag

#define OH2_DIAG(CAT, ...)                                                       \
    do {                                                                         \
        if (::oh2::mtlvk::diag::should_log(::oh2::mtlvk::diag::Category::CAT))    \
            ::oh2::mtlvk::diag::emit(#CAT " " __VA_ARGS__);                       \
    } while (0)
#else
#define OH2_DIAG(CAT, ...) ((void)0)
#endif

#define OH2_DIAG_BUFMEM(...)  OH2_DIAG(BUFMEM, __VA_ARGS__)
#define OH2_DIAG_RP(...)      OH2_DIAG(RENDERPASS, __VA_ARGS__)
#define OH2_DIAG_TEX(...)     OH2_DIAG(TEXTURE, __VA_ARGS__)
#define OH2_DIAG_A8(...)      OH2_DIAG(A8, __VA_ARGS__)
#define OH2_DIAG_SAMPLER(...) OH2_DIAG(SAMPLER, __VA_ARGS__)
#define OH2_DIAG_BIND(...)    OH2_DIAG(BIND, __VA_ARGS__)
