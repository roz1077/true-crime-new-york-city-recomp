#include "game_addresses.h"
#include "core/dev_env.h"
// Local-player bullet raycast unthrottling.
//
// In the original game, sub_000E92B0 limits projectile raycasts to 2 per tick
// ([0x37BD54] < 2), deferring extra shots to later ticks where fast-moving
// vehicles have already moved past the stale segment.
//
// For local-player bullets, bypass the 2/tick cap so shots resolve on the
// current tick against up-to-date positions while keeping the original Xbox
// vehicle, tire, and occupant raycast/collision behavior intact.
// TCNYC_VEHICLE_AIM_FIX=0 restores original queueing behaviour.

#include <cstdint>

#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kPlayer = TC_ADDR(0x0037D284u);
constexpr uint32_t kBulletRaycastCount = TC_ADDR(0x0037BD54u);

bool FixEnabled() {
    static const bool enabled = [] {
        const char *e = DevEnv("TCNYC_VEHICLE_AIM_FIX");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    return enabled;
}

} // namespace

X86_EXTERN_FUNC(__imp__sub_000E92B0);
X86_FUNC(sub_000E92B0) {
    const uint32_t bullet = ctx.ecx;
    if (!FixEnabled() || !bullet || !mem::IsCommitted(bullet + 0x374u) || !mem::IsCommitted(kPlayer) ||
        !mem::IsCommitted(kBulletRaycastCount)) {
        __imp__sub_000E92B0(ctx, base);
        return;
    }

    const uint32_t shooter = X86_MEM32(bullet + 0x370u);
    const uint32_t player = X86_MEM32(kPlayer);
    if (!player || shooter != player) {
        __imp__sub_000E92B0(ctx, base);
        return;
    }

    // Bypass the 2/tick global bullet raycast cap for local-player shots so they
    // resolve against current positions rather than being queued onto stale ticks.
    const uint32_t saved_count = X86_MEM32(kBulletRaycastCount);
    const bool capped = saved_count >= 2u;
    if (capped) X86_MEM32(kBulletRaycastCount) = 1u;

    __imp__sub_000E92B0(ctx, base);

    if (capped) X86_MEM32(kBulletRaycastCount) = saved_count;
}
