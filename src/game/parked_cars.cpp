#include "game_addresses.h"
#include "parked_cars.h"
#include "core/dev_env.h"
// Parked car variety: ParkedVehGen (sub_00016DD0) calls sub_000143B0 to pick a
// traffic-pool slot for each curb-parked car. The original function hardcodes
// model 7 (SEDAN_CROWNWIG) even though the caller and spawner (sub_0007DD80)
// already support any resident traffic model, its palette, and its length.
//
// Here sub_000143B0 picks randomly among eligible resident neighborhood models
// in world+0x2660 (civilian cars plus lower-weight taxis, excluding motorcycles,
// buses, large trucks, limos, and emergency vehicles), falling back to the
// original Crownwig lookup if no other eligible model is ready.
//
// Because spawned vehicles increment [traffic_ref+0xC] (used) via sub_0007E9A0
// and moving-traffic selection (sub_000158F0) only ignores used for model 7,
// live parked vehicles are tracked here and subtracted from [ref+0xC] during
// sub_000158F0 so parked cars never starve moving traffic.

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <random>
#include <unordered_map>

#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace {

constexpr uint32_t kWorld = TC_ADDR(0x360E00);
constexpr uint32_t kTrafficRefs = 0x2660;
constexpr uint32_t kTrafficRefStride = 0x14;
constexpr uint32_t kTrafficRefCount = 16;
constexpr uint32_t kAssetTable = TC_ADDR(0x37493C);
constexpr uint32_t kAssetStride = 0x74;
constexpr uint32_t kVehicleRefOffset = 0x59C;

std::mutex g_parked_mutex;
uint32_t g_parked_world = 0;
std::unordered_map<uint32_t, uint32_t> g_parked_vehicles;  // vehicle ptr -> traffic_ref ptr

bool VanillaParkedCars() {
    static const bool vanilla = DevEnv("XBE_VANILLA_PARKED_CARS") != nullptr;
    return vanilla;
}

// Selection weight for a 1-based vehicle model ID, or 0 to exclude from curb parking.
int ParkedWeight(int model) {
    if (model <= 0) return 0;
    // Motorcycles (43..47) can tip over or look out of place unoccupied at a curb.
    if (model >= 43 && model <= 47) return 0;
    // Garage-upgraded player vehicles (76..86, e.g. MUSCLECAR_BLITZER_UPGRADED)
    // and Redman mission vehicles (87..88) are not ambient traffic cars, and
    // their garage-kit SelectionID variants break when randomly rolled at curbs.
    if (model >= 76 && model <= 88) return 0;
    switch (model) {
    // Buses, limos, large/commercial trucks, taxis, emergency and police vehicles.
    case 8:   // BUS_CITY
    case 9:   // BUS_TOUR
    case 23:  // SEDAN_LIMO
    case 30:  // TRUCK_RAMP
    case 35:  // TRUCK_T260
    case 36:  // TRUCK_ARMOREDCAR
    case 37:  // TRUCK_FIREENGINE
    case 40:  // VAN_AMBULANCE
    case 60:  // TRUCK_T262
    case 61:  // SEDAN_FREDSCAB
    case 62:  // SEDAN_POLICE
    case 63:  // SEDAN_TAXI
    case 64:  // TRUCK_RAMP_BOX
    case 65:  // TRUCK_RAMP_FIXED
    case 66:  // TRUCK_T260_GARBAGE
    case 67:  // TRUCK_T260_UTILITY
    case 68:  // TRUCK_T262_TANKER
    case 69:  // TRUCK_T262_WOOD
    case 73:  // TRUCK_PICKUP_BOAT
    case 75:  // SUV_BAJAJUMPER_POLICE
    case 89:  // SEDAN_POLICE_TRAINING
        return 0;
    // Crownwig is permanently resident in every neighborhood; weight it lower
    // than rotating neighborhood cars so it doesn't dominate curb parking.
    case 7:   // SEDAN_CROWNWIG
        return 40;
    // Delivery and utility vans / cargo pickups at moderate frequency.
    case 38:  // TRUCK_FREDUPX
        return 40;
    case 42:  // VAN_SAVANT
    case 70:  // TRUCK_PICKUP_BIKE
    case 71:  // TRUCK_PICKUP_SHELL
    case 72:  // TRUCK_PICKUP_LADDER
    case 74:  // TRUCK_PICKUP_GARDEN
        return 60;
    default:
        // Sedans, coupes, roadsters, SUVs, minivans, station wagons, muscle cars, beaters, pickups.
        return 100;
    }
}

bool RefInPool(uint32_t world, uint32_t ref, uint32_t &index_out) {
    if (!world || ref < world + kTrafficRefs) return false;
    const uint32_t offset = ref - (world + kTrafficRefs);
    if (offset >= kTrafficRefCount * kTrafficRefStride || (offset % kTrafficRefStride) != 0) return false;
    index_out = offset / kTrafficRefStride;
    return true;
}

uint32_t NextRandom(uint32_t bound) {
    static thread_local std::mt19937 rng(std::random_device{}());
    return std::uniform_int_distribution<uint32_t>(0, bound - 1)(rng);
}

} // namespace

namespace parked_cars {

bool Vanilla() { return VanillaParkedCars(); }

void OnParkedSpawn(uint8_t *base, uint32_t vehicle) {
    if (!vehicle || !mem::IsCommitted(vehicle + kVehicleRefOffset + 3)) return;
    const uint32_t world = X86_MEM32(kWorld);
    if (!world) return;
    const uint32_t ref = X86_MEM32(vehicle + kVehicleRefOffset);
    uint32_t idx = 0;
    if (!RefInPool(world, ref, idx)) return;

    std::lock_guard<std::mutex> lock(g_parked_mutex);
    if (g_parked_world != world) {
        g_parked_vehicles.clear();
        g_parked_world = world;
    }
    g_parked_vehicles[vehicle] = ref;
}

ScopedTrafficUsedAdjust::ScopedTrafficUsedAdjust(uint8_t *base) : base_(base) {
    if (VanillaParkedCars()) return;
    const uint32_t world = X86_MEM32(kWorld);
    if (!world) return;

    std::array<uint32_t, kTrafficRefCount> counts = {};
    {
        std::lock_guard<std::mutex> lock(g_parked_mutex);
        if (g_parked_world != world) {
            g_parked_vehicles.clear();
            g_parked_world = world;
            return;
        }
        for (auto it = g_parked_vehicles.begin(); it != g_parked_vehicles.end();) {
            const uint32_t veh = it->first;
            const uint32_t ref = it->second;
            uint32_t idx = 0;
            if (!RefInPool(world, ref, idx) || !mem::IsCommitted(veh + kVehicleRefOffset + 3) ||
                X86_MEM32(veh + kVehicleRefOffset) != ref) {
                it = g_parked_vehicles.erase(it);
                continue;
            }
            ++counts[idx];
            ++it;
        }
    }

    world_ = world;
    for (uint32_t i = 0; i < kTrafficRefCount; ++i) {
        if (counts[i] == 0) continue;
        const uint32_t ref = world + kTrafficRefs + i * kTrafficRefStride;
        const uint32_t used = X86_MEM32(ref + 0xC);
        saved_used_[i] = used;
        adjusted_[i] = true;
        X86_MEM32(ref + 0xC) = used > counts[i] ? (used - counts[i]) : 0u;
    }
}

ScopedTrafficUsedAdjust::~ScopedTrafficUsedAdjust() {
    if (!world_) return;
    uint8_t *base = base_;
    for (uint32_t i = 0; i < kTrafficRefCount; ++i) {
        if (!adjusted_[i]) continue;
        const uint32_t ref = world_ + kTrafficRefs + i * kTrafficRefStride;
        X86_MEM32(ref + 0xC) = saved_used_[i];
    }
}

} // namespace parked_cars

// sub_000143B0: ParkedVehGen's model selector (returns traffic pool index 0..15, or -1).
X86_EXTERN_FUNC(__imp__sub_000143B0);
X86_FUNC(sub_000143B0) {
    if (VanillaParkedCars()) return __imp__sub_000143B0(ctx, base);

    const uint32_t world = X86_MEM32(kWorld);
    if (!world) return __imp__sub_000143B0(ctx, base);

    struct Candidate {
        int index;
        int model;
        int weight;
    };
    std::array<Candidate, kTrafficRefCount> candidates = {};
    uint32_t count = 0;
    uint32_t total_weight = 0;

    static thread_local int last_model = -1;

    const uint32_t saved_ecx = ctx.ecx;
    for (uint32_t i = 0; i < kTrafficRefCount; ++i) {
        const uint32_t ref = world + kTrafficRefs + i * kTrafficRefStride;
        const int16_t slot = int16_t(X86_MEM16(ref + 6));
        if (slot < 0 || slot >= 256) continue;
        // Skip unloading (0x100) and standalone/script-only (0x001) refs.
        const uint16_t flags = X86_MEM16(ref + 4);
        if (flags & 0x0101u) continue;
        // Only pick models that have ambient traffic weight in this neighborhood.
        if (int16_t(X86_MEM16(ref + 8)) <= 0) continue;

        const uint32_t asset = kAssetTable + uint32_t(slot) * kAssetStride;
        const int model = int16_t(X86_MEM16(asset + 0x60));
        const int weight = ParkedWeight(model);
        if (weight <= 0) continue;

        ctx.ecx = ref;
        const uint32_t ready = kernel::CallGuest(ctx, TC_ADDR(0x0007E900u), {}) & 0xFFu;
        if (!ready) continue;

        candidates[count++] = {int(i), model, weight};
        total_weight += uint32_t(weight);
    }
    ctx.ecx = saved_ecx;

    if (count == 0 || total_weight == 0) {
        return __imp__sub_000143B0(ctx, base);
    }

    // Reduce consecutive duplicates along the same curb when alternatives exist.
    if (count > 1 && last_model > 0) {
        uint32_t adjusted_total = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (candidates[i].model == last_model) {
                candidates[i].weight = std::max(1, candidates[i].weight / 5);
            }
            adjusted_total += uint32_t(candidates[i].weight);
        }
        total_weight = adjusted_total;
    }

    uint32_t roll = NextRandom(total_weight);
    uint32_t chosen_idx = count - 1;
    for (uint32_t i = 0; i < count; ++i) {
        if (roll < uint32_t(candidates[i].weight)) {
            chosen_idx = i;
            break;
        }
        roll -= uint32_t(candidates[i].weight);
    }
    last_model = candidates[chosen_idx].model;

    ctx.eax = uint32_t(candidates[chosen_idx].index);
    ctx.esp += 4;
}

// sub_0007D100: returns how many additional vehicle models may be loaded into
// the 16-slot vehicle pool (0x37493C[0..15]). Original Xbox caps the budget at
// 4 total, which after subtracting permanent models (Crownwig/Police/Taxi ->
// 3 - 1 = 2) leaves room for only 2 rotating models at once (often just the
// player's car plus 1 other). Raise the cap to 10 (up to 8 rotating models),
// while always keeping at least 3 of the 16 slots free for missions/scripts.
X86_EXTERN_FUNC(__imp__sub_0007D100);
X86_FUNC(sub_0007D100) {
    if (VanillaParkedCars()) return __imp__sub_0007D100(ctx, base);

    const uint32_t world = ctx.ecx;
    if (!world) return __imp__sub_0007D100(ctx, base);

    int32_t cap = int32_t(X86_MEM32(world + 0xC8u));
    if (cap == 0) {
        cap = 4;
        X86_MEM32(world + 0xC8u) = 4u;
    }
    if (cap < 4) return __imp__sub_0007D100(ctx, base);

    int32_t non_perm = 0;
    int32_t perm = 0;
    for (uint32_t i = 0; i < kTrafficRefCount; ++i) {
        const uint32_t entry = kAssetTable + i * kAssetStride;
        if (X86_MEM32(entry) == 0) continue;
        if (X86_MEM8(entry + 0x62u) & 0x02u)
            ++perm;
        else
            ++non_perm;
    }
    const int32_t total_loaded = non_perm + perm;
    const int32_t max_total = int32_t(kTrafficRefCount) - 3;  // leave 3 slots free
    const int32_t budget_cap = 10;
    const int32_t perm_cost = perm > 1 ? (perm - 1) : 0;
    int32_t avail = budget_cap - perm_cost - non_perm;
    const int32_t slot_headroom = max_total - total_loaded;
    if (avail > slot_headroom) avail = slot_headroom;
    if (avail < 0) avail = 0;

    ctx.eax = uint32_t(avail);
    ctx.esp += 4;
}

// sub_00086D60: neighborhood vehicle pool rotator. Internally clamps its
// rotating-model target to 4. Temporarily mark up to 4 already-loaded rotating
// slots with bit 0x04 so the rotator naturally fills up to 8 rotating
// neighborhood models (leaving at least 3 of the 16 slots free), then restore
// the exact saved flags immediately after it returns.
X86_EXTERN_FUNC(__imp__sub_00086D60);
X86_FUNC(sub_00086D60) {
    if (VanillaParkedCars()) return __imp__sub_00086D60(ctx, base);

    const uint32_t world = ctx.ecx;
    if (!world) return __imp__sub_00086D60(ctx, base);

    const int32_t world_cap = int32_t(X86_MEM32(world + 0xC8u));
    if (world_cap > 0 && world_cap < 4) return __imp__sub_00086D60(ctx, base);

    int32_t total_occupied = 0;
    int32_t non_perm_count = 0;
    std::array<uint32_t, kTrafficRefCount> busy_refs = {};
    std::array<uint32_t, kTrafficRefCount> idle_refs = {};
    uint32_t busy_n = 0;
    uint32_t idle_n = 0;

    for (uint32_t i = 0; i < kTrafficRefCount; ++i) {
        const uint32_t ref = world + kTrafficRefs + i * kTrafficRefStride;
        const int16_t slot = int16_t(X86_MEM16(ref + 6));
        const uint16_t flags = X86_MEM16(ref + 4);
        if (slot < 0 && !(flags & 0x0200u)) continue;
        ++total_occupied;
        if (slot >= 0 && !(flags & 0x0004u)) {
            ++non_perm_count;
            if (X86_MEM32(ref + 0x10u) != 0)
                busy_refs[busy_n++] = ref;
            else
                idle_refs[idle_n++] = ref;
        }
    }

    const int32_t max_total = int32_t(kTrafficRefCount) - 3;  // leave 3 slots free
    const int32_t headroom = total_occupied < max_total ? (max_total - total_occupied) : 0;
    int32_t target_rotating = non_perm_count + headroom;
    if (target_rotating > 8) target_rotating = 8;
    const int32_t extra = target_rotating > 4 ? (target_rotating - 4) : 0;

    std::array<uint32_t, 4> hidden_refs = {};
    uint32_t hidden_n = 0;
    for (uint32_t i = 0; i < busy_n && int32_t(hidden_n) < extra; ++i) {
        hidden_refs[hidden_n++] = busy_refs[i];
    }
    for (uint32_t i = 0; i < idle_n && int32_t(hidden_n) < extra; ++i) {
        hidden_refs[hidden_n++] = idle_refs[i];
    }
    for (uint32_t i = 0; i < hidden_n; ++i) {
        X86_MEM16(hidden_refs[i] + 4) |= 0x0004u;
    }

    __imp__sub_00086D60(ctx, base);

    for (uint32_t i = 0; i < hidden_n; ++i) {
        X86_MEM16(hidden_refs[i] + 4) &= uint16_t(~0x0004u);
    }
}

// sub_00083610: releases a vehicle's traffic-pool reference. Remove destroyed
// parked cars from our tracking table.
X86_EXTERN_FUNC(__imp__sub_00083610);
X86_FUNC(sub_00083610) {
    const uint32_t ret = X86_MEM32(ctx.esp);
    const uint32_t veh = (ret == TC_ADDR(0x001BA40Eu)) ? ctx.edi : 0;
    __imp__sub_00083610(ctx, base);
    if (veh) {
        std::lock_guard<std::mutex> lock(g_parked_mutex);
        g_parked_vehicles.erase(veh);
    }
}

// Parked cars pass flag 0x4A (0x48 | 0x02) to sub_0021E7D0 in sub_001D0020.
// Bit 0x02 skips attaching child nodes ([veh+0x24]), which leaves cars that
// use SelectionID child parts (such as MUSCLECAR_BLITZER's roof/rear deck)
// missing those panels while parked. Clearing bit 0x02 builds their parts so
// sub_001D0020's SelectionID and tint passes apply to them normally.
X86_EXTERN_FUNC(__imp__sub_0021E7D0);
X86_FUNC(sub_0021E7D0) {
    if (!parked_cars::Vanilla() && X86_MEM32(ctx.esp) == TC_ADDR(0x001D0316u)) {
        const uint32_t flags = X86_MEM32(ctx.esp + 0xC);
        if (flags & 0x02u) X86_MEM32(ctx.esp + 0xC) = flags & ~0x02u;
    }
    __imp__sub_0021E7D0(ctx, base);
}

// When waking up a parked car, sub_001C73F0 rebuilds its model parts and then
// calls sub_001B9A00(veh, -1, 0). Passing -1 deletes every SelectionID variant
// child node (0x3E9..0x3F1) — harmless for Crownwig (which has none), but it
// strips the roof/rear deck off cars like MUSCLECAR_BLITZER even after entering
// them. Restore the vehicle's saved SelectionID ([veh+0x2F4]) instead.
X86_EXTERN_FUNC(__imp__sub_001B9A00);
X86_FUNC(sub_001B9A00) {
    if (!VanillaParkedCars() && X86_MEM32(ctx.esp) == TC_ADDR(0x001C7629u) &&
        X86_MEM32(ctx.esp + 8) == 0xFFFFFFFFu) {
        const uint32_t veh = X86_MEM32(ctx.esp + 4);
        if (veh && mem::IsCommitted(veh + 0x2F5u)) {
            const int16_t saved_sel = int16_t(X86_MEM16(veh + 0x2F4u));
            if (saved_sel > 0) X86_MEM32(ctx.esp + 8) = uint32_t(int32_t(saved_sel));
        }
    }
    __imp__sub_001B9A00(ctx, base);
}
