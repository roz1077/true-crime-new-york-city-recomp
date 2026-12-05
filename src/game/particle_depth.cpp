#include "game_addresses.h"
#include "core/dev_env.h"
// Axis-aligned particle quads (0x241DD0, mode 0 in 0x242930): reverse their screen Z.
//
// This is a bug in the original Xbox release, not in the port.
//
// Both 0x241DD0 (mode 0, axis-aligned particle quads such as blinking light coronas) and
// 0x242140 (mode 1, rotated particle quads such as fire/smoke/sparks) project each particle's
// world position through the same camera matrix at [edi+0x110..0x140], which produces standard
// D3D NDC depth (0 = near, 1 = far). The Xbox scene depth buffer is reversed-Z (16777215 =
// near, 0 = far, cleared to 0.0, tested with D3DCMP_GREATEREQUAL).
//
// 0x242140 converts NDC depth correctly: z = (1.0 - ndc_z) * 16777215.0 (at 0x2424FF..0x24252A).
// 0x241DD0 omits the `1.0 -` and computes z = ndc_z * 16777215.0 (at 0x241F83..0x241F95).
// Because ndc_z approaches 1.0 with distance, distant mode-0 particles—such as the blinking
// blue subway light coronas behind the underground tomb walls—get pushed close to the near
// plane (~16.7M) and draw straight through intervening walls and characters.
//
// Replacing z with (16777215.0f - z) on the four D3DDevice_SetVertexData4f (0x2BC8B0) calls
// emitted inside 0x241DD0 matches 0x242140's reversed-Z convention.
// XBE_PARTICLE_DEPTH_FIX=0 restores the original Xbox behaviour for comparison.

#include <cstdint>

#include "xdk/hle.h"

namespace {

constexpr float kDepth24Max = 16777215.0f;

const bool g_enabled = [] {
    if (const char *e = DevEnv("XBE_PARTICLE_DEPTH_FIX"); e && e[0] == '0') return false;
    return true;
}();

thread_local bool g_in_axis_aligned_particle = false;

} // namespace

X86_EXTERN_FUNC(__imp__sub_00241DD0);
X86_FUNC(sub_00241DD0) {
    if (!g_enabled) {
        __imp__sub_00241DD0(ctx, base);
        return;
    }
    const bool prev = g_in_axis_aligned_particle;
    g_in_axis_aligned_particle = true;
    __imp__sub_00241DD0(ctx, base);
    g_in_axis_aligned_particle = prev;
}

X86_EXTERN_FUNC(__imp__sub_002BC8B0);
X86_FUNC(sub_002BC8B0) {
    if (g_in_axis_aligned_particle && X86_MEM32(ctx.esp + 0x04u) == 0u) {
        const float z = X86_MEMF32(ctx.esp + 0x10u);
        X86_MEMF32(ctx.esp + 0x10u) = kDepth24Max - z;
    }
    __imp__sub_002BC8B0(ctx, base);
}
