/*
 * gamepad_bridge.cpp — Xbox / Android gamepad support for OH2Recomp.
 *
 * Layer 1 (Android): route AINPUT_SOURCE_GAMEPAD / JOYSTICK events away from the
 *   UITouch path into per-device snapshots (4 slots), with deadzones, HAT->dpad
 *   conversion, analog/digital triggers and InputManager-based hotplug polling.
 * Layer 2 (Objective-C): emulate Apple's GameController.framework object tree
 *   (GCController / GCExtendedGamepad / GCControllerButtonInput /
 *   GCControllerAxisInput / GCControllerDirectionPad) plus a working
 *   NSNotificationCenter so UE4's IOSController sees real controllers.
 *
 * Diagnostic logs use tag OH2_GAMEPAD and stay silent unless the trigger file
 * "<bundle_root>/.oh2_gamepad_log" exists (fact-driven debugging switch).
 */

#include "gamepad_bridge.h"
#include "platform_bridges.h"

#include "../loader/macho_loader.h"
#include "../runtime/oh2_runtime.h"

#include <android/keycodes.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
void oh2_objc_msgSend(void);
}

namespace {

/* ============================================================================
 * Constants / object definitions
 * ============================================================================ */

constexpr int kMaxSlots   = 4;
constexpr int kRawAxes    = 64;
constexpr int kMaxDevs    = 16;
constexpr float kStickDeadzone = 0.18f;
constexpr float kTriggerPress  = 0.10f;
constexpr float kAxisPress     = 0.50f;

enum GcButtonId : int32_t {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y,
    BTN_L1, BTN_R1, BTN_LT, BTN_RT,
    BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT,
    BTN_L3, BTN_R3,
    BTN_LS_UP, BTN_LS_DOWN, BTN_LS_LEFT, BTN_LS_RIGHT,
    BTN_RS_UP, BTN_RS_DOWN, BTN_RS_LEFT, BTN_RS_RIGHT,
    BTN_COUNT
};

enum GcAxisId : int32_t {
    AX_LX = 0, AX_LY, AX_RX, AX_RY, AX_LT, AX_RT, AX_DPAD_X, AX_DPAD_Y,
    AX_COUNT
};

struct SlotState;

struct GcControllerObj {
    void  *isa;
    int32_t slot;
    void  *gamepad;
    void  *vendor_name;
    void  *paused_handler;
    int64_t player_index;
};

struct GcGamepadObj {
    void  *isa;
    SlotState *src;          /* live slot state, or frozen snapshot state */
    int32_t slot;
    void  *button_a;
    void  *button_b;
    void  *button_x;
    void  *button_y;
    void  *left_shoulder;
    void  *right_shoulder;
    void  *left_trigger;
    void  *right_trigger;
    void  *dpad;
    void  *left_stick;
    void  *right_stick;
};

struct GcButtonObj {
    void  *isa;
    SlotState *src;
    int32_t slot;
    int32_t elem;
};

struct GcAxisObj {
    void  *isa;
    SlotState *src;
    int32_t slot;
    int32_t elem;
};

struct GcDpadObj {
    void  *isa;
    SlotState *src;
    int32_t slot;
    void  *up;
    void  *down;
    void  *left;
    void  *right;
    void  *x_axis;
    void  *y_axis;
};

struct GcNotificationObj {
    void  *isa;
    void  *object;
    void  *name;
};

/* ============================================================================
 * State
 * ============================================================================ */

struct SlotState {
    bool     connected = false;
    int32_t  device_id = -1;
    int32_t  sources = 0;
    int32_t  vendor_id = 0;
    int32_t  product_id = 0;
    char     device_name[128] = {0};

    uint32_t key_mask = 0;                 /* digital bits indexed by GcButtonId */
    float    raw_axis[kRawAxes] = {0};

    /* axis-layout detection (facts observed at runtime, see OH2_GAMEPAD log) */
    bool     rx_active = false;            /* AXIS_RX/RY moved at least once */
    bool     z_active = false;             /* AXIS_Z/RZ moved at least once */
    bool     z_negative_seen = false;      /* Z/RZ are sticks (they can go negative) */
    bool     lt_axis_seen = false;         /* AXIS_LTRIGGER delivered */
    bool     rt_axis_seen = false;         /* AXIS_RTRIGGER delivered */
    uint64_t last_axis_log_ms = 0;

    int64_t  player_index = 0;
    void    *paused_handler = nullptr;
    void    *vendor_string = nullptr;

    void    *controller_obj = nullptr;
    void    *gamepad_obj = nullptr;
};

static std::mutex g_gp_mutex;
static SlotState  g_slots[kMaxSlots];
static void      *g_controllers_array = nullptr;
static std::atomic<bool> g_log_enabled{false};

/* Getter-side diagnostics: what the game actually reads back from the bridge. */
static float   g_btn_poll_val[kMaxSlots][BTN_COUNT];
static uint8_t g_btn_poll_state[kMaxSlots][BTN_COUNT]; /* 0=unset, bit0=pressed, bit1=valid */
static float   g_ax_poll_val[kMaxSlots][AX_COUNT];
static uint8_t g_ax_poll_valid[kMaxSlots][AX_COUNT];

/* NSNotificationCenter state */
struct NcObserver {
    void        *observer = nullptr;
    const char  *selector = nullptr;   /* selector-based observer */
    void        *block = nullptr;      /* block-based observer (copied) */
    void        *filter_obj = nullptr;
    std::string  name;                 /* empty = all names */
};
static std::mutex g_nc_mutex;
static std::vector<NcObserver> g_nc_observers;

/* JNI state */
static JavaVM *g_vm = nullptr;
static jobject g_activity_ref = nullptr;

/* ============================================================================
 * Small helpers
 * ============================================================================ */

static uint64_t gp_now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void gp_log(const char *fmt, ...) {
    if (!g_log_enabled.load(std::memory_order_relaxed)) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "OH2_GAMEPAD", "%s", buf);
}

static std::string gp_cfstring_to_std(void *str_obj) {
    if (!str_obj) return std::string();
    char scratch[256];
    const char *s = darwin_cfstring_utf8(str_obj, scratch, sizeof(scratch));
    if (!s) return std::string();
    if (s == scratch) return std::string(scratch);
    return std::string(s);
}

static bool gp_source_is_gamepad(int32_t source) {
    if ((source & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD) return true;
    if ((source & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK) return true;
    if ((source & AINPUT_SOURCE_CLASS_MASK) == AINPUT_SOURCE_CLASS_JOYSTICK) return true;
    return false;
}

static bool gp_sources_are_gamepad(int32_t sources) {
    return gp_source_is_gamepad(sources);
}

static float gp_deadzone(float v) {
    if (!std::isfinite(v)) return 0.0f;
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    return (std::fabs(v) < kStickDeadzone) ? 0.0f : v;
}

static float gp_clamp01(float v) {
    if (!std::isfinite(v)) return 0.0f;
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

/* ============================================================================
 * Gameplay state evaluation (call with g_gp_mutex held)
 * ============================================================================ */

static float gp_left_x_locked(const SlotState &s) {
    return gp_deadzone(s.raw_axis[AMOTION_EVENT_AXIS_X]);
}
static float gp_left_y_locked(const SlotState &s) {
    /* Android Y grows downward, Apple thumbstick Y grows upward */
    return -gp_deadzone(s.raw_axis[AMOTION_EVENT_AXIS_Y]);
}
static bool gp_z_is_right_stick_locked(const SlotState &s) {
    if (s.rx_active) return false; /* RX/RY are the right stick */
    return s.z_negative_seen || s.lt_axis_seen || s.rt_axis_seen;
}
static float gp_right_x_locked(const SlotState &s) {
    if (s.rx_active) return gp_deadzone(s.raw_axis[AMOTION_EVENT_AXIS_RX]);
    if (gp_z_is_right_stick_locked(s)) return gp_deadzone(s.raw_axis[AMOTION_EVENT_AXIS_Z]);
    return 0.0f;
}
static float gp_right_y_locked(const SlotState &s) {
    if (s.rx_active) return -gp_deadzone(s.raw_axis[AMOTION_EVENT_AXIS_RY]);
    if (gp_z_is_right_stick_locked(s)) return -gp_deadzone(s.raw_axis[AMOTION_EVENT_AXIS_RZ]);
    return 0.0f;
}
static float gp_trigger_l_locked(const SlotState &s) {
    float v = s.raw_axis[AMOTION_EVENT_AXIS_LTRIGGER];
    float b = s.raw_axis[AMOTION_EVENT_AXIS_BRAKE];
    if (b > v) v = b;
    if (s.key_mask & (1u << BTN_LT)) v = 1.0f;
    return gp_clamp01(v);
}
static float gp_trigger_r_locked(const SlotState &s) {
    float v = s.raw_axis[AMOTION_EVENT_AXIS_RTRIGGER];
    float g = s.raw_axis[AMOTION_EVENT_AXIS_GAS];
    if (g > v) v = g;
    if (s.key_mask & (1u << BTN_RT)) v = 1.0f;
    return gp_clamp01(v);
}

static float gp_dpad_up_locked(const SlotState &s) {
    if (s.key_mask & (1u << BTN_DPAD_UP)) return 1.0f;
    return (s.raw_axis[AMOTION_EVENT_AXIS_HAT_Y] < -kAxisPress) ? 1.0f : 0.0f;
}
static float gp_dpad_down_locked(const SlotState &s) {
    if (s.key_mask & (1u << BTN_DPAD_DOWN)) return 1.0f;
    return (s.raw_axis[AMOTION_EVENT_AXIS_HAT_Y] > kAxisPress) ? 1.0f : 0.0f;
}
static float gp_dpad_left_locked(const SlotState &s) {
    if (s.key_mask & (1u << BTN_DPAD_LEFT)) return 1.0f;
    return (s.raw_axis[AMOTION_EVENT_AXIS_HAT_X] < -kAxisPress) ? 1.0f : 0.0f;
}
static float gp_dpad_right_locked(const SlotState &s) {
    if (s.key_mask & (1u << BTN_DPAD_RIGHT)) return 1.0f;
    return (s.raw_axis[AMOTION_EVENT_AXIS_HAT_X] > kAxisPress) ? 1.0f : 0.0f;
}

static float gp_button_value_locked(const SlotState &s, int32_t elem) {
    switch (elem) {
        case BTN_A: case BTN_B: case BTN_X: case BTN_Y:
        case BTN_L1: case BTN_R1: case BTN_L3: case BTN_R3:
            return (s.key_mask & (1u << elem)) ? 1.0f : 0.0f;
        case BTN_LT: return gp_trigger_l_locked(s);
        case BTN_RT: return gp_trigger_r_locked(s);
        case BTN_DPAD_UP:    return gp_dpad_up_locked(s);
        case BTN_DPAD_DOWN:  return gp_dpad_down_locked(s);
        case BTN_DPAD_LEFT:  return gp_dpad_left_locked(s);
        case BTN_DPAD_RIGHT: return gp_dpad_right_locked(s);
        case BTN_LS_UP:    return (gp_left_y_locked(s)  >  kAxisPress) ? 1.0f : 0.0f;
        case BTN_LS_DOWN:  return (gp_left_y_locked(s)  < -kAxisPress) ? 1.0f : 0.0f;
        case BTN_LS_LEFT:  return (gp_left_x_locked(s)  < -kAxisPress) ? 1.0f : 0.0f;
        case BTN_LS_RIGHT: return (gp_left_x_locked(s)  >  kAxisPress) ? 1.0f : 0.0f;
        case BTN_RS_UP:    return (gp_right_y_locked(s) >  kAxisPress) ? 1.0f : 0.0f;
        case BTN_RS_DOWN:  return (gp_right_y_locked(s) < -kAxisPress) ? 1.0f : 0.0f;
        case BTN_RS_LEFT:  return (gp_right_x_locked(s) < -kAxisPress) ? 1.0f : 0.0f;
        case BTN_RS_RIGHT: return (gp_right_x_locked(s) >  kAxisPress) ? 1.0f : 0.0f;
        default: return 0.0f;
    }
}

static float gp_axis_value_locked(const SlotState &s, int32_t elem) {
    switch (elem) {
        case AX_LX: return gp_left_x_locked(s);
        case AX_LY: return gp_left_y_locked(s);
        case AX_RX: return gp_right_x_locked(s);
        case AX_RY: return gp_right_y_locked(s);
        case AX_LT: return gp_trigger_l_locked(s);
        case AX_RT: return gp_trigger_r_locked(s);
        case AX_DPAD_X: {
            float v = 0.0f;
            if (gp_dpad_left_locked(s)  > 0.5f) v -= 1.0f;
            if (gp_dpad_right_locked(s) > 0.5f) v += 1.0f;
            return v;
        }
        case AX_DPAD_Y: {
            float v = 0.0f;
            if (gp_dpad_down_locked(s) > 0.5f) v -= 1.0f;
            if (gp_dpad_up_locked(s)   > 0.5f) v += 1.0f;
            return v;
        }
        default: return 0.0f;
    }
}

/* ============================================================================
 * Objective-C object allocation helpers
 * ============================================================================ */

template <typename T>
static T *gp_alloc_obj(const char *cls_name, const char *super_name) {
    void *cls = oh2_objc_ensure_class(cls_name, super_name);
    void *o = oh2_objc_alloc_instance(cls, sizeof(T));
    if (o) oh2_objc_mark_immortal(o);
    return (T *)o;
}

static GcButtonObj *gp_new_button(SlotState *src, int32_t slot, int32_t elem) {
    auto *b = gp_alloc_obj<GcButtonObj>("GCControllerButtonInput", "GCControllerElement");
    if (b) { b->src = src; b->slot = slot; b->elem = elem; }
    return b;
}

static GcAxisObj *gp_new_axis(SlotState *src, int32_t slot, int32_t elem) {
    auto *a = gp_alloc_obj<GcAxisObj>("GCControllerAxisInput", "GCControllerElement");
    if (a) { a->src = src; a->slot = slot; a->elem = elem; }
    return a;
}

static GcDpadObj *gp_new_dpad(SlotState *src, int32_t slot, int32_t up, int32_t down, int32_t left,
                              int32_t right, int32_t x_axis, int32_t y_axis) {
    auto *d = gp_alloc_obj<GcDpadObj>("GCControllerDirectionPad", "GCControllerElement");
    if (!d) return nullptr;
    d->src    = src;
    d->slot   = slot;
    d->up     = gp_new_button(src, slot, up);
    d->down   = gp_new_button(src, slot, down);
    d->left   = gp_new_button(src, slot, left);
    d->right  = gp_new_button(src, slot, right);
    d->x_axis = gp_new_axis(src, slot, x_axis);
    d->y_axis = gp_new_axis(src, slot, y_axis);
    return d;
}

static GcGamepadObj *gp_new_gamepad(SlotState *src, int32_t slot) {
    auto *g = gp_alloc_obj<GcGamepadObj>("GCExtendedGamepad", "GCControllerElement");
    if (!g) return nullptr;
    g->src            = src;
    g->slot           = slot;
    g->button_a       = gp_new_button(src, slot, BTN_A);
    g->button_b       = gp_new_button(src, slot, BTN_B);
    g->button_x       = gp_new_button(src, slot, BTN_X);
    g->button_y       = gp_new_button(src, slot, BTN_Y);
    g->left_shoulder  = gp_new_button(src, slot, BTN_L1);
    g->right_shoulder = gp_new_button(src, slot, BTN_R1);
    g->left_trigger   = gp_new_button(src, slot, BTN_LT);
    g->right_trigger  = gp_new_button(src, slot, BTN_RT);
    g->dpad           = gp_new_dpad(src, slot, BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT,
                                    BTN_DPAD_RIGHT, AX_DPAD_X, AX_DPAD_Y);
    g->left_stick     = gp_new_dpad(src, slot, BTN_LS_UP, BTN_LS_DOWN, BTN_LS_LEFT, BTN_LS_RIGHT,
                                    AX_LX, AX_LY);
    g->right_stick    = gp_new_dpad(src, slot, BTN_RS_UP, BTN_RS_DOWN, BTN_RS_LEFT, BTN_RS_RIGHT,
                                    AX_RX, AX_RY);
    return g;
}

/* Frozen per-frame state returned by -[GCExtendedGamepad saveSnapshot].
 * UE4's FAppleControllerInterface polls [gamepad saveSnapshot] at the end of
 * every controller iteration and compares live element values against that
 * snapshot on the next frame to decide whether to dispatch analog/button
 * changes. Without it the previous-state object is nil and return-to-center
 * (|value| below its 0.24 deadzone) is never dispatched, which leaves sticks
 * and buttons latched in-game. One immortal snapshot per slot is enough: the
 * game only keeps the most recent one and overwrites it every poll. */
struct SnapSlot {
    SlotState state;
    void     *gamepad_obj;
};
static SnapSlot g_snaps[kMaxSlots];

static void gp_build_snapshot_trees_locked() {
    for (int i = 0; i < kMaxSlots; ++i) {
        std::memset(&g_snaps[i].state, 0, sizeof(SlotState));
        g_snaps[i].state.connected = true;
        g_snaps[i].state.player_index = i;
        g_snaps[i].gamepad_obj = gp_new_gamepad(&g_snaps[i].state, i);
    }
}

static void gp_build_trees_locked() {
    for (int i = 0; i < kMaxSlots; ++i) {
        SlotState &s = g_slots[i];
        s.player_index = i;
        auto *c = gp_alloc_obj<GcControllerObj>("GCController", "NSObject");
        if (c) {
            c->slot = i;
            c->gamepad = gp_new_gamepad(&s, i);
            c->vendor_name = nullptr;
            c->paused_handler = nullptr;
            c->player_index = i;
        }
        s.controller_obj = c;
        s.gamepad_obj = c ? c->gamepad : nullptr;
    }
    gp_build_snapshot_trees_locked();
}

/* ============================================================================
 * Block helpers
 * ============================================================================ */

static void *gp_block_copy(void *blk) {
    if (!blk) return nullptr;
    typedef void *(*bcopy_t)(const void *);
    static bcopy_t fn = (bcopy_t)darwin_resolve_symbol(nullptr, "__Block_copy");
    return fn ? fn(blk) : blk;
}

struct GpBlockInvoke1 {
    void *isa;
    int32_t flags;
    int32_t reserved;
    void (*invoke)(void *, void *);
};

static void gp_invoke_block_1(void *blk, void *arg) {
    if (!blk) return;
    auto *b = (GpBlockInvoke1 *)blk;
    if (b->invoke) b->invoke(blk, arg);
}

/* ============================================================================
 * NSNotificationCenter (real observer table)
 * ============================================================================ */

static void gp_post_notification(const char *name_utf8, void *object);

static void nsnc_addObserverSelector(void *self, const char *sel, void *observer,
                                     const char *observer_sel, void *name, void *object) {
    (void)self; (void)sel;
    if (!observer || !observer_sel) return;
    NcObserver o;
    o.observer = observer;
    o.selector = oh2_objc_intern_selector(observer_sel);
    o.block = nullptr;
    o.filter_obj = object;
    o.name = gp_cfstring_to_std(name);
    {
        std::lock_guard<std::mutex> lk(g_nc_mutex);
        g_nc_observers.push_back(o);
    }
    gp_log("NSCenter addObserver obs=%p sel='%s' name='%s'", observer, o.selector, o.name.c_str());
}

static void *nsnc_addObserverBlock(void *self, const char *sel, void *name, void *object,
                                   void *queue, void *block) {
    (void)self; (void)sel; (void)queue;
    void *token = gp_block_copy(block);
    if (!token) return nullptr;
    NcObserver o;
    o.observer = token;
    o.selector = nullptr;
    o.block = token;
    o.filter_obj = object;
    o.name = gp_cfstring_to_std(name);
    {
        std::lock_guard<std::mutex> lk(g_nc_mutex);
        g_nc_observers.push_back(o);
    }
    gp_log("NSCenter addObserverBlock token=%p name='%s'", token, o.name.c_str());
    return token;
}

static void nsnc_removeObserver(void *self, const char *sel, void *observer) {
    (void)self; (void)sel;
    if (!observer) return;
    std::lock_guard<std::mutex> lk(g_nc_mutex);
    g_nc_observers.erase(
        std::remove_if(g_nc_observers.begin(), g_nc_observers.end(),
                       [observer](const NcObserver &o) { return o.observer == observer; }),
        g_nc_observers.end());
}

static void nsnc_removeObserverNamed(void *self, const char *sel, void *observer,
                                     void *name, void *object) {
    (void)self; (void)sel; (void)object;
    if (!observer) return;
    std::string nm = gp_cfstring_to_std(name);
    std::lock_guard<std::mutex> lk(g_nc_mutex);
    g_nc_observers.erase(
        std::remove_if(g_nc_observers.begin(), g_nc_observers.end(),
                       [observer, &nm](const NcObserver &o) {
                           if (o.observer != observer) return false;
                           return nm.empty() || o.name == nm;
                       }),
        g_nc_observers.end());
}

static void gp_post_notification(const char *name_utf8, void *object) {
    if (!name_utf8) return;
    struct Match { void *observer; const char *selector; void *block; };
    std::vector<Match> matches;
    {
        std::lock_guard<std::mutex> lk(g_nc_mutex);
        for (const auto &o : g_nc_observers) {
            if (!o.name.empty() && o.name != name_utf8) continue;
            if (o.filter_obj && o.filter_obj != object) continue;
            matches.push_back({o.observer, o.selector, o.block});
        }
    }
    gp_log("NSCenter post '%s' object=%p observers=%zu", name_utf8, object, matches.size());
    if (matches.empty()) return;

    void *notif_cls = oh2_objc_get_class("NSNotification");
    auto *nf = (GcNotificationObj *)oh2_objc_alloc_instance(notif_cls, sizeof(GcNotificationObj));
    if (!nf) return;
    nf->object = object;
    nf->name = oh2_objc_create_string(name_utf8);

    for (const auto &m : matches) {
        if (m.block) {
            gp_invoke_block_1(m.block, nf);
        } else if (m.observer && m.selector) {
            typedef void (*msg1_t)(void *, const char *, void *);
            ((msg1_t)oh2_objc_msgSend)(m.observer, m.selector, nf);
        }
    }
}

static void nsnc_postName(void *self, const char *sel, void *name, void *object) {
    (void)self; (void)sel;
    gp_post_notification(gp_cfstring_to_std(name).c_str(), object);
}

static void nsnc_postNameUserInfo(void *self, const char *sel, void *name, void *object, void *user_info) {
    (void)self; (void)sel; (void)user_info;
    gp_post_notification(gp_cfstring_to_std(name).c_str(), object);
}

static void nsnc_postNotif(void *self, const char *sel, void *notif) {
    (void)self; (void)sel;
    if (!notif) return;
    auto *nf = (GcNotificationObj *)notif;
    gp_post_notification(gp_cfstring_to_std(nf->name).c_str(), nf->object);
}

/* ============================================================================
 * Objective-C GameController method implementations
 * ============================================================================ */

static void *gc_controllers(void *cls, const char *sel) {
    (void)cls; (void)sel;
    static std::atomic<uint32_t> call_count{0};
    const uint32_t call_no = call_count.fetch_add(1, std::memory_order_relaxed) + 1;
    void *arr = nullptr;
    uint32_t mask = 0;
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        arr = g_controllers_array;
        for (int i = 0; i < kMaxSlots; ++i) {
            if (g_slots[i].connected) mask |= (1u << i);
        }
    }
    if (call_no <= 3 || (call_no % 300) == 0) {
        gp_log("+controllers call#%u -> arr=%p connected=0x%x", call_no, arr, mask);
    }
    return arr;
}

static void gc_start_discovery(void *cls, const char *sel, void *handler) {
    (void)cls; (void)sel;
    gp_log("startWirelessControllerDiscoveryWithCompletionHandler handler=%p", handler);
    if (!handler) return;
    struct Blk0 { void *isa; int32_t flags; int32_t reserved; void (*invoke)(void *); };
    auto *b = (Blk0 *)handler;
    if (b->invoke) b->invoke(handler);
}

static void *gc_extendedGamepad(void *self, const char *sel) {
    (void)sel;
    auto *c = (GcControllerObj *)self;
    return c ? c->gamepad : nullptr;
}

static void *gc_motion(void *self, const char *sel) {
    (void)self; (void)sel;
    return nullptr;
}

static void *gc_vendorName(void *self, const char *sel) {
    (void)sel;
    auto *c = (GcControllerObj *)self;
    if (!c || c->slot < 0 || c->slot >= kMaxSlots) return nullptr;
    void *name = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        if (g_slots[c->slot].connected) name = g_slots[c->slot].vendor_string;
    }
    if (name) return name;
    static void *fallback = nullptr;
    if (!fallback) {
        fallback = oh2_objc_create_string("Xbox Wireless Controller");
        oh2_objc_mark_immortal(fallback);
    }
    return fallback;
}

static int64_t gc_playerIndex(void *self, const char *sel) {
    (void)sel;
    auto *c = (GcControllerObj *)self;
    if (!c) return 0;
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    if (c->slot >= 0 && c->slot < kMaxSlots) return g_slots[c->slot].player_index;
    return 0;
}

static void gc_setPlayerIndex(void *self, const char *sel, int64_t idx) {
    (void)sel;
    auto *c = (GcControllerObj *)self;
    if (!c) return;
    c->player_index = idx;
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    if (c->slot >= 0 && c->slot < kMaxSlots) g_slots[c->slot].player_index = idx;
    gp_log("setPlayerIndex slot=%d idx=%lld", c->slot, (long long)idx);
}

static void gc_setPausedHandler(void *self, const char *sel, void *handler) {
    (void)sel;
    auto *c = (GcControllerObj *)self;
    if (!c) return;
    void *copied = gp_block_copy(handler);
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    if (c->slot >= 0 && c->slot < kMaxSlots) g_slots[c->slot].paused_handler = copied;
    gp_log("setControllerPausedHandler slot=%d block=%p copied=%p", c->slot, handler, copied);
}

static void *gc_controller_valueForKey(void *self, const char *sel, void *key) {
    (void)sel;
    auto *c = (GcControllerObj *)self;
    if (!c || !key) return nullptr;
    char buf[64];
    const char *k = darwin_cfstring_utf8(key, buf, sizeof(buf));
    if (!k) return nullptr;
    if (std::strcmp(k, "extendedGamepad") == 0) return c->gamepad;
    if (std::strcmp(k, "vendorName") == 0) return gc_vendorName(self, "vendorName");
    if (std::strcmp(k, "motion") == 0) return nullptr;
    return nullptr;
}

static void *gc_gamepad_buttonA(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->button_a; }
static void *gc_gamepad_buttonB(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->button_b; }
static void *gc_gamepad_buttonX(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->button_x; }
static void *gc_gamepad_buttonY(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->button_y; }
static void *gc_gamepad_leftShoulder(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->left_shoulder; }
static void *gc_gamepad_rightShoulder(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->right_shoulder; }
static void *gc_gamepad_leftTrigger(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->left_trigger; }
static void *gc_gamepad_rightTrigger(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->right_trigger; }
static void *gc_gamepad_dpad(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->dpad; }
static void *gc_gamepad_leftThumbstick(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->left_stick; }
static void *gc_gamepad_rightThumbstick(void *self, const char *sel) { (void)sel; return ((GcGamepadObj *)self)->right_stick; }

static void *gc_gamepad_valueForKey(void *self, const char *sel, void *key) {
    (void)sel;
    auto *g = (GcGamepadObj *)self;
    if (!g || !key) return nullptr;
    char buf[64];
    const char *k = darwin_cfstring_utf8(key, buf, sizeof(buf));
    if (!k) return nullptr;
    if (std::strcmp(k, "buttonA") == 0) return g->button_a;
    if (std::strcmp(k, "buttonB") == 0) return g->button_b;
    if (std::strcmp(k, "buttonX") == 0) return g->button_x;
    if (std::strcmp(k, "buttonY") == 0) return g->button_y;
    if (std::strcmp(k, "leftShoulder") == 0) return g->left_shoulder;
    if (std::strcmp(k, "rightShoulder") == 0) return g->right_shoulder;
    if (std::strcmp(k, "leftTrigger") == 0) return g->left_trigger;
    if (std::strcmp(k, "rightTrigger") == 0) return g->right_trigger;
    if (std::strcmp(k, "dpad") == 0) return g->dpad;
    if (std::strcmp(k, "leftThumbstick") == 0) return g->left_stick;
    if (std::strcmp(k, "rightThumbstick") == 0) return g->right_stick;
    return nullptr;
}

static void gp_log_poll_button_locked(int slot, int elem, float v, bool pressed) {
    if (!g_log_enabled.load(std::memory_order_relaxed)) return;
    if (slot < 0 || slot >= kMaxSlots || elem < 0 || elem >= BTN_COUNT) return;
    uint8_t &st = g_btn_poll_state[slot][elem];
    float &last = g_btn_poll_val[slot][elem];
    if ((st & 2u) == 0) {
        st = (uint8_t)(2u | (pressed ? 1u : 0u));
        last = v;
        gp_log("POLL btn first slot=%d elem=%d v=%.2f pressed=%d", slot, elem, v, pressed ? 1 : 0);
        return;
    }
    const bool was_pressed = (st & 1u) != 0;
    if (pressed != was_pressed || std::fabs(v - last) >= 0.05f) {
        st = (uint8_t)(2u | (pressed ? 1u : 0u));
        last = v;
        gp_log("POLL btn slot=%d elem=%d v=%.2f pressed=%d", slot, elem, v, pressed ? 1 : 0);
    }
}

static void gp_log_poll_axis_locked(int slot, int elem, float v) {
    if (!g_log_enabled.load(std::memory_order_relaxed)) return;
    if (slot < 0 || slot >= kMaxSlots || elem < 0 || elem >= AX_COUNT) return;
    uint8_t &valid = g_ax_poll_valid[slot][elem];
    float &last = g_ax_poll_val[slot][elem];
    if (!valid) {
        valid = 1;
        last = v;
        gp_log("POLL ax first slot=%d elem=%d v=%.2f", slot, elem, v);
        return;
    }
    const bool was_zero = std::fabs(last) < 0.02f;
    const bool is_zero = std::fabs(v) < 0.02f;
    if (was_zero != is_zero || std::fabs(v - last) >= 0.25f) {
        last = v;
        gp_log("POLL ax slot=%d elem=%d v=%.2f", slot, elem, v);
    }
}

/* Resolve which state a GC element object reads from: the live slot state
 * (&g_slots[slot]) or the frozen per-frame snapshot state (&g_snaps[slot].state). */
static const SlotState *gp_state_for(const SlotState *src, int32_t slot) {
    if (src) return src;
    if (slot >= 0 && slot < kMaxSlots) return &g_slots[slot];
    return nullptr;
}

static float gc_button_value(void *self, const char *sel) {
    (void)sel;
    auto *b = (GcButtonObj *)self;
    if (!b || b->slot < 0 || b->slot >= kMaxSlots) return 0.0f;
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    const SlotState *sp = gp_state_for(b->src, b->slot);
    if (!sp) return 0.0f;
    const SlotState &s = *sp;
    if (!s.connected) return 0.0f;
    float v = gp_button_value_locked(s, b->elem);
    const float threshold = (b->elem == BTN_LT || b->elem == BTN_RT) ? kTriggerPress : 0.5f;
    gp_log_poll_button_locked(b->slot, b->elem, v, v > threshold);
    return v;
}

static uint8_t gc_button_isPressed(void *self, const char *sel) {
    if (!self) return 0;
    auto *b = (GcButtonObj *)self;
    float v = gc_button_value(self, sel);
    float threshold = (b && (b->elem == BTN_LT || b->elem == BTN_RT)) ? kTriggerPress : 0.5f;
    return (v > threshold) ? 1 : 0;
}

static uint8_t gc_button_isAnalog(void *self, const char *sel) {
    (void)self; (void)sel;
    return 0;
}

static float gc_axis_value(void *self, const char *sel) {
    (void)sel;
    auto *a = (GcAxisObj *)self;
    if (!a || a->slot < 0 || a->slot >= kMaxSlots) return 0.0f;
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    const SlotState *sp = gp_state_for(a->src, a->slot);
    if (!sp) return 0.0f;
    const SlotState &s = *sp;
    if (!s.connected) return 0.0f;
    float v = gp_axis_value_locked(s, a->elem);
    gp_log_poll_axis_locked(a->slot, a->elem, v);
    return v;
}

/* -[GCExtendedGamepad saveSnapshot]: UE4's FAppleControllerInterface calls this
 * at the end of each per-frame controller poll and stores the returned object as
 * "previous frame state". Next frame it compares live element values against
 * this frozen object to detect changes (including stick return-to-center and
 * button release). We copy the live slot state into a per-slot snapshot state
 * that the snapshot tree's element objects read from. */
static void *gc_gamepad_saveSnapshot(void *self, const char *sel) {
    (void)sel;
    auto *g = (GcGamepadObj *)self;
    if (!g || g->slot < 0 || g->slot >= kMaxSlots) return nullptr;
    SlotState *snap = &g_snaps[g->slot].state;
    if (g->src != snap) {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        const SlotState &live = g_slots[g->slot];
        std::memcpy((void *)snap, (const void *)&live, sizeof(SlotState));
        snap->gamepad_obj = g_snaps[g->slot].gamepad_obj;
        if (g_log_enabled.load(std::memory_order_relaxed)) {
            static uint32_t calls[kMaxSlots] = {0};
            static uint32_t last_mask[kMaxSlots] = {0};
            uint32_t n = ++calls[g->slot];
            if (n <= 3 || snap->key_mask != last_mask[g->slot] || (n % 300) == 0) {
                gp_log("SNAP slot=%d calls=%u mask=0x%x a=%.2f lx=%.2f ly=%.2f connected=%d",
                       g->slot, n, snap->key_mask,
                       gp_button_value_locked(*snap, BTN_A),
                       gp_axis_value_locked(*snap, AX_LX), gp_axis_value_locked(*snap, AX_LY),
                       snap->connected ? 1 : 0);
            }
            last_mask[g->slot] = snap->key_mask;
        }
    }
    return g_snaps[g->slot].gamepad_obj;
}

static void *gc_dpad_up(void *self, const char *sel) { (void)sel; return ((GcDpadObj *)self)->up; }
static void *gc_dpad_down(void *self, const char *sel) { (void)sel; return ((GcDpadObj *)self)->down; }
static void *gc_dpad_left(void *self, const char *sel) { (void)sel; return ((GcDpadObj *)self)->left; }
static void *gc_dpad_right(void *self, const char *sel) { (void)sel; return ((GcDpadObj *)self)->right; }
static void *gc_dpad_xAxis(void *self, const char *sel) { (void)sel; return ((GcDpadObj *)self)->x_axis; }
static void *gc_dpad_yAxis(void *self, const char *sel) { (void)sel; return ((GcDpadObj *)self)->y_axis; }

static void *gc_notif_object(void *self, const char *sel) {
    (void)sel;
    return self ? ((GcNotificationObj *)self)->object : nullptr;
}
static void *gc_notif_name(void *self, const char *sel) {
    (void)sel;
    return self ? ((GcNotificationObj *)self)->name : nullptr;
}
static void *gc_notif_userInfo(void *self, const char *sel) {
    (void)self; (void)sel;
    return nullptr;
}

static void gp_register_objc_locked_phase() {
    /* Class hierarchy first so register_instance_method does not reparent them */
    oh2_objc_ensure_class("GCControllerElement", "NSObject");
    oh2_objc_ensure_class("GCExtendedGamepad", "GCControllerElement");
    oh2_objc_ensure_class("GCControllerButtonInput", "GCControllerElement");
    oh2_objc_ensure_class("GCControllerAxisInput", "GCControllerElement");
    oh2_objc_ensure_class("GCControllerDirectionPad", "GCControllerElement");
    oh2_objc_ensure_class("NSNotification", "NSObject");

    oh2_objc_register_class_method("GCController", "controllers", (void *)&gc_controllers);
    oh2_objc_register_class_method("GCController", "startWirelessControllerDiscoveryWithCompletionHandler:",
                                   (void *)&gc_start_discovery);
    oh2_objc_register_instance_method("GCController", "extendedGamepad", (void *)&gc_extendedGamepad);
    oh2_objc_register_instance_method("GCController", "vendorName", (void *)&gc_vendorName);
    oh2_objc_register_instance_method("GCController", "playerIndex", (void *)&gc_playerIndex);
    oh2_objc_register_instance_method("GCController", "setPlayerIndex:", (void *)&gc_setPlayerIndex);
    oh2_objc_register_instance_method("GCController", "setControllerPausedHandler:", (void *)&gc_setPausedHandler);
    oh2_objc_register_instance_method("GCController", "motion", (void *)&gc_motion);
    oh2_objc_register_instance_method("GCController", "valueForKey:", (void *)&gc_controller_valueForKey);

    oh2_objc_register_instance_method("GCExtendedGamepad", "buttonA", (void *)&gc_gamepad_buttonA);
    oh2_objc_register_instance_method("GCExtendedGamepad", "buttonB", (void *)&gc_gamepad_buttonB);
    oh2_objc_register_instance_method("GCExtendedGamepad", "buttonX", (void *)&gc_gamepad_buttonX);
    oh2_objc_register_instance_method("GCExtendedGamepad", "buttonY", (void *)&gc_gamepad_buttonY);
    oh2_objc_register_instance_method("GCExtendedGamepad", "leftShoulder", (void *)&gc_gamepad_leftShoulder);
    oh2_objc_register_instance_method("GCExtendedGamepad", "rightShoulder", (void *)&gc_gamepad_rightShoulder);
    oh2_objc_register_instance_method("GCExtendedGamepad", "leftTrigger", (void *)&gc_gamepad_leftTrigger);
    oh2_objc_register_instance_method("GCExtendedGamepad", "rightTrigger", (void *)&gc_gamepad_rightTrigger);
    oh2_objc_register_instance_method("GCExtendedGamepad", "dpad", (void *)&gc_gamepad_dpad);
    oh2_objc_register_instance_method("GCExtendedGamepad", "leftThumbstick", (void *)&gc_gamepad_leftThumbstick);
    oh2_objc_register_instance_method("GCExtendedGamepad", "rightThumbstick", (void *)&gc_gamepad_rightThumbstick);
    oh2_objc_register_instance_method("GCExtendedGamepad", "saveSnapshot", (void *)&gc_gamepad_saveSnapshot);
    oh2_objc_register_instance_method("GCExtendedGamepad", "valueForKey:", (void *)&gc_gamepad_valueForKey);

    oh2_objc_register_instance_method("GCControllerButtonInput", "value", (void *)&gc_button_value);
    oh2_objc_register_instance_method("GCControllerButtonInput", "isPressed", (void *)&gc_button_isPressed);
    oh2_objc_register_instance_method("GCControllerButtonInput", "isAnalog", (void *)&gc_button_isAnalog);

    oh2_objc_register_instance_method("GCControllerAxisInput", "value", (void *)&gc_axis_value);

    oh2_objc_register_instance_method("GCControllerDirectionPad", "up", (void *)&gc_dpad_up);
    oh2_objc_register_instance_method("GCControllerDirectionPad", "down", (void *)&gc_dpad_down);
    oh2_objc_register_instance_method("GCControllerDirectionPad", "left", (void *)&gc_dpad_left);
    oh2_objc_register_instance_method("GCControllerDirectionPad", "right", (void *)&gc_dpad_right);
    oh2_objc_register_instance_method("GCControllerDirectionPad", "xAxis", (void *)&gc_dpad_xAxis);
    oh2_objc_register_instance_method("GCControllerDirectionPad", "yAxis", (void *)&gc_dpad_yAxis);

    oh2_objc_register_instance_method("NSNotification", "object", (void *)&gc_notif_object);
    oh2_objc_register_instance_method("NSNotification", "name", (void *)&gc_notif_name);
    oh2_objc_register_instance_method("NSNotification", "userInfo", (void *)&gc_notif_userInfo);

    oh2_objc_register_instance_method("NSNotificationCenter", "addObserver:selector:name:object:",
                                      (void *)&nsnc_addObserverSelector);
    oh2_objc_register_instance_method("NSNotificationCenter", "addObserverForName:object:queue:usingBlock:",
                                      (void *)&nsnc_addObserverBlock);
    oh2_objc_register_instance_method("NSNotificationCenter", "removeObserver:", (void *)&nsnc_removeObserver);
    oh2_objc_register_instance_method("NSNotificationCenter", "removeObserver:name:object:",
                                      (void *)&nsnc_removeObserverNamed);
    oh2_objc_register_instance_method("NSNotificationCenter", "postNotificationName:object:",
                                      (void *)&nsnc_postName);
    oh2_objc_register_instance_method("NSNotificationCenter", "postNotificationName:object:userInfo:",
                                      (void *)&nsnc_postNameUserInfo);
    oh2_objc_register_instance_method("NSNotificationCenter", "postNotification:", (void *)&nsnc_postNotif);
}

/* ============================================================================
 * Slot management / notifications
 * ============================================================================ */

static void gp_reset_state_locked(SlotState &s) {
    s.key_mask = 0;
    std::memset(s.raw_axis, 0, sizeof(s.raw_axis));
    s.rx_active = false;
    s.z_active = false;
    s.z_negative_seen = false;
    s.lt_axis_seen = false;
    s.rt_axis_seen = false;
    s.last_axis_log_ms = 0;
    s.paused_handler = nullptr;
    const int slot = (int)(&s - g_slots);
    if (slot >= 0 && slot < kMaxSlots) {
        std::memset(g_btn_poll_val[slot], 0, sizeof(g_btn_poll_val[slot]));
        std::memset(g_btn_poll_state[slot], 0, sizeof(g_btn_poll_state[slot]));
        std::memset(g_ax_poll_val[slot], 0, sizeof(g_ax_poll_val[slot]));
        std::memset(g_ax_poll_valid[slot], 0, sizeof(g_ax_poll_valid[slot]));
    }
}

static void gp_rebuild_controllers_array_locked() {
    void *items[kMaxSlots];
    size_t n = 0;
    for (int i = 0; i < kMaxSlots; ++i) {
        if (g_slots[i].connected && g_slots[i].controller_obj) items[n++] = g_slots[i].controller_obj;
    }
    void *arr = oh2_objc_array_create((const void **)items, n);
    if (arr) oh2_objc_mark_immortal(arr);
    g_controllers_array = arr;
}

static void *gp_make_vendor_string(const char *name) {
    const char *use = (name && name[0]) ? name : "Xbox Wireless Controller";
    void *str = oh2_objc_create_string(use);
    if (str) oh2_objc_mark_immortal(str);
    return str;
}

static void gp_finish_connect(int slot, const char *device_name) {
    if (slot < 0 || slot >= kMaxSlots) return;
    void *vendor = gp_make_vendor_string(device_name);
    void *controller = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        SlotState &s = g_slots[slot];
        if (!s.connected) return;
        if (s.vendor_string) {
            /* keep old immortal string; harmless small retention per reconnect */
        }
        s.vendor_string = vendor;
        if (auto *c = (GcControllerObj *)s.controller_obj) c->vendor_name = vendor;
        gp_rebuild_controllers_array_locked();
        controller = s.controller_obj;
    }
    gp_log("CONNECT slot=%d dev=%d name='%s' controller=%p", slot, g_slots[slot].device_id,
           device_name ? device_name : "", controller);
    if (controller) gp_post_notification("GCControllerDidConnectNotification", controller);
}

static void gp_finish_disconnect(int slot, void *controller, int32_t device_id) {
    if (slot < 0 || slot >= kMaxSlots) return;
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        gp_rebuild_controllers_array_locked();
    }
    gp_log("DISCONNECT slot=%d dev=%d controller=%p", slot, device_id, controller);
    if (controller) gp_post_notification("GCControllerDidDisconnectNotification", controller);
}

static int gp_find_slot_by_device(int32_t device_id) {
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    for (int i = 0; i < kMaxSlots; ++i) {
        if (g_slots[i].connected && g_slots[i].device_id == device_id) return i;
    }
    return -1;
}

static int gp_acquire_slot(int32_t device_id, int32_t source, bool *created) {
    if (created) *created = false;
    int slot = -1;
    char name[128] = {0};
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        for (int i = 0; i < kMaxSlots; ++i) {
            if (g_slots[i].connected && g_slots[i].device_id == device_id) { slot = i; break; }
        }
        if (slot < 0) {
            for (int i = 0; i < kMaxSlots; ++i) {
                if (!g_slots[i].connected) { slot = i; break; }
            }
            if (slot >= 0) {
                SlotState &s = g_slots[slot];
                gp_reset_state_locked(s);
                s.connected = true;
                s.device_id = device_id;
                s.sources = source;
                s.player_index = slot;
                s.device_name[0] = '\0';
                if (created) *created = true;
                std::snprintf(name, sizeof(name), "%s", s.device_name);
            }
        }
    }
    if (slot >= 0 && created && *created) {
        gp_finish_connect(slot, name);
    }
    return slot;
}

struct GpDevInfo {
    int32_t id;
    int32_t sources;
    int32_t vendor;
    int32_t product;
    char    name[128];
};

struct GpNotify {
    bool    connected;
    int     slot;
    void   *controller;
    int32_t device_id;
    char    name[128];
};

static void gp_apply_enumeration(const GpDevInfo *devs, int count) {
    GpNotify notes[kMaxSlots * 2];
    int nnotes = 0;
    bool keep_out[kMaxSlots] = {false};
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);

        /* 1. connected slots that disappeared -> disconnect */
        for (int i = 0; i < kMaxSlots; ++i) {
            SlotState &s = g_slots[i];
            if (!s.connected) continue;
            bool found = false;
            for (int k = 0; k < count; ++k) {
                if (devs[k].id == s.device_id) { found = true; break; }
            }
            if (!found) {
                notes[nnotes++] = {false, i, s.controller_obj, s.device_id, {0}};
                gp_reset_state_locked(s);
                s.connected = false;
                s.device_id = -1;
                keep_out[i] = true;
            }
        }

        /* 2. existing connected slots: refresh metadata */
        for (int k = 0; k < count; ++k) {
            int idx = -1;
            for (int i = 0; i < kMaxSlots; ++i) {
                if (g_slots[i].connected && g_slots[i].device_id == devs[k].id) { idx = i; break; }
            }
            if (idx >= 0) {
                SlotState &s = g_slots[idx];
                s.sources = devs[k].sources;
                s.vendor_id = devs[k].vendor;
                s.product_id = devs[k].product;
                std::snprintf(s.device_name, sizeof(s.device_name), "%s", devs[k].name);
            }
        }

        /* 3. new devices -> connect */
        for (int k = 0; k < count; ++k) {
            bool present = false;
            for (int i = 0; i < kMaxSlots; ++i) {
                if (g_slots[i].connected && g_slots[i].device_id == devs[k].id) { present = true; break; }
            }
            if (present) continue;
            int slot = -1;
            for (int i = 0; i < kMaxSlots; ++i) {
                if (!g_slots[i].connected && !keep_out[i]) { slot = i; break; }
            }
            if (slot < 0) continue;
            SlotState &s = g_slots[slot];
            gp_reset_state_locked(s);
            s.connected = true;
            s.device_id = devs[k].id;
            s.sources = devs[k].sources;
            s.vendor_id = devs[k].vendor;
            s.product_id = devs[k].product;
            s.player_index = slot;
            std::snprintf(s.device_name, sizeof(s.device_name), "%s", devs[k].name);
            GpNotify n{};
            n.connected = true;
            n.slot = slot;
            n.controller = s.controller_obj;
            n.device_id = s.device_id;
            std::snprintf(n.name, sizeof(n.name), "%s", s.device_name);
            notes[nnotes++] = n;
        }
    }

    for (int i = 0; i < nnotes; ++i) {
        const GpNotify &n = notes[i];
        if (n.connected) {
            gp_finish_connect(n.slot, n.name);
        } else {
            gp_finish_disconnect(n.slot, n.controller, n.device_id);
        }
    }
}

/* ============================================================================
 * Android input event handling (Layer 1)
 * ============================================================================ */

static int32_t gp_keycode_to_btn(int32_t keycode) {
    switch (keycode) {
        case AKEYCODE_BUTTON_A:      return BTN_A;
        case AKEYCODE_BUTTON_B:      return BTN_B;
        case AKEYCODE_BUTTON_X:      return BTN_X;
        case AKEYCODE_BUTTON_Y:      return BTN_Y;
        case AKEYCODE_BUTTON_L1:     return BTN_L1;
        case AKEYCODE_BUTTON_R1:     return BTN_R1;
        case AKEYCODE_BUTTON_L2:     return BTN_LT;
        case AKEYCODE_BUTTON_R2:     return BTN_RT;
        case AKEYCODE_BUTTON_THUMBL: return BTN_L3;
        case AKEYCODE_BUTTON_THUMBR: return BTN_R3;
        case AKEYCODE_DPAD_UP:       return BTN_DPAD_UP;
        case AKEYCODE_DPAD_DOWN:     return BTN_DPAD_DOWN;
        case AKEYCODE_DPAD_LEFT:     return BTN_DPAD_LEFT;
        case AKEYCODE_DPAD_RIGHT:    return BTN_DPAD_RIGHT;
        /* Xbox B maps to Android BACK; only gamepad-routed events reach here */
        case AKEYCODE_BACK:          return BTN_B;
        default:                     return -1;
    }
}

static bool gp_keycode_is_pause(int32_t keycode) {
    return keycode == AKEYCODE_BUTTON_START || keycode == AKEYCODE_BUTTON_MODE ||
           keycode == AKEYCODE_MENU;
}

static void gp_handle_key_event(const AInputEvent *event, int32_t source) {
    const int32_t device_id = AInputEvent_getDeviceId(event);
    const int32_t keycode = AKeyEvent_getKeyCode(event);
    const int32_t scan = AKeyEvent_getScanCode(event);
    const int32_t action = AKeyEvent_getAction(event);
    const bool down = (action == AKEY_EVENT_ACTION_DOWN || action == AKEY_EVENT_ACTION_MULTIPLE);
    const bool up = (action == AKEY_EVENT_ACTION_UP);
    if (!down && !up) return;

    bool created = false;
    const int slot = gp_acquire_slot(device_id, source, &created);
    if (slot < 0) return;

    void *paused_cb = nullptr;
    void *controller = nullptr;
    int mapped_btn = -1;
    bool pause_triggered = false;
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        SlotState &s = g_slots[slot];
        mapped_btn = gp_keycode_to_btn(keycode);
        if (mapped_btn >= 0) {
            if (down) s.key_mask |= (1u << mapped_btn);
            else      s.key_mask &= ~(1u << mapped_btn);
        } else if (gp_keycode_is_pause(keycode)) {
            if (down && s.paused_handler) {
                pause_triggered = true;
                paused_cb = s.paused_handler;
                controller = s.controller_obj;
            }
        }
    }
    gp_log("KEY slot=%d dev=%d src=0x%x key=%d scan=%d action=%d -> btn=%d%s", slot, device_id,
           source, keycode, scan, action, mapped_btn, pause_triggered ? " PAUSE" : "");
    if (pause_triggered && paused_cb) {
        gp_invoke_block_1(paused_cb, controller);
    }
}

static void gp_handle_motion_event(const AInputEvent *event, int32_t source) {
    const int32_t device_id = AInputEvent_getDeviceId(event);
    const int32_t action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;

    bool created = false;
    const int slot = gp_acquire_slot(device_id, source, &created);
    if (slot < 0) return;

    float vals[kRawAxes];
    for (int ax = 0; ax < kRawAxes; ++ax) {
        float v = AMotionEvent_getAxisValue(event, ax, 0);
        if (!std::isfinite(v)) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        vals[ax] = v;
    }

    bool do_log = false;
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        SlotState &s = g_slots[slot];
        for (int ax = 0; ax < kRawAxes; ++ax) s.raw_axis[ax] = vals[ax];

        if (std::fabs(vals[AMOTION_EVENT_AXIS_RX]) > 0.05f || std::fabs(vals[AMOTION_EVENT_AXIS_RY]) > 0.05f)
            s.rx_active = true;
        if (std::fabs(vals[AMOTION_EVENT_AXIS_Z]) > 0.05f || std::fabs(vals[AMOTION_EVENT_AXIS_RZ]) > 0.05f)
            s.z_active = true;
        if (vals[AMOTION_EVENT_AXIS_Z] < -0.05f || vals[AMOTION_EVENT_AXIS_RZ] < -0.05f)
            s.z_negative_seen = true;
        if (vals[AMOTION_EVENT_AXIS_LTRIGGER] > 0.05f) s.lt_axis_seen = true;
        if (vals[AMOTION_EVENT_AXIS_RTRIGGER] > 0.05f) s.rt_axis_seen = true;

        if (g_log_enabled.load(std::memory_order_relaxed)) {
            const uint64_t now = gp_now_ms();
            if (created || now - s.last_axis_log_ms >= 80) {
                s.last_axis_log_ms = now;
                do_log = true;
            }
        }
    }

    if (do_log) {
        char line[400];
        int off = 0;
        off += std::snprintf(line + off, sizeof(line) - (size_t)off,
                             "AXIS slot=%d dev=%d src=0x%x act=%d", slot, device_id, source, action);
        for (int ax = 0; ax < kRawAxes && off < (int)sizeof(line) - 24; ++ax) {
            if (std::fabs(vals[ax]) > 0.005f) {
                off += std::snprintf(line + off, sizeof(line) - (size_t)off, " [%d]=%.2f", ax, vals[ax]);
            }
        }
        float lx, ly, rx, ry, lt, rt;
        {
            std::lock_guard<std::mutex> lk(g_gp_mutex);
            const SlotState &s = g_slots[slot];
            lx = gp_left_x_locked(s); ly = gp_left_y_locked(s);
            rx = gp_right_x_locked(s); ry = gp_right_y_locked(s);
            lt = gp_trigger_l_locked(s); rt = gp_trigger_r_locked(s);
        }
        std::snprintf(line + off, sizeof(line) - (size_t)off, " -> L(%.2f,%.2f) R(%.2f,%.2f) T(%.2f,%.2f)",
                      lx, ly, rx, ry, lt, rt);
        gp_log("%s", line);
    }
}

/* ============================================================================
 * JNI InputManager enumeration (hotplug)
 * ============================================================================ */

static void gp_sync_from_input_manager() {
    if (!g_vm || !g_activity_ref) return;
    JNIEnv *env = nullptr;
    bool did_attach = false;
    jint rc = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (rc == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(reinterpret_cast<JNIEnv **>(&env), nullptr) != JNI_OK) return;
        did_attach = true;
    } else if (rc != JNI_OK || !env) {
        return;
    }

    GpDevInfo devs[kMaxDevs];
    int ndev = 0;
    bool got_list = false;

    env->PushLocalFrame(96);
    jclass cls_act = env->GetObjectClass(g_activity_ref);
    jmethodID mid_get_service = cls_act
        ? env->GetMethodID(cls_act, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;")
        : nullptr;
    jobject im = nullptr;
    if (mid_get_service) {
        jstring svc = env->NewStringUTF("input");
        im = env->CallObjectMethod(g_activity_ref, mid_get_service, svc);
        if (env->ExceptionCheck()) { env->ExceptionClear(); im = nullptr; }
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }

    if (im) {
        jclass cls_im = env->GetObjectClass(im);
        jmethodID mid_ids = cls_im ? env->GetMethodID(cls_im, "getInputDeviceIds", "()[I") : nullptr;
        jmethodID mid_dev = cls_im ? env->GetMethodID(cls_im, "getInputDevice", "(I)Landroid/view/InputDevice;") : nullptr;
        if (env->ExceptionCheck()) env->ExceptionClear();
        jintArray ids = (mid_ids && mid_dev) ? (jintArray)env->CallObjectMethod(im, mid_ids) : nullptr;
        if (env->ExceptionCheck()) { env->ExceptionClear(); ids = nullptr; }

        if (ids) {
            got_list = true;
            jsize n = env->GetArrayLength(ids);
            jint idbuf[32];
            if (n > 32) n = 32;
            env->GetIntArrayRegion(ids, 0, n, idbuf);
            if (env->ExceptionCheck()) { env->ExceptionClear(); n = 0; }

            for (jsize i = 0; i < n && ndev < kMaxDevs; ++i) {
                jobject dev = env->CallObjectMethod(im, mid_dev, idbuf[i]);
                if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
                if (!dev) continue;
                jclass cls_dev = env->GetObjectClass(dev);
                if (!cls_dev) continue;
                jmethodID mid_src  = env->GetMethodID(cls_dev, "getSources", "()I");
                jmethodID mid_vid  = env->GetMethodID(cls_dev, "getVendorId", "()I");
                jmethodID mid_pid  = env->GetMethodID(cls_dev, "getProductId", "()I");
                jmethodID mid_name = env->GetMethodID(cls_dev, "getName", "()Ljava/lang/String;");
                if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
                if (!mid_src) continue;

                jint sources = env->CallIntMethod(dev, mid_src);
                if (env->ExceptionCheck()) { env->ExceptionClear(); continue; }
                if (!gp_sources_are_gamepad(sources)) continue;

                GpDevInfo &d = devs[ndev];
                std::memset(&d, 0, sizeof(d));
                d.id = (int32_t)idbuf[i];
                d.sources = (int32_t)sources;
                if (mid_vid) {
                    d.vendor = env->CallIntMethod(dev, mid_vid);
                    if (env->ExceptionCheck()) { env->ExceptionClear(); }
                }
                if (mid_pid) {
                    d.product = env->CallIntMethod(dev, mid_pid);
                    if (env->ExceptionCheck()) { env->ExceptionClear(); }
                }
                if (mid_name) {
                    jstring js = (jstring)env->CallObjectMethod(dev, mid_name);
                    if (env->ExceptionCheck()) { env->ExceptionClear(); js = nullptr; }
                    if (js) {
                        const char *utf = env->GetStringUTFChars(js, nullptr);
                        if (utf) {
                            std::snprintf(d.name, sizeof(d.name), "%s", utf);
                            env->ReleaseStringUTFChars(js, utf);
                        }
                    }
                }
                ndev++;
            }
        }
    }
    env->PopLocalFrame(nullptr);
    if (did_attach) g_vm->DetachCurrentThread();

    if (got_list) gp_apply_enumeration(devs, ndev);
}

/* ============================================================================
 * Public API
 * ============================================================================ */

} // namespace

extern "C" {

void oh2_platform_gamepad_set_activity(struct ANativeActivity *activity) {
    if (!activity) return;
    if (activity->vm) g_vm = activity->vm;
    if (!g_vm) return;

    /* Never trust activity->env here: this may run on the native glue thread,
     * where the cached env belongs to the UI thread. Always resolve/attach on
     * the calling thread. */
    JNIEnv *env = nullptr;
    jint rc = g_vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (rc == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(reinterpret_cast<JNIEnv **>(&env), nullptr) != JNI_OK) {
            return;
        }
    } else if (rc != JNI_OK || !env) {
        return;
    }
    if (activity->clazz && !g_activity_ref) {
        g_activity_ref = env->NewGlobalRef(activity->clazz);
    }
}

void oh2_platform_gamepad_register(void) {
    const char *root = oh2_objc_get_bundle_root();
    if (root && root[0]) {
        char path[600];
        std::snprintf(path, sizeof(path), "%s/.oh2_gamepad_log", root);
        if (FILE *fp = std::fopen(path, "rb")) {
            g_log_enabled.store(true, std::memory_order_relaxed);
            std::fclose(fp);
        }
    }
    gp_register_objc_locked_phase();
    {
        std::lock_guard<std::mutex> lk(g_gp_mutex);
        gp_build_trees_locked();
        gp_rebuild_controllers_array_locked();
    }
    gp_log("gamepad bridge registered (log_enabled=%d bundle_root=%s)",
           g_log_enabled.load() ? 1 : 0, root ? root : "(null)");
}

void oh2_platform_gamepad_shutdown(void) {
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    for (int i = 0; i < kMaxSlots; ++i) {
        if (g_slots[i].connected) {
            gp_reset_state_locked(g_slots[i]);
            g_slots[i].connected = false;
            g_slots[i].device_id = -1;
        }
    }
    gp_rebuild_controllers_array_locked();
}

int oh2_platform_gamepad_handle_input_event(const AInputEvent *event) {
    if (!event) return 0;
    const int32_t type = AInputEvent_getType(event);
    const int32_t source = AInputEvent_getSource(event);
    const int32_t device_id = AInputEvent_getDeviceId(event);
    const bool gp_src = gp_source_is_gamepad(source);
    if (!gp_src && gp_find_slot_by_device(device_id) < 0) {
        return 0;
    }
    if (type == AINPUT_EVENT_TYPE_KEY) {
        gp_handle_key_event(event, source);
        return 1;
    }
    if (type == AINPUT_EVENT_TYPE_MOTION) {
        gp_handle_motion_event(event, source);
        return 1;
    }
    return gp_src ? 1 : 0;
}

void oh2_platform_gamepad_poll(void) {
    static uint64_t last_poll_ms = 0;
    const uint64_t now = gp_now_ms();
    if (last_poll_ms != 0 && now - last_poll_ms < 400) return;
    last_poll_ms = now;
    gp_sync_from_input_manager();
}

int oh2_platform_gamepad_connected_count(void) {
    std::lock_guard<std::mutex> lk(g_gp_mutex);
    int n = 0;
    for (int i = 0; i < kMaxSlots; ++i) {
        if (g_slots[i].connected) n++;
    }
    return n;
}

} // extern "C"
