#include "game_addresses.h"
// Field of view for the gameplay camera.
//
// The renderer (global object 0x36FE80) builds its perspective projection in
// 0x245BB0 (finite far plane, 0x22CFD0) or 0x245CE0 (infinite far plane,
// 0x22D0D0). Both are thiscall with one float, k: the camera's focal scale,
// cot(fov / 2). The matrix's x and y scales are k times renderer +0x08 and
// +0x10 (0.75 and 1.333 at 16:9), so the horizontal field of view is
// 2 * atan(1 / (k * [+0x08])). Aiming raises k (1.6 to 2.414), which zooms in.
//
// The gameplay camera passes its own k (camera +0x184) from two sites, 0x7E1B5
// and 0xA7553; menus, loading screens and previews pass constants or use other
// renderer objects and keep their framing. fov_percent scales tan(fov / 2),
// that is divides k, at those two sites only, so aiming still zooms relative
// to it. XBE_TRACE_CAMERA=1 logs each change.

#include <algorithm>
#include "core/dev_env.h"
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "app/app.h"
#include "common/graphics_choices.h"
#include "common/graphics_menu.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
void DrawRingInDistantPass(uint8_t *base, X86Context &ctx);  // city_stream.cpp

namespace {

constexpr uint32_t kRenderer = TC_ADDR(0x36FE80);
// return addresses of the gameplay camera's projection calls
constexpr uint32_t kGameplayProjection[] = {TC_ADDR(0x0007E1BA), TC_ADDR(0x000A7558)};
// renderer fields: x and y scale per unit k, near and far planes
constexpr uint32_t kScaleX = 0x08, kScaleY = 0x10, kNear = 0x1C, kFar = 0x20;

bool Tracing() {
    static const bool on = DevEnv("XBE_TRACE_CAMERA") != nullptr;
    return on;
}

float F32(uint8_t *base, uint32_t address) {
    float f;
    std::memcpy(&f, base + address, 4);
    return f;
}

// the field of view for a projection scale (cot of the half angle)
float Degrees(float scale) { return scale > 0 ? std::atan(1.0f / scale) * 360.0f / 3.14159265358979f : 0.0f; }

// a projection call on the shared renderer from one of the gameplay camera's sites
bool GameplayProjection(X86Context &ctx, uint8_t *base) {
    const uint32_t ret = X86_MEM32(ctx.esp);
    return ctx.ecx == kRenderer && std::ranges::find(kGameplayProjection, ret) != std::end(kGameplayProjection);
}

// Applies fov_percent to the k argument of a projection call from the gameplay camera.
void AdjustProjection(X86Context &ctx, uint8_t *base, const char *which, bool gameplay) {
    const uint32_t self = ctx.ecx, ret = X86_MEM32(ctx.esp), arg = ctx.esp + 4;
    if (self != kRenderer) return;
    const float k = F32(base, arg), scale_x = F32(base, self + kScaleX), scale_y = F32(base, self + kScaleY);
    if (gameplay) game::g_camera_fov_degrees.store(Degrees(k * scale_x));
    if (Tracing()) {
        static thread_local uint32_t last[2] = {};
        const uint32_t now[2] = {ret, X86_MEM32(arg)};
        if (std::memcmp(now, last, sizeof(now))) {
            std::memcpy(last, now, sizeof(now));
            LOGR("camera: %s from %08X k=%g near %g far %g -> fov %.1f x %.1f deg%s", which, ret, k,
                 F32(base, self + kNear), F32(base, self + kFar), Degrees(k * scale_x), Degrees(k * scale_y),
                 gameplay ? " (gameplay)" : "");
        }
    }
    const uint32_t percent = [] {
        app::SettingsLock lock;
        return game::choices::ClampFovPercent(game::g_fov_percent);
    }();
    if (!gameplay || percent == 100) return;
    const float scaled = k * 100.0f / float(percent);
    std::memcpy(base + arg, &scaled, 4); // the caller's pushed argument
}

// Temporarily widen the gameplay projection to the frame's aspect ratio. Other users of the renderer's
// horizontal scale, including the HUD and picture-in-picture, see the guest value.
void RunProjection(X86Context &ctx, uint8_t *base, const char *which, void (*original)(X86Context &, uint8_t *)) {
    const bool gameplay = GameplayProjection(ctx, base);
    const float previous = gameplay ? F32(base, kRenderer + kScaleX) : 0.0f;
    constexpr float kWideAspect = 16.0f / 9.0f;
    // 0.75 is the game's x scale for a 16:9 picture; other set-ups keep the game's own
    const bool adjust = gameplay && previous == 0.75f;
    if (adjust) {
        const float scale = previous * kWideAspect / app::AspectRatio();
        std::memcpy(base + kRenderer + kScaleX, &scale, sizeof(scale));
    }
    AdjustProjection(ctx, base, which, gameplay);
    if (gameplay) {  // TAA's reprojection: the projection's scales as this call builds them
        const float k = F32(base, ctx.esp + 4);
        std::lock_guard lock(gpu::g_camera_mutex);
        gpu::g_camera_now.xs = k * F32(base, kRenderer + kScaleX);
        gpu::g_camera_now.ys = k * F32(base, kRenderer + kScaleY);
        gpu::g_camera_now.near_z = F32(base, kRenderer + kNear);
        // the infinite projection (0x245CE0) has no far plane
        gpu::g_camera_now.far_z = std::strcmp(which, "infinite projection") == 0 ? 0.0f : F32(base, kRenderer + kFar);
    }
    original(ctx, base);
    if (adjust) std::memcpy(base + kRenderer + kScaleX, &previous, sizeof(previous));
}

} // namespace

X86_EXTERN_FUNC(__imp__sub_00245BB0);
X86_FUNC(sub_00245BB0) { RunProjection(ctx, base, "projection", __imp__sub_00245BB0); }

X86_EXTERN_FUNC(__imp__sub_00245CE0);
X86_FUNC(sub_00245CE0) { RunProjection(ctx, base, "infinite projection", __imp__sub_00245CE0); }

// Apply the depth priority after the guest's vertex program, which can
// upload its own viewport constants after the viewport is set. The guest
// depth clip still sees the original depth and preserves the mesh coverage.
X86_EXTERN_FUNC(__imp__sub_002453C0);
X86_FUNC(sub_002453C0) {
    constexpr uint32_t kDistantCityViewportReturn = TC_ADDR(0x13F188);
    constexpr uint32_t kRestoreCityViewportReturn = TC_ADDR(0x13F3DA);
    const uint32_t caller = X86_MEM32(ctx.esp);
    if (caller == kDistantCityViewportReturn || caller == kRestoreCityViewportReturn) {
        const bool enabled = [] {
            app::SettingsLock settings_lock;
            return app::Get().building_seam_fix;
        }();
        std::lock_guard lock(d3d::Lock());
        auto &state = d3d::State();
        // A full-range pass includes scenery that needs its original depth.
        const bool distant = enabled && caller == kDistantCityViewportReturn && state.zclip_on &&
                             state.zclip[0] >= 0 && state.zclip[1] > state.zclip[0] &&
                             state.zclip[1] < state.zscale;
        state.program_depth_scale = distant ? 1.0f / 32.0f : 1.0f;
    }
    __imp__sub_002453C0(ctx, base);
}

struct DeferredBucket0 {
    bool active = false;
    uint32_t this_ptr = 0;
    uint32_t renderer = 0;
};
thread_local DeferredBucket0 g_deferred_bucket0{};

bool CrosshairOverSmokeEnabled() {
    static const bool enabled = [] {
        const char *e = DevEnv("TCNYC_CROSSHAIR_OVER_SMOKE");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    return enabled;
}

// The sun: two additive quads about 745 units out, drawn through 0x21C800 from 0x144755 and 0x15002F with
// no depth write, so whatever is drawn nearer hides them. The seam fix above pushes the distant city 32 times
// further back in depth, which put it behind the sun, and the sun showed through the far buildings. With the
// fix on, the sun gets the same scale, so the two keep the console's order.
//
// In the main translucent pass (0x139839 -> 0x21C800(0, 0xFF)), bucket 0 (the 3D crosshair and foreground
// overlays) normally runs before 0x13983F -> 0x1B8720 draws smoke/fire particles, letting smoke blend over
// the crosshair. Deferring bucket 0 until right after 0x1B8720 completes draws the crosshair on top of smoke.
// TCNYC_CROSSHAIR_OVER_SMOKE=0 restores original ordering.
X86_EXTERN_FUNC(__imp__sub_0021C800);

namespace {
bool CutoutBeforeGlassEnabled() {
    static const bool enabled = [] {
        const char *flag = DevEnv("TCNYC_CUTOUT_BEFORE_GLASS");
        return !(flag && std::strcmp(flag, "0") == 0);
    }();
    return enabled;
}

// True for translucent-queue mesh entries whose translucent submeshes (indices
// n0 .. n0+n1-1) are all opaque-alpha 2-pass cutouts (blend mode 0xC0, material
// alpha 0xFF, object alpha 1.0, mesh ZWrite on). Semi-transparent glass (e.g.
// display cabinets with alpha 0x70), additive (0x40), multiplicative (0x80),
// fading objects, and ZWrite-off meshes return false so they draw in Pass 2
// after all cutouts have written depth.
bool IsDepthWritingCutout(uint8_t *base, uint32_t entry) {
    constexpr uint32_t kMeshTranslucentDraw = TC_ADDR(0x00241010u);
    if (!entry || !mem::IsCommitted(entry + 0x17u)) return false;
    if (X86_MEM32(entry) != kMeshTranslucentDraw) return false;
    if (F32(base, entry + 0x14u) < 0.99f) return false;
    const uint32_t mesh = X86_MEM32(entry + 0x08u);
    if (!mesh || !mem::IsCommitted(mesh + 0x4Fu)) return false;
    if ((X86_MEM8(mesh + 0x01u) & 0x02u) != 0u) return false;
    const uint32_t n_opaque = X86_MEM16(mesh + 0x04u);
    const uint32_t n_trans = X86_MEM16(mesh + 0x06u);
    const uint32_t count = n_opaque + n_trans;
    if (n_trans == 0u || count > 256u) return false;
    uint32_t sub = mesh + 0x50u;
    for (uint32_t i = 0; i < count; ++i) {
        if (!mem::IsCommitted(sub + 0x13u)) return false;
        if (i >= n_opaque) {
            const uint16_t flags = X86_MEM16(sub + 0x0Cu);
            if ((flags & 0xC0u) != 0xC0u) return false;
            if (X86_MEM8(sub + 0x13u) != 0xFFu) return false;
        }
        const uint32_t stages = X86_MEM8(sub + 0x01u);
        sub += 0x0Cu + stages * 12u;
    }
    return true;
}

void DrainTranslucentCutoutFirst(X86Context &ctx, uint8_t *base, uint32_t this_ptr, uint32_t renderer,
                                 uint32_t min_bucket, uint32_t max_bucket) {
    uint32_t trans_head[256] = {};
    bool any_cutout = false;
    bool any_trans = false;
    for (uint32_t b = min_bucket; b <= max_bucket; ++b) {
        uint32_t node = X86_MEM32(this_ptr + b * 4u);
        if (!node) continue;
        uint32_t c_head = 0, c_tail = 0;
        uint32_t t_head = 0, t_tail = 0;
        for (uint32_t guard = 0; node && guard < 4096u && mem::IsCommitted(node + 7u); ++guard) {
            const uint32_t next = X86_MEM32(node + 4u);
            X86_MEM32(node + 4u) = 0u;
            if (IsDepthWritingCutout(base, node)) {
                if (c_tail) X86_MEM32(c_tail + 4u) = node;
                else c_head = node;
                c_tail = node;
                any_cutout = true;
            } else {
                if (t_tail) X86_MEM32(t_tail + 4u) = node;
                else t_head = node;
                t_tail = node;
                any_trans = true;
            }
            node = next;
        }
        X86_MEM32(this_ptr + b * 4u) = c_head;
        trans_head[b] = t_head;
    }

    auto call_drain = [&](uint32_t lo, uint32_t hi) {
        X86_PUSH32(hi);
        X86_PUSH32(lo);
        X86_PUSH32(renderer);
        X86_PUSH32(0u);
        ctx.ecx = this_ptr;
        __imp__sub_0021C800(ctx, base);
    };

    if (any_cutout) call_drain(min_bucket, max_bucket);
    for (uint32_t b = min_bucket; b <= max_bucket; ++b) X86_MEM32(this_ptr + b * 4u) = trans_head[b];
    if (any_trans || !any_cutout) call_drain(min_bucket, max_bucket);
}
}  // namespace

X86_FUNC(sub_0021C800) {
    constexpr uint32_t kSunReturns[] = {TC_ADDR(0x0014475A), TC_ADDR(0x00150034)};
    constexpr uint32_t kSceneTranslucentReturn = TC_ADDR(0x0013983Eu);
    const uint32_t caller = X86_MEM32(ctx.esp);
    const bool is_sun_return = std::ranges::find(kSunReturns, caller) != std::end(kSunReturns);

    const bool scale_depth = is_sun_return && [] {
        app::SettingsLock settings_lock;
        return app::Get().building_seam_fix;
    }();
    float previous = 1.0f;
    if (scale_depth) {
        std::lock_guard lock(d3d::Lock());
        previous = d3d::State().program_depth_scale;
        d3d::State().program_depth_scale = 1.0f / 32.0f;
    }
    auto restore_depth = [&] {
        if (scale_depth) {
            std::lock_guard lock(d3d::Lock());
            d3d::State().program_depth_scale = previous;
        }
    };

    const uint32_t this_ptr = ctx.ecx;
    if (this_ptr && mem::IsCommitted(ctx.esp + 12u) &&
        mem::IsCommitted(this_ptr) && mem::IsCommitted(this_ptr + 0x400u)) {
        const uint32_t renderer = X86_MEM32(ctx.esp + 4u);
        const uint32_t min_bucket = X86_MEM32(ctx.esp + 8u);
        const uint32_t max_bucket = X86_MEM32(ctx.esp + 12u);
        const bool defer_b0 = caller == kSceneTranslucentReturn && CrosshairOverSmokeEnabled() &&
                              min_bucket == 0u && max_bucket == 0xFFu && X86_MEM32(this_ptr) != 0u;
        const bool split_cutout = CutoutBeforeGlassEnabled() && min_bucket <= 1u && max_bucket == 0xFFu;
        if (defer_b0 || split_cutout) {
            const X86Context saved = ctx;
            const uint32_t lo = defer_b0 ? 1u : min_bucket;
            if (split_cutout) {
                DrainTranslucentCutoutFirst(ctx, base, this_ptr, renderer, lo, max_bucket);
            } else {
                X86_PUSH32(max_bucket);
                X86_PUSH32(lo);
                X86_PUSH32(renderer);
                X86_PUSH32(0u);
                ctx.ecx = this_ptr;
                __imp__sub_0021C800(ctx, base);
            }
            if (defer_b0) g_deferred_bucket0 = {true, this_ptr, renderer};
            ctx.ebx = saved.ebx;
            ctx.esi = saved.esi;
            ctx.edi = saved.edi;
            ctx.ebp = saved.ebp;
            ctx.eax = 0u;
            ctx.esp = saved.esp + 16u;
            restore_depth();
            return;
        }
    }

    __imp__sub_0021C800(ctx, base);
    restore_depth();
}

X86_EXTERN_FUNC(__imp__sub_00139880);
X86_FUNC(sub_00139880) {
    __imp__sub_00139880(ctx, base);
    if (!g_deferred_bucket0.active) return;

    const DeferredBucket0 deferred = g_deferred_bucket0;
    g_deferred_bucket0.active = false;

    const X86Context saved = ctx;
    X86_PUSH32(0u);
    X86_PUSH32(0u);
    X86_PUSH32(deferred.renderer);
    X86_PUSH32(0u);
    ctx.ecx = deferred.this_ptr;
    __imp__sub_0021C800(ctx, base);
    X86_MEM32(deferred.this_ptr + 0x400u) = 0u;
    ctx = saved;
}

// The distant city's skyline: a strip of building cut-outs drawn by 0x13C390 from 0x13F2BB (and, while
// cross-fading out the previous district's skyline, from 0x13F353), inside the distant-city pass. Its texture
// is plain white and the game's fog leaves it nearly unfogged, so on the console too it stands out as a white
// silhouette between the buildings. Drawn entirely in the fog colour, it reads as far-off city in the haze; its
// cut-out alpha is kept. (Left out, the sky's bare horizon band shows instead.)
X86_EXTERN_FUNC(__imp__sub_0013C390);
X86_FUNC(sub_0013C390) {
    constexpr uint32_t kSkylineReturn = TC_ADDR(0x0013F2BB);
    constexpr uint32_t kSkylineFadeReturn = TC_ADDR(0x0013F353);
    const uint32_t ret = X86_MEM32(ctx.esp);
    if (ret != kSkylineReturn && ret != kSkylineFadeReturn) {
        __imp__sub_0013C390(ctx, base);
        return;
    }
    if (ret == kSkylineReturn) {
        // the outer city ring draws here, after the game's distant cells and before the skyline (city_stream.cpp)
        ::DrawRingInDistantPass(base, ctx);
    }
    {
        std::lock_guard lock(d3d::Lock());
        d3d::State().fog_full = true;
    }
    __imp__sub_0013C390(ctx, base);
    std::lock_guard lock(d3d::Lock());
    d3d::State().fog_full = false;
}

// Comparison mode for the scene submission's distant-city pass.
X86_EXTERN_FUNC(__imp__sub_0013F090);
X86_FUNC(sub_0013F090) {
    static const bool hide = [] {
        const char *value = DevEnv("XBE_HIDE_DISTANT_CITY");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (hide && X86_MEM32(ctx.esp) == TC_ADDR(0x142CEE)) {
        ctx.eax = 0;
        ctx.esp += 8; // Return address and the renderer argument.
        return;
    }
    __imp__sub_0013F090(ctx, base);
}
