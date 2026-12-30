#include "game_addresses.h"
#include "core/dev_env.h"
// Shooting enemies inside vehicles: test child occupants on the untruncated bullet ray.
//
// In the original game, World::Raycast skips child objects ([obj+0x28] != 0, including
// drivers and passengers inside cars, bikes, and trucks) and passes the parent vehicle to
// sub_002169E0. sub_002169E0 tests the vehicle hull first (0x215A10) and truncates
// the ray endpoint to the vehicle surface BEFORE testing its children via sub_002168C0.
// Because bullets originate at the weapon muzzle rather than the camera reticle ray,
// shots aimed through windshields/cabins or over fairing geometry hit the vehicle hull
// first and truncate before reaching the occupant.
//
// Furthermore, sub_000E92B0 limits projectile raycasts to 2 per tick ([0x37BD54] < 2),
// deferring extra shots to later ticks where fast-moving vehicles have already moved past
// the stale segment.
//
// For local-player bullets, we ensure immediate raycasting on the current tick and, when
// sub_002169E0 visits a vehicle with child objects, test children first against the
// untruncated ray segment; if a character occupant ([hit+0x18] == 1) is hit, that hit wins.
// Otherwise we restore state and fall back to the original vehicle hull raycast.
// TCNYC_VEHICLE_AIM_FIX=0 restores original behaviour; TCNYC_TRACE_VEHICLE_AIM=1 logs hits.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kPlayer = TC_ADDR(0x0037D284u);
constexpr uint32_t kBulletRaycastCount = TC_ADDR(0x0037BD54u);
constexpr uint32_t kRayResultBytes = 0x110u;

thread_local bool g_in_player_bullet_raycast = false;
thread_local bool g_in_player_bullet_flight = false;
thread_local bool g_in_raycast_retry = false;

struct ReticleVehiclePart {
    uint32_t veh = 0u;
    uint32_t part = 0u;
    int64_t time_ms = 0;
};
thread_local ReticleVehiclePart g_reticle_vehicle_part{};

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool FixEnabled() {
    static const bool enabled = [] {
        const char *e = DevEnv("TCNYC_VEHICLE_AIM_FIX");
        return !(e && e[0] == '0' && e[1] == '\0');
    }();
    return enabled;
}

bool Tracing() {
    static const bool on = DevEnv("TCNYC_TRACE_VEHICLE_AIM") != nullptr;
    return on;
}

struct ScopedFlag {
    bool prev;
    bool &target;
    ScopedFlag(bool &flag, bool value) : prev(flag), target(flag) { target = value; }
    ~ScopedFlag() { target = prev; }
};

struct FlagRestore {
    uint32_t node;
    uint8_t prev_flags;
};

void UnmaskCharacterSubtree(uint32_t node, uint8_t *base, FlagRestore *restores, size_t &restore_count,
                            size_t max_restores, int depth, size_t &visited) {
    if (depth >= 4 || !node || visited >= 128u) return;
    for (uint32_t cur = node; cur != 0u && visited < 128u; ++visited) {
        if (!mem::IsCommitted(cur) || !mem::IsCommitted(cur + 0x40u)) break;
        const uint32_t next_sibling = X86_MEM32(cur + 0x20u);
        const uint8_t f = X86_MEM8(cur + 0x14u);
        if ((f & 0x02u) != 0u && restore_count < max_restores) {
            restores[restore_count++] = {cur, f};
            X86_MEM8(cur + 0x14u) = static_cast<uint8_t>(f & ~0x02u);
        }
        const uint32_t sub = X86_MEM32(cur + 0x24u);
        if (sub != 0u) {
            if ((X86_MEM8(cur + 0x14u) & 0x08u) == 0u && restore_count < max_restores) {
                restores[restore_count++] = {cur, X86_MEM8(cur + 0x14u)};
                X86_MEM8(cur + 0x14u) = static_cast<uint8_t>(X86_MEM8(cur + 0x14u) | 0x08u);
            }
            UnmaskCharacterSubtree(sub, base, restores, restore_count, max_restores, depth + 1, visited);
        }
        cur = next_sibling;
    }
}

void PrepareVehicleChildrenForOccupantRaycast(uint32_t first_child, uint8_t *base, FlagRestore *restores,
                                              size_t &restore_count, size_t max_restores, int depth, size_t &visited) {
    if (depth >= 4) return;
    for (uint32_t node = first_child; node != 0u && visited < 128u; ++visited) {
        if (!mem::IsCommitted(node) || !mem::IsCommitted(node + 0x40u)) break;
        const uint32_t next_sibling = X86_MEM32(node + 0x20u);
        const uint32_t flags32 = X86_MEM32(node + 0x14u);
        const uint8_t node_flags = static_cast<uint8_t>(flags32 & 0xFFu);
        if (X86_MEM8(node + 0x18u) == 1u) {
            // Living character occupant: ensure its own collision and bone sub-children are active.
            if ((flags32 & 0x80000000u) == 0u) {
                if ((node_flags & 0x02u) != 0u && restore_count < max_restores) {
                    restores[restore_count++] = {node, node_flags};
                    X86_MEM8(node + 0x14u) = static_cast<uint8_t>(node_flags & ~0x02u);
                }
                const uint32_t sub = X86_MEM32(node + 0x24u);
                if (sub != 0u) {
                    if ((X86_MEM8(node + 0x14u) & 0x08u) == 0u && restore_count < max_restores) {
                        restores[restore_count++] = {node, X86_MEM8(node + 0x14u)};
                        X86_MEM8(node + 0x14u) = static_cast<uint8_t>(X86_MEM8(node + 0x14u) | 0x08u);
                    }
                    UnmaskCharacterSubtree(sub, base, restores, restore_count, max_restores, depth + 1, visited);
                }
            }
        } else {
            // Car part (windshield, door, roof, seat, etc.): skip its collision mesh (bit 0x02)
            // and enable child recursion (bit 0x08) if it has sub-children (e.g. seat nodes).
            const uint32_t first_sub = X86_MEM32(node + 0x24u);
            uint8_t want = static_cast<uint8_t>(node_flags | 0x02u);
            if (first_sub != 0u) want = static_cast<uint8_t>(want | 0x08u);
            if (want != node_flags && restore_count < max_restores) {
                restores[restore_count++] = {node, node_flags};
                X86_MEM8(node + 0x14u) = want;
            }
            if (first_sub != 0u) {
                PrepareVehicleChildrenForOccupantRaycast(first_sub, base, restores, restore_count, max_restores,
                                                         depth + 1, visited);
            }
        }
        node = next_sibling;
    }
}

void MulMat4x3(const float a[16], const float b[16], float out[16]) {
    // Row-major: v_world = v_local * b * a (row 3 is translation).
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            out[r * 4 + c] = b[r * 4 + 0] * a[0 * 4 + c] + b[r * 4 + 1] * a[1 * 4 + c] + b[r * 4 + 2] * a[2 * 4 + c];
        }
        out[r * 4 + 3] = 0.0f;
    }
    for (int c = 0; c < 3; ++c) {
        out[12 + c] =
            b[12 + 0] * a[0 * 4 + c] + b[12 + 1] * a[1 * 4 + c] + b[12 + 2] * a[2 * 4 + c] + a[12 + c];
    }
    out[15] = 1.0f;
}

float DistSqPointToSegment(const float p[3], const float a[3], const float b[3], float closest_out[3], float &t_out) {
    const float abx = b[0] - a[0], aby = b[1] - a[1], abz = b[2] - a[2];
    const float apx = p[0] - a[0], apy = p[1] - a[1], apz = p[2] - a[2];
    const float ab2 = abx * abx + aby * aby + abz * abz;
    float t = (ab2 > 1e-6f) ? ((apx * abx + apy * aby + apz * abz) / ab2) : 0.0f;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    t_out = t;
    closest_out[0] = a[0] + abx * t;
    closest_out[1] = a[1] + aby * t;
    closest_out[2] = a[2] + abz * t;
    const float cx = closest_out[0] - p[0];
    const float cy = closest_out[1] - p[1];
    const float cz = closest_out[2] - p[2];
    return cx * cx + cy * cy + cz * cz;
}

void ComputeSubtreeYRange(uint32_t first_child, const float parent_mat[16], uint8_t *base, int depth, size_t &visited,
                          float &min_y, float &max_y) {
    if (depth >= 4) return;
    for (uint32_t node = first_child; node != 0u && visited < 128u; ++visited) {
        if (!mem::IsCommitted(node) || !mem::IsCommitted(node + 0x80u)) break;
        const uint32_t next_sibling = X86_MEM32(node + 0x20u);
        float local_mat[16], world_mat[16];
        std::memcpy(local_mat, base + node + 0x40u, sizeof(local_mat));
        MulMat4x3(parent_mat, local_mat, world_mat);
        if (std::isfinite(world_mat[13])) {
            min_y = std::min(min_y, world_mat[13]);
            max_y = std::max(max_y, world_mat[13]);
        }
        const uint32_t sub = X86_MEM32(node + 0x24u);
        if (sub != 0u) {
            ComputeSubtreeYRange(sub, world_mat, base, depth + 1, visited, min_y, max_y);
        }
        node = next_sibling;
    }
}

void ComputeCharacterUpperBodyBounds(uint32_t char_obj, const float char_world_mat[16], uint8_t *base,
                                     float &out_min_upper_y, float &out_head_y) {
    float min_y = char_world_mat[13];
    float max_y = char_world_mat[13];
    if (mem::IsCommitted(char_obj + 0x28u)) {
        const uint32_t sub = X86_MEM32(char_obj + 0x24u);
        if (sub != 0u) {
            size_t visited = 0;
            ComputeSubtreeYRange(sub, char_world_mat, base, 0, visited, min_y, max_y);
        }
    }
    // Live traces show a seated occupant's root (char_world_mat[13]) sits right at the vehicle
    // beltline / window sill (~veh_y + 0.06..0.13 m), while lower-body bones extend downward into
    // the door/seat and the head sits ~0.15..0.30 m above char_world_mat[13].
    // Keep only hits at or above the window sill (char_y - 0.04 m).
    out_min_upper_y = char_world_mat[13] - 0.04f;
    out_head_y = std::max(max_y, char_world_mat[13] + 0.45f);
}

bool FindNodeWorldMatrix(uint32_t first_child, const float parent_mat[16], uint32_t target, uint8_t *base, int depth,
                         size_t &visited, float out_mat[16]) {
    if (depth >= 4) return false;
    for (uint32_t node = first_child; node != 0u && visited < 128u; ++visited) {
        if (!mem::IsCommitted(node) || !mem::IsCommitted(node + 0x80u)) break;
        const uint32_t next_sibling = X86_MEM32(node + 0x20u);
        float local_mat[16], world_mat[16];
        std::memcpy(local_mat, base + node + 0x40u, sizeof(local_mat));
        MulMat4x3(parent_mat, local_mat, world_mat);
        if (node == target) {
            std::memcpy(out_mat, world_mat, sizeof(world_mat));
            return true;
        }
        const uint32_t sub = X86_MEM32(node + 0x24u);
        if (sub != 0u && FindNodeWorldMatrix(sub, world_mat, target, base, depth + 1, visited, out_mat)) {
            return true;
        }
        node = next_sibling;
    }
    return false;
}

struct ProxHit {
    uint32_t char_obj = 0u;
    float dist2 = 0.0f;
    float hit_pos[3] = {0.0f, 0.0f, 0.0f};
    float char_y = 0.0f;
    float min_y = 0.0f;
    float head_y = 0.0f;
    bool unobstructed = false;
};

void FindClosestOccupantToRay(uint32_t first_child, const float parent_mat[16], const float ray_a[3],
                              const float ray_b[3], const float veh_hit_pos[3], uint32_t player, uint8_t *base,
                              int depth, size_t &visited, ProxHit &best) {
    if (depth >= 4) return;
    for (uint32_t node = first_child; node != 0u && visited < 128u; ++visited) {
        if (!mem::IsCommitted(node) || !mem::IsCommitted(node + 0x80u)) break;
        const uint32_t next_sibling = X86_MEM32(node + 0x20u);
        float local_mat[16], world_mat[16];
        std::memcpy(local_mat, base + node + 0x40u, sizeof(local_mat));
        MulMat4x3(parent_mat, local_mat, world_mat);
        if (X86_MEM8(node + 0x18u) == 1u) {
            if (node != player && (X86_MEM32(node + 0x14u) & 0x80000000u) == 0u) {
                float min_upper_y = 0.0f, head_y = 0.0f;
                ComputeCharacterUpperBodyBounds(node, world_mat, base, min_upper_y, head_y);
                // Require the vehicle impact point to be at or above the window sill for horizontal
                // or upward shots (keeping door/hood/fender/trunk/tire shots on the car), or allow
                // downward shots from above the window sill down to seat/dashboard height (char_y - 0.22 m)
                // without letting downward shots into the lower door/bumper/tires hit the occupant.
                const bool shooting_down = (ray_a[1] > world_mat[13] + 0.10f) && (ray_b[1] < ray_a[1]);
                const float eff_min_y = shooting_down ? (world_mat[13] - 0.12f) : min_upper_y;
                if (veh_hit_pos[1] >= eff_min_y) {
                    const float test_ys[3] = {shooting_down ? (world_mat[13] - 0.08f) : (world_mat[13] + 0.08f),
                                              world_mat[13] + 0.28f, head_y};
                    for (float ty : test_ys) {
                        const float p[3] = {world_mat[12], ty, world_mat[14]};
                        const float hx = veh_hit_pos[0] - p[0];
                        const float hy = veh_hit_pos[1] - p[1];
                        const float hz = veh_hit_pos[2] - p[2];
                        if (hx * hx + hy * hy + hz * hz > 2.2f * 2.2f) continue;
                        float closest[3];
                        float t_occ = 0.0f;
                        const float d2 = DistSqPointToSegment(p, ray_a, ray_b, closest, t_occ);
                        if (closest[1] >= eff_min_y && d2 < best.dist2) {
                            best.dist2 = d2;
                            best.char_obj = node;
                            best.hit_pos[0] = closest[0];
                            best.hit_pos[1] = closest[1];
                            best.hit_pos[2] = closest[2];
                            best.char_y = world_mat[13];
                            best.min_y = min_upper_y;
                            best.head_y = head_y;
                            best.unobstructed = false;
                        }
                    }
                }
            }
        } else {
            const uint32_t sub = X86_MEM32(node + 0x24u);
            if (sub != 0u) {
                FindClosestOccupantToRay(sub, world_mat, ray_a, ray_b, veh_hit_pos, player, base, depth + 1, visited,
                                         best);
            }
        }
        node = next_sibling;
    }
}

bool ComputeNodeWorldMatrix(uint32_t node, uint8_t *base, float out_mat[16]) {
    uint32_t chain[5] = {};
    int count = 0;
    for (uint32_t cur = node; cur != 0u && count < 5; ++count) {
        if (!mem::IsCommitted(cur) || !mem::IsCommitted(cur + 0x80u)) return false;
        chain[count] = cur;
        cur = X86_MEM32(cur + 0x28u);
    }
    if (count == 0) return false;
    std::memcpy(out_mat, base + chain[count - 1] + 0x40u, sizeof(float) * 16u);
    for (int i = count - 2; i >= 0; --i) {
        float local_mat[16], next_mat[16];
        std::memcpy(local_mat, base + chain[i] + 0x40u, sizeof(local_mat));
        MulMat4x3(out_mat, local_mat, next_mat);
        std::memcpy(out_mat, next_mat, sizeof(next_mat));
    }
    return true;
}

uint32_t FindCharacterAncestor(uint32_t node, uint32_t stop_parent, uint8_t *base) {
    uint32_t cur = node;
    for (int hop = 0; hop < 4 && cur != 0u && cur != stop_parent; ++hop) {
        if (!mem::IsCommitted(cur) || !mem::IsCommitted(cur + 0x2Cu)) break;
        if (X86_MEM8(cur + 0x18u) == 1u) return cur;
        cur = X86_MEM32(cur + 0x28u);
    }
    return 0u;
}

void ReadRayHitPos(uint32_t ray_result, uint8_t *base, float out[3]) {
    const uint8_t slot = X86_MEM8(ray_result + 0xFCu);
    const float bx = X86_MEMF32(ray_result + 0x90u);
    const float by = X86_MEMF32(ray_result + 0x94u);
    const float bz = X86_MEMF32(ray_result + 0x98u);
    if (slot == 0u) {
        out[0] = bx;
        out[1] = by;
        out[2] = bz;
        return;
    }
    const float t = X86_MEMF32(ray_result + 0xA0u);
    out[0] = bx + X86_MEMF32(ray_result + 0x80u) * t;
    out[1] = by + X86_MEMF32(ray_result + 0x84u) * t;
    out[2] = bz + X86_MEMF32(ray_result + 0x88u) * t;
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
    if (Tracing()) {
        static std::atomic<uint32_t> shot_logs{0};
        if (shot_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOGR("vehicle_aim: 0E92B0 bullet=0x%08X shooter=0x%08X player=0x%08X match=%d", bullet, shooter, player,
                 (player && shooter == player) ? 1 : 0);
        }
    }
    if (!player || shooter != player) {
        __imp__sub_000E92B0(ctx, base);
        return;
    }

    // Bypass the 2/tick global bullet raycast cap for local-player shots so they
    // resolve against current positions rather than being queued onto stale ticks.
    const uint32_t saved_count = X86_MEM32(kBulletRaycastCount);
    const bool capped = saved_count >= 2u;
    if (capped) X86_MEM32(kBulletRaycastCount) = 1u;

    {
        ScopedFlag scope(g_in_player_bullet_raycast, true);
        ScopedFlag flight_scope(g_in_player_bullet_flight, true);
        __imp__sub_000E92B0(ctx, base);
    }

    if (capped) X86_MEM32(kBulletRaycastCount) = saved_count;
}

X86_EXTERN_FUNC(__imp__sub_001547D0);
X86_FUNC(sub_001547D0) {
    if (!FixEnabled()) {
        __imp__sub_001547D0(ctx, base);
        return;
    }
    // Crosshair / weapon aiming raycast: resolve through vehicle shells/glass to occupants
    // so the 3D aim point and gun muzzle target the driver/passenger rather than the windshield.
    const uint32_t out_child_ptr = ctx.edi;
    {
        ScopedFlag scope(g_in_player_bullet_raycast, true);
        __imp__sub_001547D0(ctx, base);
    }
    // In Precision Aim (out_child_ptr != 0), sub_001547D0 returns hit_parent in EAX and
    // writes hit_child to *EDI. Remember when the reticle is directly on a non-character
    // vehicle sub-part (such as a tire) so the subsequent weapon-muzzle bullet ray does not
    // get eaten by the surrounding wheel arch / fender hull before reaching that tire.
    if (out_child_ptr && mem::IsCommitted(out_child_ptr) && mem::IsCommitted(out_child_ptr + 4u)) {
        const uint32_t hit_parent = ctx.eax;
        const uint32_t hit_child = X86_MEM32(out_child_ptr);
        if (hit_parent && hit_child && hit_child != hit_parent && mem::IsCommitted(hit_parent + 0x1Cu) &&
            X86_MEM8(hit_parent + 0x18u) == 2u && FindCharacterAncestor(hit_child, hit_parent, base) == 0u) {
            g_reticle_vehicle_part = {hit_parent, hit_child, NowMs()};
        } else {
            g_reticle_vehicle_part = {};
        }
    }
}

X86_EXTERN_FUNC(__imp__sub_002168C0);
X86_EXTERN_FUNC(__imp__sub_002169E0);
X86_FUNC(sub_002169E0) {
    if (!g_in_player_bullet_raycast || !FixEnabled()) {
        __imp__sub_002169E0(ctx, base);
        return;
    }

    const uint32_t ray_result = ctx.ecx;
    const uint32_t obj = mem::IsCommitted(ctx.esp + 4u) ? X86_MEM32(ctx.esp + 4u) : 0u;
    if (!ray_result || !obj || !mem::IsCommitted(ray_result) || !mem::IsCommitted(ray_result + kRayResultBytes - 1u) ||
        !mem::IsCommitted(obj) || !mem::IsCommitted(obj + 0x40u) || !mem::IsCommitted(ctx.esp + 16u)) {
        __imp__sub_002169E0(ctx, base);
        return;
    }

    // Object type 2 = vehicle (1-byte field), bit 0x08 at +0x14 = has child objects.
    if (X86_MEM8(obj + 0x18u) != 2u || (X86_MEM8(obj + 0x14u) & 0x08u) == 0) {
        __imp__sub_002169E0(ctx, base);
        return;
    }

    const uint32_t ray_start_ptr = X86_MEM32(ctx.esp + 8u);
    const uint32_t ray_end_ptr = X86_MEM32(ctx.esp + 12u);
    const uint32_t flags = X86_MEM32(ctx.esp + 16u);
    if (!ray_start_ptr || !ray_end_ptr || !mem::IsCommitted(ray_start_ptr) || !mem::IsCommitted(ray_end_ptr)) {
        __imp__sub_002169E0(ctx, base);
        return;
    }

    uint8_t saved_result[kRayResultBytes];
    std::memcpy(saved_result, base + ray_result, sizeof(saved_result));
    const X86Context saved_ctx = ctx;

    // Run the normal vehicle hull/part raycast first so we know where the ray actually
    // enters the vehicle (e.g. tire/bumper/lower door vs windshield/window/open cabin).
    __imp__sub_002169E0(ctx, base);
    const bool veh_hit = (ctx.eax & 0xFFu) != 0u;
    uint8_t v_slot = 0u;
    uint32_t v_child = 0u;
    if (veh_hit) {
        v_slot = X86_MEM8(ray_result + 0xFCu);
        v_child = X86_MEM32(ray_result + (v_slot ? 0xF0u : 0xF4u));
        if (v_child && FindCharacterAncestor(v_child, obj, base) != 0u) {
            return;
        }
    }
    uint8_t veh_result[kRayResultBytes];
    std::memcpy(veh_result, base + ray_result, sizeof(veh_result));
    const X86Context veh_ctx = ctx;
    float veh_hit_pos[3] = {0.0f, 0.0f, 0.0f};
    if (veh_hit) ReadRayHitPos(ray_result, base, veh_hit_pos);

    // If Precision Aim's reticle is currently locked onto a non-character sub-part of this
    // vehicle (e.g. a tire — blue reticle), a bullet from the lower/offset weapon muzzle can
    // clip the wheel arch / fender hull just before the tire and truncate in sub_002169E0.
    // Re-test the vehicle's children against the untruncated ray (and fall back to tight
    // proximity to that exact targeted part) so tire shots register reliably.
    const bool has_reticle_part = g_in_player_bullet_flight && g_reticle_vehicle_part.veh == obj &&
                                  g_reticle_vehicle_part.part != 0u &&
                                  (NowMs() - g_reticle_vehicle_part.time_ms) <= 300;
    if (has_reticle_part) {
        if (veh_hit && v_child == g_reticle_vehicle_part.part) {
            return;
        }
        std::memcpy(base + ray_result, saved_result, sizeof(saved_result));
        ctx = saved_ctx;
        X86_PUSH32(flags);
        X86_PUSH32(ray_end_ptr);
        X86_PUSH32(ray_start_ptr);
        X86_PUSH32(obj + 0x40u);
        X86_PUSH32(obj);
        X86_PUSH32(0u);
        ctx.ecx = ray_result;
        __imp__sub_002168C0(ctx, base);
        if ((ctx.eax & 0xFFu) != 0u) {
            const uint8_t p_slot = X86_MEM8(ray_result + 0xFCu);
            const uint32_t p_child = X86_MEM32(ray_result + (p_slot ? 0xF0u : 0xF4u));
            if (p_child == g_reticle_vehicle_part.part) {
                X86_MEM32(ray_result + (p_slot ? 0xE8u : 0xECu)) = obj;
                ctx.ebx = saved_ctx.ebx;
                ctx.esi = saved_ctx.esi;
                ctx.edi = saved_ctx.edi;
                ctx.ebp = saved_ctx.ebp;
                ctx.esp = saved_ctx.esp + 20u;
                ctx.eax = (saved_ctx.eax & 0xFFFFFF00u) | 1u;
                if (Tracing()) {
                    static std::atomic<uint32_t> tire_logs{0};
                    if (tire_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
                        LOGR("vehicle_aim: PART DIRECT veh=0x%08X part=0x%08X", obj, p_child);
                    }
                }
                return;
            }
        }
        // Restore hull hit and check tight proximity to the targeted tire/sub-part.
        std::memcpy(base + ray_result, veh_result, sizeof(veh_result));
        ctx = veh_ctx;
        if (veh_hit && mem::IsCommitted(obj + 0x80u) && mem::IsCommitted(ray_start_ptr + 12u) &&
            mem::IsCommitted(ray_end_ptr + 12u)) {
            float veh_mat[16], part_mat[16];
            std::memcpy(veh_mat, base + obj + 0x40u, sizeof(veh_mat));
            size_t part_visited = 0;
            if (FindNodeWorldMatrix(X86_MEM32(obj + 0x24u), veh_mat, g_reticle_vehicle_part.part, base, 0,
                                    part_visited, part_mat)) {
                const float p[3] = {part_mat[12], part_mat[13], part_mat[14]};
                float ray_a[3], ray_b[3], closest[3];
                std::memcpy(ray_a, base + ray_start_ptr, sizeof(ray_a));
                std::memcpy(ray_b, base + ray_end_ptr, sizeof(ray_b));
                float t_part = 0.0f;
                const float d2 = DistSqPointToSegment(p, ray_a, ray_b, closest, t_part);
                const float hx = veh_hit_pos[0] - p[0];
                const float hy = veh_hit_pos[1] - p[1];
                const float hz = veh_hit_pos[2] - p[2];
                const float h2 = hx * hx + hy * hy + hz * hz;
                if (d2 <= 0.45f * 0.45f && h2 <= 0.85f * 0.85f) {
                    X86_MEM32(ray_result + (v_slot ? 0xE8u : 0xECu)) = obj;
                    X86_MEM32(ray_result + (v_slot ? 0xF0u : 0xF4u)) = g_reticle_vehicle_part.part;
                    if (Tracing()) {
                        static std::atomic<uint32_t> tire_prox_logs{0};
                        if (tire_prox_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
                            LOGR("vehicle_aim: PART PROX veh=0x%08X part=0x%08X d2=%.3f h2=%.3f", obj,
                                 g_reticle_vehicle_part.part, d2, h2);
                        }
                    }
                    return;
                }
            }
        }
    }

    // Restore pre-call state and test vehicle character occupants against the untruncated ray.
    std::memcpy(base + ray_result, saved_result, sizeof(saved_result));
    ctx = saved_ctx;

    FlagRestore restores[96];
    size_t restore_count = 0;
    size_t visited = 0;
    PrepareVehicleChildrenForOccupantRaycast(X86_MEM32(obj + 0x24u), base, restores, restore_count,
                                             sizeof(restores) / sizeof(restores[0]), 0, visited);

    // Test vehicle children against the untruncated ray (ret 0x14: flags, end, start, obj+0x40, obj).
    X86_PUSH32(flags);
    X86_PUSH32(ray_end_ptr);
    X86_PUSH32(ray_start_ptr);
    X86_PUSH32(obj + 0x40u);
    X86_PUSH32(obj);
    X86_PUSH32(0u);
    ctx.ecx = ray_result;
    __imp__sub_002168C0(ctx, base);

    for (size_t i = restore_count; i > 0; --i) {
        X86_MEM8(restores[i - 1].node + 0x14u) = restores[i - 1].prev_flags;
    }

    const bool child_hit = (ctx.eax & 0xFFu) != 0;
    const uint32_t hit_child = child_hit ? X86_MEM32(ray_result + 0xF4u) : 0u;
    uint32_t char_obj = (child_hit && hit_child) ? FindCharacterAncestor(hit_child, obj, base) : 0u;
    float dbg_veh_y = 0.0f, dbg_char_y = 0.0f, dbg_min_y = 0.0f, dbg_head_y = 0.0f, dbg_hit_y = 0.0f;
    bool dbg_rejected = false;
    if (char_obj && mem::IsCommitted(obj + 0x80u)) {
        // Reject through-hull bone hits on the occupant's lower half OR any ray whose entry
        // point on the vehicle (e.g. tire, wheel well, bumper, lower door) is below cabin
        // window height. Never disable the floor check when aiming downward (e.g. at tires).
        float veh_mat[16], char_mat[16];
        std::memcpy(veh_mat, base + obj + 0x40u, sizeof(veh_mat));
        dbg_veh_y = veh_mat[13];
        size_t mat_visited = 0;
        if (FindNodeWorldMatrix(X86_MEM32(obj + 0x24u), veh_mat, char_obj, base, 0, mat_visited, char_mat)) {
            dbg_char_y = char_mat[13];
            ComputeCharacterUpperBodyBounds(char_obj, char_mat, base, dbg_min_y, dbg_head_y);
            float hit_pos[3];
            ReadRayHitPos(ray_result, base, hit_pos);
            const float ray_a_y = X86_MEMF32(ray_start_ptr + 4u);
            const float ray_b_y = X86_MEMF32(ray_end_ptr + 4u);
            const bool shooting_down_into_cabin = (ray_a_y > char_mat[13] + 0.10f) && (ray_b_y < ray_a_y);
            const float eff_min_y = shooting_down_into_cabin ? (char_mat[13] - 0.12f) : dbg_min_y;
            dbg_hit_y = hit_pos[1];
            const bool low_occ_hit = std::isfinite(hit_pos[1]) && hit_pos[1] < eff_min_y;
            const bool low_veh_entry = veh_hit && std::isfinite(veh_hit_pos[1]) && veh_hit_pos[1] < eff_min_y;
            if (low_occ_hit || low_veh_entry) {
                char_obj = 0u;
                dbg_rejected = true;
            }
        }
    }
    if (dbg_rejected && g_in_player_bullet_flight && Tracing()) {
        static std::atomic<uint32_t> rej_logs{0};
        if (rej_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
            LOGR("vehicle_aim: REJECT lower direct veh_y=%.2f char_y=%.2f min_y=%.2f head_y=%.2f hit_y=%.2f veh_hit_y=%.2f",
                 dbg_veh_y, dbg_char_y, dbg_min_y, dbg_head_y, dbg_hit_y, veh_hit_pos[1]);
        }
    }
    if (char_obj) {
        // Report the character occupant (not the parent vehicle) as the hit target (+0xEC)
        // so both crosshair targeting (0x1547D0) and bullet impact damage (0x0E92B0 / 0x0F01D3)
        // deliver the hit to the occupant rather than the car hull.
        X86_MEM32(ray_result + 0xECu) = char_obj;
        // Restore callee-saved state and clean up ret 0x10 + return address.
        ctx.ebx = saved_ctx.ebx;
        ctx.esi = saved_ctx.esi;
        ctx.edi = saved_ctx.edi;
        ctx.ebp = saved_ctx.ebp;
        ctx.esp = saved_ctx.esp + 20u;
        ctx.eax = (saved_ctx.eax & 0xFFFFFF00u) | 1u;

        if (g_in_player_bullet_flight && Tracing()) {
            static std::atomic<uint32_t> logs{0};
            if (logs.fetch_add(1, std::memory_order_relaxed) < 30) {
                LOGR("vehicle_aim: DIRECT bullet hit veh_y=%.2f char_y=%.2f min_y=%.2f head_y=%.2f hit_y=%.2f char=0x%08X",
                     dbg_veh_y, dbg_char_y, dbg_min_y, dbg_head_y, dbg_hit_y, char_obj);
            }
        }
        return;
    }

    // No valid direct occupant hit: restore the normal vehicle hull/tire raycast result.
    std::memcpy(base + ray_result, veh_result, sizeof(veh_result));
    ctx = veh_ctx;

    // For player bullets that hit a vehicle hull at window height, if the bullet segment passed
    // within 0.22 m of a living non-player occupant's upper chest/head, redirect the hit to that
    // occupant while keeping lower door, hood, trunk, roof, and tire shots on the vehicle.
    if (g_in_player_bullet_flight && veh_hit && mem::IsCommitted(obj + 0x80u) &&
        mem::IsCommitted(ray_start_ptr + 12u) && mem::IsCommitted(ray_end_ptr + 12u)) {
        const uint32_t player = mem::IsCommitted(kPlayer) ? X86_MEM32(kPlayer) : 0u;
        float veh_mat[16], ray_a[3], ray_b[3];
        std::memcpy(veh_mat, base + obj + 0x40u, sizeof(veh_mat));
        std::memcpy(ray_a, base + ray_start_ptr, sizeof(ray_a));
        std::memcpy(ray_b, base + ray_end_ptr, sizeof(ray_b));
        ProxHit best;
        best.dist2 = 0.22f * 0.22f;
        size_t prox_visited = 0;
        FindClosestOccupantToRay(X86_MEM32(obj + 0x24u), veh_mat, ray_a, ray_b, veh_hit_pos, player, base, 0,
                                 prox_visited, best);
        if (best.char_obj) {
            X86_MEM32(ray_result + 0xECu) = best.char_obj;
            X86_MEM32(ray_result + 0xF4u) = best.char_obj;
            if (Tracing()) {
                static std::atomic<uint32_t> prox_logs{0};
                if (prox_logs.fetch_add(1, std::memory_order_relaxed) < 30) {
                    LOGR("vehicle_aim: PROX hit veh_y=%.2f hit_y=%.2f char_y=%.2f dist2=%.3f char=0x%08X",
                         veh_mat[13], veh_hit_pos[1], best.char_y, best.dist2, best.char_obj);
                }
            }
        }
    }
}

X86_EXTERN_FUNC(__imp__sub_001462B0);
X86_FUNC(sub_001462B0) {
    if (!g_in_player_bullet_raycast || g_in_raycast_retry || !FixEnabled()) {
        __imp__sub_001462B0(ctx, base);
        return;
    }

    if (!mem::IsCommitted(ctx.esp + 0x24u)) {
        __imp__sub_001462B0(ctx, base);
        return;
    }

    const uint32_t world = ctx.ecx;
    const uint32_t ray_result = X86_MEM32(ctx.esp + 0x04u);
    const uint32_t ray_start = X86_MEM32(ctx.esp + 0x08u);
    const uint32_t ray_end = X86_MEM32(ctx.esp + 0x0Cu);
    const uint32_t ignore1 = X86_MEM32(ctx.esp + 0x10u);
    const uint32_t ignore2 = X86_MEM32(ctx.esp + 0x14u);
    const uint32_t find_closest = X86_MEM32(ctx.esp + 0x18u);
    const uint32_t ignore_type1 = X86_MEM32(ctx.esp + 0x1Cu);
    const uint32_t ignore_type2 = X86_MEM32(ctx.esp + 0x20u);
    const uint32_t flags = X86_MEM32(ctx.esp + 0x24u);

    if (!ray_result || !mem::IsCommitted(ray_result) || !mem::IsCommitted(ray_result + kRayResultBytes - 1u) ||
        ignore_type1 == 2u || ignore_type2 == 2u) {
        __imp__sub_001462B0(ctx, base);
        return;
    }

    uint8_t init_result[kRayResultBytes];
    std::memcpy(init_result, base + ray_result, sizeof(init_result));

    __imp__sub_001462B0(ctx, base);

    if ((ctx.eax & 0xFFu) == 0u) return;

    const uint8_t slot = X86_MEM8(ray_result + 0xFCu);
    const uint32_t hit_parent = X86_MEM32(ray_result + (slot ? 0xE8u : 0xECu));
    const uint32_t hit_child = X86_MEM32(ray_result + (slot ? 0xF0u : 0xF4u));
    if (!hit_parent || !mem::IsCommitted(hit_parent + 0x1Cu) || X86_MEM8(hit_parent + 0x18u) != 2u) return;
    if (hit_child && FindCharacterAncestor(hit_child, hit_parent, base) != 0u) return;

    // A player crosshair or bullet ray hit a vehicle hull (not an occupant). Retry with
    // ignore_type1 = 2 (skip vehicles) so separate-root or occluded occupants inside the
    // vehicle cabin can be hit directly, while still stopping at walls and ignoring peds
    // standing far behind the car (> 4.5 m past the vehicle hit point).
    uint8_t veh_result[kRayResultBytes];
    std::memcpy(veh_result, base + ray_result, sizeof(veh_result));
    const X86Context veh_ctx = ctx;
    float veh_pos[3];
    ReadRayHitPos(ray_result, base, veh_pos);

    std::memcpy(base + ray_result, init_result, sizeof(init_result));
    ctx.ecx = world;
    X86_PUSH32(flags);
    X86_PUSH32(ignore_type2);
    X86_PUSH32(2u);
    X86_PUSH32(find_closest);
    X86_PUSH32(ignore2);
    X86_PUSH32(ignore1);
    X86_PUSH32(ray_end);
    X86_PUSH32(ray_start);
    X86_PUSH32(ray_result);
    X86_PUSH32(0u);
    {
        ScopedFlag retry(g_in_raycast_retry, true);
        __imp__sub_001462B0(ctx, base);
    }

    if ((ctx.eax & 0xFFu) != 0u) {
        const uint8_t r_slot = X86_MEM8(ray_result + 0xFCu);
        const uint32_t r_parent = X86_MEM32(ray_result + (r_slot ? 0xE8u : 0xECu));
        const uint32_t r_child = X86_MEM32(ray_result + (r_slot ? 0xF0u : 0xF4u));
        uint32_t retry_char = 0u;
        if (r_parent && mem::IsCommitted(r_parent + 0x1Cu) && X86_MEM8(r_parent + 0x18u) == 1u) {
            retry_char = r_parent;
        } else if (r_child) {
            retry_char = FindCharacterAncestor(r_child, r_parent, base);
        }
        if (retry_char) {
            float char_pos[3];
            ReadRayHitPos(ray_result, base, char_pos);
            bool above_sill = false;
            float char_mat[16];
            if (ComputeNodeWorldMatrix(retry_char, base, char_mat) && std::isfinite(char_pos[1]) &&
                std::isfinite(veh_pos[1])) {
                float min_upper_y = 0.0f, head_y = 0.0f;
                ComputeCharacterUpperBodyBounds(retry_char, char_mat, base, min_upper_y, head_y);
                // Both the occupant hit and the initial vehicle entry point must be at or above
                // window sill height so shots into tires, bumpers, or lower doors never steal hits.
                above_sill = (char_pos[1] >= min_upper_y) && (veh_pos[1] >= min_upper_y);
            }
            const float dx = char_pos[0] - veh_pos[0];
            const float dy = char_pos[1] - veh_pos[1];
            const float dz = char_pos[2] - veh_pos[2];
            if (above_sill && dx * dx + dy * dy + dz * dz <= 4.5f * 4.5f) {
                ctx.ebx = veh_ctx.ebx;
                ctx.esi = veh_ctx.esi;
                ctx.edi = veh_ctx.edi;
                ctx.ebp = veh_ctx.ebp;
                ctx.esp = veh_ctx.esp;
                ctx.eax = (veh_ctx.eax & 0xFFFFFF00u) | 1u;
                if (g_in_player_bullet_flight && Tracing()) {
                    static std::atomic<uint32_t> logs{0};
                    if (logs.fetch_add(1, std::memory_order_relaxed) < 30) {
                        LOGR("vehicle_aim: RETRY bullet hit veh_y=%.2f hit_y=%.2f parent=0x%08X child=0x%08X",
                             veh_pos[1], char_pos[1], r_parent, r_child);
                    }
                }
                return;
            }
        }
    }

    if (Tracing()) {
        static std::atomic<uint32_t> retry_logs{0};
        if (retry_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
            const uint32_t r_hit = ctx.eax & 0xFFu;
            const uint8_t r_slot = r_hit ? X86_MEM8(ray_result + 0xFCu) : 0u;
            const uint32_t rp = r_hit ? X86_MEM32(ray_result + (r_slot ? 0xE8u : 0xECu)) : 0u;
            const uint32_t rc = r_hit ? X86_MEM32(ray_result + (r_slot ? 0xF0u : 0xF4u)) : 0u;
            const uint8_t rpt = (rp && mem::IsCommitted(rp + 0x1Cu)) ? X86_MEM8(rp + 0x18u) : 0xFFu;
            const uint8_t rct = (rc && mem::IsCommitted(rc + 0x1Cu)) ? X86_MEM8(rc + 0x18u) : 0xFFu;
            LOGR("vehicle_aim: 1462B0 veh=0x%08X child=0x%08X -> retry hit=%u p=0x%08X(t=%u) c=0x%08X(t=%u)",
                 hit_parent, hit_child, r_hit, rp, rpt, rc, rct);
        }
    }

    std::memcpy(base + ray_result, veh_result, sizeof(veh_result));
    ctx = veh_ctx;
}
