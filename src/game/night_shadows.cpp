#include "game_addresses.h"
#include "core/dev_env.h"
// Night shadows that pop in and out.
//
// Each frame 0x143650 takes the scene's shadow light: a vector at 0x37F8D0 (a direction with w 0 for the moon,
// a position with w 1 for a street lamp), its colour at 0x37F8BC and its strength at 0x37F8F0. When the light
// changes it fades the shadow out and the new one in, about a second each way. At night the light chosen flips
// between the moon and nearby lamps as the player moves or turns the camera, sometimes every few frames, so
// the shadows keep fading away and back. The console does the same.
//
// The shadow pass keeps using the light it has committed to until another one has been the game's choice for
// kSettle frames, and if the game finds no light at all it keeps the last one for up to kHoldNone frames.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"

#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "level_generation.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kLight = TC_ADDR(0x37F8D0), kColour = TC_ADDR(0x37F8BC), kStrength = TC_ADDR(0x37F8F0);
constexpr int kSettle = 30;               // frames (0.5 s at 60 fps)
constexpr int kHoldNone = 300;            // frames (5 s at 60 fps)
constexpr float kSceneJump = 40.0f;       // world units in one frame: a load, door, or teleport, not movement
constexpr float kMaxLampDistance = 60.0f; // beyond this, a point lamp belongs to another area and must not be held
constexpr float kMaxFitBasis = 50.0f;     // clean projector basis is ~1-25; ground-level explosion (~84) and radial-spoke (>1000) fits blow up
constexpr float kStencilShadowBackExpand = 90.0f; // extra radius for building stencil shadow volume gather behind camera

struct Light {
    uint8_t vec[16];
    uint32_t colour;
    float strength;
    bool operator==(const Light &o) const {
        return !std::memcmp(vec, o.vec, 16) && colour == o.colour && strength == o.strength;
    }
};

Light Read(uint8_t *base) {
    Light l;
    std::memcpy(l.vec, base + kLight, 16);
    std::memcpy(&l.colour, base + kColour, 4);
    std::memcpy(&l.strength, base + kStrength, 4);
    return l;
}

void Write(uint8_t *base, const Light &l) {
    std::memcpy(base + kLight, l.vec, 16);
    std::memcpy(base + kColour, &l.colour, 4);
    std::memcpy(base + kStrength, &l.strength, 4);
}

// the same light: same kind and within a unit of it (a lamp's colour flickers slightly from frame to frame)
bool SameLight(const Light &a, const Light &b) {
    float va[4], vb[4];
    std::memcpy(va, a.vec, 16);
    std::memcpy(vb, b.vec, 16);
    if (va[3] != vb[3]) return false;
    float d = 0;
    for (int i = 0; i < 3; i++) d += (va[i] - vb[i]) * (va[i] - vb[i]);
    return d < (va[3] != 0 ? 1.0f : 0.01f);
}

bool g_have = false, g_have_lamp = false, g_lamp_dropped = false;
Light g_committed{}, g_lamp{};
float g_cam_distance = 0, g_drop_distance = 0;
float g_cam[3] = {};
bool g_scene_valid = false;
uint32_t g_scene = 0;

// camera position from the scene's view matrix at +0xD0 of 0x143650's argument
void CameraPosition(uint8_t *base, uint32_t scene, float out[3]) {
    float m[16];
    std::memcpy(m, base + scene + 0xD0, 64);
    for (int j = 0; j < 3; j++)
        out[j] = -(m[12] * m[j * 4] + m[13] * m[j * 4 + 1] + m[14] * m[j * 4 + 2]);
}

// distance from the camera to a lamp
float CameraDistance(uint8_t *base, uint32_t scene, const Light &lamp) {
    float cam[3], p[4];
    CameraPosition(base, scene, cam);
    std::memcpy(p, lamp.vec, 16);
    float d = 0;
    for (int j = 0; j < 3; j++) d += (p[j] - cam[j]) * (p[j] - cam[j]);
    return std::sqrt(d);
}
int g_away_frames = 0, g_none_frames = 0;
int g_fit = -1;  // the last fit of the shadow to the view: -1 not reached, 0 failed, 1 done
float g_fit_basis_max = 0;

bool ShadowCullFixEnabled() {
    static const bool enabled = [] {
        const char *e = DevEnv("TCNYC_SHADOW_CULL_FIX");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    return enabled;
}

bool Tracing() {
    static const bool on = DevEnv("TCNYC_TRACE_SHADOW") != nullptr;
    return on;
}

float F(uint8_t *base, uint32_t a) {
    float f;
    std::memcpy(&f, base + a, 4);
    return f;
}

// TCNYC_TRACE_SHADOW=1: the light choice and outcome, logged when they change
void Trace(uint8_t *base, uint32_t self, const Light &now, const Light &used) {
    if (!Tracing()) return;
    float n[4], c[4];
    std::memcpy(n, now.vec, 16);
    std::memcpy(c, used.vec, 16);
    char line[320];
    std::snprintf(line, sizeof(line),
                  "night shadow: game (%.4g %.4g %.4g %.0f) str %.2f, used (%.4g %.4g %.4g %.0f) str %.2f, away %d none %d, "
                  "%s, fit basis %.3g, fade %.1f, cam %.0f drop %.0f, world %u",
                  n[0], n[1], n[2], n[3], now.strength, c[0], c[1], c[2], c[3], used.strength, g_away_frames,
                  g_none_frames, g_fit < 0 ? "skipped" : g_fit ? "drawn" : "fit failed", g_fit_basis_max,
                  F(base, self + 0x24), g_cam_distance, g_drop_distance, game::LevelGeneration());
    static char last[320];
    static int count = 0;
    if (std::strcmp(line, last) && count < 20000) {
        std::strcpy(last, line);
        count++;
        LOGR("%s", line);
    }
}
// the other lights the game picked while the committed one was not picked, with how often
struct Candidate {
    Light light;
    int frames;
};
Candidate g_candidates[4];
int g_candidate_count = 0;

void Note(const Light &l) {
    for (int i = 0; i < g_candidate_count; i++)
        if (SameLight(l, g_candidates[i].light)) {
            g_candidates[i].light = l;
            g_candidates[i].frames++;
            return;
        }
    if (g_candidate_count < 4) {
        g_candidates[g_candidate_count++] = {l, 1};
        return;
    }
    int least = 0;  // full: replace the least picked
    for (int i = 1; i < 4; i++)
        if (g_candidates[i].frames < g_candidates[least].frames) least = i;
    g_candidates[least] = {l, 1};
}

const Light &MostPicked() {
    int best = 0;
    for (int i = 1; i < g_candidate_count; i++)
        if (g_candidates[i].frames > g_candidates[best].frames) best = i;
    return g_candidates[best].light;
}

// a new level, a new scene, or a jump to another place: do not carry a light across it
void ForgetLights() {
    g_have = false;
    g_have_lamp = false;
    g_lamp_dropped = false;
    g_committed = Light{};
    g_lamp = Light{};
    g_away_frames = g_none_frames = 0;
    g_candidate_count = 0;
    g_cam_distance = g_drop_distance = 0;
}

bool NativeLight() {
    static const bool env_on = DevEnv("TCNYC_SHADOW_NATIVE_LIGHT") != nullptr;
    if (env_on) return true;
    app::SettingsLock lock;
    return !app::Get().night_shadow_stabilizer;
}

float DistanceToVec(const float cam[3], const float vec[4]) {
    const float dx = vec[0] - cam[0], dy = vec[1] - cam[1], dz = vec[2] - cam[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// True when a point light (w != 0) is non-finite or too far from the camera to belong to the current area.
bool IsStalePointLight(const float cam[3], const float vec[4]) {
    if (vec[3] == 0.0f) return false;
    if (!std::isfinite(vec[0]) || !std::isfinite(vec[1]) || !std::isfinite(vec[2]) || !std::isfinite(vec[3]))
        return true;
    return DistanceToVec(cam, vec) > kMaxLampDistance * 1.5f;
}

bool IsStalePointLight(const float cam[3], const Light &light) {
    float v[4];
    std::memcpy(v, light.vec, 16);
    return IsStalePointLight(cam, v);
}

// Snap the game's own shadow-manager light cache ([self+0x30] vec, [self+0x40] colour, [self+0x24] fade)
// so sub_00143650 does not keep projecting a stale interior point light during its ~10-frame fade-out.
void ResetGameShadowState(uint8_t *base, uint32_t self, const Light &now) {
    const float zero = 0.0f;
    std::memcpy(base + self + 0x24u, &zero, 4);
    std::memcpy(base + self + 0x30u, now.vec, 16);
    std::memcpy(base + self + 0x40u, &now.colour, 4);
}

}  // namespace

X86_EXTERN_FUNC(__imp__sub_00143650);
X86_FUNC(sub_00143650) {
    const Light now = Read(base);
    const uint32_t self = ctx.ecx;
    const uint32_t scene = X86_MEM32(ctx.esp + 4);
    const bool native_light = NativeLight();
    // A new level, scene, or camera jump means the previous light belongs to another place. In particular, an
    // interior lamp must not survive the exit to the street: the shadow projector would use the indoor point
    // light for the outdoor scene (radial shadow maps and stretched vehicle shadows).
    float cam[3];
    CameraPosition(base, scene, cam);
    bool moved = false;
    if (g_scene_valid) {
        if (scene != g_scene) {
            moved = true;
        } else if (!std::isfinite(cam[0]) || !std::isfinite(cam[1]) || !std::isfinite(cam[2])) {
            moved = true;
        } else {
            const float dx = cam[0] - g_cam[0], dy = cam[1] - g_cam[1], dz = cam[2] - g_cam[2];
            moved = dx * dx + dy * dy + dz * dz > kSceneJump * kSceneJump;
        }
    }
    static uint32_t generation = game::LevelGeneration();
    if (const uint32_t now_generation = game::LevelGeneration(); now_generation != generation) {
        generation = now_generation;
        moved = true;
    }
    if (moved) {
        if (Tracing())
            LOGR("night shadow: reset after scene %08X -> %08X, cam (%.0f %.0f %.0f)", g_scene, scene, cam[0], cam[1],
                 cam[2]);
        ForgetLights();
        if (!native_light) ResetGameShadowState(base, self, now);
        g_scene_valid = false;
    } else if (!native_light) {
        // Even without a large camera jump, evict any point light that is now far away (e.g. short door transition).
        if (g_have && IsStalePointLight(cam, g_committed)) {
            if (Tracing()) LOGR("night shadow: dropped stale committed lamp");
            ForgetLights();
        }
        float game_active[4];
        std::memcpy(game_active, base + self + 0x30u, 16);
        if (IsStalePointLight(cam, game_active)) {
            if (Tracing()) LOGR("night shadow: reset stale game active lamp");
            ResetGameShadowState(base, self, now);
        }
    }
    g_scene_valid = true;
    g_scene = scene;
    std::memcpy(g_cam, cam, sizeof(g_cam));

    // A lamp's shadow, not the moon's (too faint to see), is what shows at night. When the game falls back to the
    // moon, keep the last lamp until the camera is half as far again from it as where the game let it go.
    float w;
    std::memcpy(&w, now.vec + 12, 4);
    float cam_distance = CameraDistance(base, scene, g_lamp);
    {  // TAA's reprojection: the frame's view matrix
        std::lock_guard lock(gpu::g_camera_mutex);
        std::memcpy(gpu::g_camera_now.view, base + scene + 0xD0, 64);
        gpu::g_camera_now.world_generation = game::LevelGeneration();
        gpu::g_camera_now.serial++;
    }
    Light pick = now;
    if (now.strength != 0.0f && w != 0.0f) {
        g_have_lamp = true;
        g_lamp_dropped = false;
        g_lamp = now;
        cam_distance = CameraDistance(base, scene, g_lamp);
    } else if (g_have_lamp && now.strength != 0.0f) {
        if (!g_lamp_dropped) {
            if (!std::isfinite(cam_distance) || cam_distance > kMaxLampDistance) {
                g_have_lamp = false;
            } else {
                g_lamp_dropped = true;
                g_drop_distance = cam_distance;
            }
        }
        if (g_have_lamp && cam_distance <= g_drop_distance * 1.5f && cam_distance <= kMaxLampDistance * 1.5f)
            pick = g_lamp;
        else
            g_have_lamp = false;
    }
    g_cam_distance = cam_distance;
    const bool none = pick.strength == 0.0f;
    if (!g_have) {
        if (!none) {
            g_have = true;
            g_committed = pick;
        }
    } else if (none) {
        if (++g_none_frames > kHoldNone) g_committed = pick;  // gone for good
    } else {
        g_none_frames = 0;
        if (SameLight(pick, g_committed)) {
            g_committed = pick;  // follow small changes of the same light
            g_away_frames = 0;
            g_candidate_count = 0;
        } else {
            // the committed light has not been picked for a while: move to the one picked most meanwhile,
            // even when the game keeps alternating between several
            Note(pick);
            if (++g_away_frames >= kSettle) {
                g_committed = MostPicked();
                g_away_frames = 0;
                g_candidate_count = 0;
            }
        }
    }
    g_fit = -1;
    g_fit_basis_max = 0;
    const bool use_committed = !native_light && g_have && !(g_committed == now);
    if (!use_committed) {
        __imp__sub_00143650(ctx, base);
    } else {
        Write(base, g_committed);
        __imp__sub_00143650(ctx, base);
        Write(base, now);
    }
    if (g_fit == 0 && g_have_lamp && SameLight(g_lamp, now)) g_have_lamp = false;
    Trace(base, self, now, use_committed ? g_committed : now);
}

namespace tcnyc {

void AdjustShadowGatherRadius(uint32_t ret_addr, float &radius, bool restore) {
    static thread_local float saved_radius = 0.0f;
    static thread_local bool modified = false;
    if (!restore) {
        modified = false;
        if (ShadowCullFixEnabled() && ret_addr == TC_ADDR(0x00149B20u)) {
            saved_radius = radius;
            radius += kStencilShadowBackExpand;
            modified = true;
        }
    } else if (modified) {
        radius = saved_radius;
        modified = false;
    }
}

} // namespace tcnyc

X86_EXTERN_FUNC(__imp__sub_001394D0);
X86_FUNC(sub_001394D0) {
    // 0x149B80: building stencil shadow volume frustum cull against the view frustum.
    // A tall building behind the camera still casts long stencil shadow volumes into view.
    if (ShadowCullFixEnabled() && X86_MEM32(ctx.esp) == TC_ADDR(0x00149B80u)) {
        ctx.eax = (ctx.eax & 0xFFFFFF00u) | 1u;
        ctx.esp += 12u;  // ret 0x08 + return address
        return;
    }
    __imp__sub_001394D0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0025F100);
X86_FUNC(sub_0025F100) {
    const bool ours = X86_MEM32(ctx.esp) == TC_ADDR(0x14396F);
    // The seventh argument receives the fitted projector matrix on success.
    const uint32_t projection = ours ? X86_MEM32(ctx.esp + 0x1C) : 0;
    __imp__sub_0025F100(ctx, base);
    if (!ours) return;
    g_fit = ctx.eax & 0xFF;
    if (g_fit && projection) {
        bool finite = true;
        // Check all 16 entries for finiteness; measure the 3x4 basis (rows 0..2) for blowup.
        for (uint32_t i = 0; i < 16; ++i) {
            const float value = std::abs(F(base, projection + i * 4));
            if (!std::isfinite(value)) {
                finite = false;
                g_fit_basis_max = value;
                break;
            }
            if (i < 12 && value > g_fit_basis_max) g_fit_basis_max = value;
        }
        if (!finite || g_fit_basis_max > kMaxFitBasis) {
            ctx.eax &= ~0xFFu;
            g_fit = 0;
        }
    }
}

