#include "mtl_vk_diag.h"

#if OH2_DIAG_ENABLE

#include <android/log.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>

namespace oh2::mtlvk::diag {
namespace {

/* Per-category caps: enough to observe startup and early gameplay without
   flooding logcat or perturbing frame pacing. */
constexpr uint32_t kLimits[static_cast<uint32_t>(Category::COUNT)] = {
    8,   /* BUFMEM    */
    24,  /* RENDERPASS */
    32,  /* TEXTURE   */
    24,  /* A8        */
    16,  /* SAMPLER   */
    60,  /* BIND      */
};

std::atomic<uint32_t> g_counts[static_cast<uint32_t>(Category::COUNT)];

} // namespace

bool should_log(Category cat) {
    const uint32_t idx = static_cast<uint32_t>(cat);
    if (idx >= static_cast<uint32_t>(Category::COUNT)) return false;
    return g_counts[idx].fetch_add(1, std::memory_order_relaxed) < kLimits[idx];
}

void emit(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "OH2_DIAG", "%s", line);
}

} // namespace oh2::mtlvk::diag

#endif /* OH2_DIAG_ENABLE */
