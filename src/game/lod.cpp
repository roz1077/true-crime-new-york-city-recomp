#include "game_addresses.h"
#include "parked_cars.h"
#include "core/dev_env.h"
// Object detail: how far meshes keep each detail level.
//
// A scene node keeps its meshes as a list at node+0x2C, highest detail first: each entry has its switch
// depth at +0x08 (0: no limit) and the next, lower-detail entry at +0x04. The selectors follow the list while
// the camera-space depth exceeds the entry's switch depth:
//   0x21C330  standalone selector, stdcall (list in ecx, depth), from 0x61A11 and 0x21E267
//   0x21CF50  scene walker, depth is the 4th argument
//   0x21DC00  scene walker, depth is the 5th argument (also the inline compare at 0x21E057)
// The two walkers recurse into child nodes with the same depth, so only calls from outside them are scaled.
//
// Vehicles are left at the game's own depth: a car only sets up its paint and textures once the game itself
// picks the detailed mesh, so forcing that mesh early draws distant parked cars untextured (black) until the
// player walks up to them. Every selector call made while a vehicle draw routine runs is left alone:
//   0x13F4C0  the car body draw: 0x21E1A0 at 0x13F5C5 and again at 0x13F7BD, both on the vehicle's node
//   0x142DB0  the vehicle part draw beside it (four 0x21E1A0 calls on the [esi+0x2C] node), in the same vehicle
//             code as 0x142CF0, which wraps 0x13F4C0
// A scope flag covers every path under them, not just one return address.
//
// The object_detail setting scales the depth those selectors see: 1 (original), 1/2 (2x), 1/4 (4x), or 1/6 (6x).
// Distant pedestrians are not affected: they are LowPed.XB2 stand-ins (0x1B4730, up to
// seven a frame) until the game swaps in a real pedestrian close by.

#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <cstring>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

X86_EXTERN_FUNC(__imp__sub_0021E1A0);
X86_EXTERN_FUNC(sub_001B9930);

namespace {

uint32_t ObjectDetailLevel() {
    // a single aligned 32-bit field the menu stores; read on the game thread many times a frame
    const uint32_t level = std::atomic_ref(app::Get().object_detail).load(std::memory_order_relaxed);
    return level < 4 ? level : 0;
}

float Scale() {
    constexpr float kScales[] = {1.0f, 0.5f, 0.25f, 1.0f / 6.0f};
    return kScales[ObjectDetailLevel()];
}

// set while a vehicle draw routine runs on this (the game's) thread
thread_local uint32_t t_vehicle = 0;
// Object types (vtables) that keep the setting inside the dynamic-object draw 0x13F4C0.
// 0x2DA270 is the vehicle class (moving, player, and parked cars). Parked cars spawn via
// sub_001D0AC0 with active=0, which normally passes 0x4A to sub_0021E7D0 (skipping child
// nodes) and overwrites body/wheel LOD 0 switch_depth with 1e-9f (0x2DB304) to force LOD 1.
// Scaling depth to 0.0f at Maximum defeated the 1e-9f sentinel and drew an incomplete LOD 0.
// Now parked_cars.cpp clears bit 0x02 (0x4A -> 0x48), Maximum clamps depth to 1e-5f (> 1e-9f),
// and sub_001D0AC0 restores parked cars' real LOD 0 switch_depth when Object detail is raised.
// XBE_VEHICLE_LOD (comma-separated hex vtables) replaces the list, for testing other types.
thread_local bool t_allowed = false;
constexpr uint32_t kActiveCarVtable = TC_ADDR(0x2D5A7C);
constexpr uint32_t kTrafficCarVtable = TC_ADDR(0x2D9654);
constexpr uint32_t kVehicleVtable = TC_ADDR(0x2DA270);
// Vehicle lamps. Before each body draw (0x13F585, 0x13F7A0) the dynamic-object draw sets material bit 0x8000 (lamps
// lit) when the low 16 bits of [object+0x70] are below the night amount at 0x363D44, which climbs from 0 to 0xFFFF
// through dusk and falls through dawn, so lamps come on object by object. [object+0x70] is the object's X position,
// a float: its low bits change with every movement, so a moving car's lamps switch on and off every frame through
// dusk and dawn. Distant cars drawn by the city instance draw get the bit from 0x136E70 the same way. The draws here
// compare the night amount against a fixed number per object instead.
constexpr uint32_t kNightAmount = TC_ADDR(0x363D44);
constexpr uint32_t kMaterialFlags = TC_ADDR(0x3F54CC);
constexpr uint16_t kNightLights = 0x8000;
thread_local uint32_t t_lamp_object = 0;  // the object of the body draw running on this thread, 0 outside one

bool AllowedType(uint32_t vtable) {
    static uint32_t list[16];
    static int n = -1;
    if (n < 0) {
        n = 0;
        if (const char *env = DevEnv("XBE_VEHICLE_LOD"); !env) {
            list[n++] = kActiveCarVtable;
            list[n++] = kTrafficCarVtable;
            list[n++] = kVehicleVtable;
        } else {
            const char *p = env;
            while (*p && n < 16) {
                char *end;
                const unsigned long v = std::strtoul(p, &end, 16);
                if (end == p) break;
                list[n++] = uint32_t(v);
                p = *end ? end + 1 : end;
            }
        }
    }
    for (int i = 0; i < n; ++i)
        if (list[i] == vtable) return true;
    return false;
}

// a fixed 16-bit threshold for an object (its address, mixed), in place of the bits of its position
uint16_t LampThreshold(uint32_t object) { return uint16_t((object * 0x9E3779B9u) >> 16); }

void ApplyStableLamps(uint8_t *base) {
    if (!t_lamp_object) return;
    const uint16_t lights = LampThreshold(t_lamp_object) < X86_MEM16(kNightAmount) ? kNightLights : 0;
    X86_MEM16(kMaterialFlags) = (X86_MEM16(kMaterialFlags) & ~kNightLights) | lights;
}

void DrawWithStableLamps(X86Context &ctx, uint8_t *base, uint32_t object) {
    const uint32_t outer = t_lamp_object;
    t_lamp_object = object;
    ApplyStableLamps(base);
    // The stable mask is deliberately the one restored: the part and glass draws
    // that follow read the same material flags, and restoring the guest's original
    // would let their position bits switch the lamps back off mid-car.
    const uint16_t flags = X86_MEM16(kMaterialFlags);
    __imp__sub_0021E1A0(ctx, base);
    t_lamp_object = outer;
    X86_MEM16(kMaterialFlags) = flags;
}

// scales the float argument at esp + offset unless the call comes from inside a walker
void ScaleDepth(X86Context &ctx, uint8_t *base, uint32_t offset) {
    const float scale = Scale();
    if (scale == 1.0f) return;
    const uint32_t ret = X86_MEM32(ctx.esp);
    // recursion from inside a walker (0x21CF50..0x21D0E0, 0x21DC00..0x21E1A0) passes an already scaled depth
    if ((ret >= TC_ADDR(0x21CF50) && ret < TC_ADDR(0x21D0E0)) || (ret >= TC_ADDR(0x21DC00) && ret < TC_ADDR(0x21E1A0))) return;
    // the standalone selector call from 0x61A11 kept the setting under a vehicle in a49f21d too
    if (t_vehicle && ret != TC_ADDR(0x61A16) && !t_allowed) return;
    float depth;
    std::memcpy(&depth, base + ctx.esp + offset, 4);
    depth *= scale;
    // Never drop below 1e-5f for positive depths: the engine uses 1e-9f (0x2DB304) as a
    // sentinel meaning "always skip LOD 0" (since 0.0f means infinite range).
    if (depth > 0.0f && depth < 1e-5f) depth = 1e-5f;
    std::memcpy(base + ctx.esp + offset, &depth, 4);
}

thread_local bool t_in_parked_ctor = false;
thread_local bool t_captured_parked_lod = false;
thread_local float t_saved_switch_depth = 0.0f;

} // namespace

X86_EXTERN_FUNC(__imp__sub_0013F4C0);
X86_FUNC(sub_0013F4C0) {
    t_vehicle++;
    __imp__sub_0013F4C0(ctx, base);
    t_vehicle--;
}

X86_EXTERN_FUNC(__imp__sub_00142DB0);
X86_FUNC(sub_00142DB0) {
    t_vehicle++;
    __imp__sub_00142DB0(ctx, base);
    t_vehicle--;
}

X86_EXTERN_FUNC(__imp__sub_0009DDB0);
X86_FUNC(sub_0009DDB0) {
    // Message 16 with a render context sets up the car material before the mesh walk.
    // The guest can replace the entire mask here, including the night bit set at draw entry.
    const bool setup_draw = X86_MEM32(ctx.esp + 4) == 16 && X86_MEM32(ctx.esp + 8) != 0;
    __imp__sub_0009DDB0(ctx, base);
    if (setup_draw) ApplyStableLamps(base);
}

X86_EXTERN_FUNC(__imp__sub_0021C330);
X86_FUNC(sub_0021C330) {
    ScaleDepth(ctx, base, 0x04);
    __imp__sub_0021C330(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0021CF50);
X86_FUNC(sub_0021CF50) {
    ScaleDepth(ctx, base, 0x10);
    __imp__sub_0021CF50(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0021DC00);
X86_FUNC(sub_0021DC00) {
    ScaleDepth(ctx, base, 0x14);
    __imp__sub_0021DC00(ctx, base);
}

// sets which object the selectors below 0x21E1A0 belong to while the dynamic-object draw runs
X86_FUNC(sub_0021E1A0) {
    const uint32_t ret0 = X86_MEM32(ctx.esp);
    const bool body = ret0 == TC_ADDR(0x13F5CA) || ret0 == TC_ADDR(0x13F7C2);
    // The distant instance draw passes the car object too. Read it only after the
    // caller check: [esp+8] is not a valid object pointer on every other path.
    const bool distant = ret0 == TC_ADDR(0x1388AF);
    const uint32_t obj = (body || distant) && mem::IsCommitted(ctx.esp + 8) ? X86_MEM32(ctx.esp + 8) : 0;
    const bool valid_object = obj && mem::IsCommitted(obj);
    const bool was = t_allowed;
    if (body) {
        const uint32_t vt = valid_object ? X86_MEM32(obj) : 0;
        t_allowed = valid_object && AllowedType(vt);
        static const bool trace = DevEnv("XBE_TRACE_VEHICLES") != nullptr;
        if (trace && valid_object && mem::IsCommitted(obj + 0x448)) {
            // Vtable census of objects drawn by the dynamic-object body draw (execution plan 4.1).
            static uint32_t vts[32] = {}, counts[32] = {}, n = 0, total = 0;
            uint32_t k = 0;
            while (k < n && vts[k] != vt) ++k;
            if (k == n && n < 32) {
                vts[n++] = vt;
                LOGR("vehicles: new type vtable %08X obj %08X model %08X (ret %08X)", vt, obj, X86_MEM32(obj + 0x448), ret0);
            }
            if (k < 32) ++counts[k];
            if ((++total & 0x3FFF) == 0)
                for (uint32_t i = 0; i < n; ++i) LOGR("vehicles: vtable %08X drawn %u times", vts[i], counts[i]);
        }
    }
    // The callers that set the lamp bit from a moving value: the two body draws of the dynamic-object draw, and the
    // city instance draw 0x1387F0 for an instance carrying an object (distant traffic cars, model 0x2DA270), whose
    // bit comes from 0x136E70's test of the instance's +8 against the same night amount. The LOD allowlist
    // only identifies objects that can safely use a higher-detail mesh. These callers also draw cars outside it.
    if (valid_object)
        DrawWithStableLamps(ctx, base, obj);
    else
        __imp__sub_0021E1A0(ctx, base);
    t_allowed = was;
}

// Instance draw distance. The world render 0x144250 draws each visible city instance (the per-frame list at
// city + 0x5AD4) only when its size, returned on the x87 stack by 0x137C00, is larger than its camera depth
// times the shared constant at 0x2D2AD4 (0x144670..0x144680): a screen-size cull. Scaling the size returned to
// that one call keeps instances (building detail, street furniture) visible proportionally further.
// XBE_INSTANCE_DISTANCE=<factor> for testing.
X86_EXTERN_FUNC(__imp__sub_00137C00);
X86_FUNC(sub_00137C00) {
    static const double factor = [] {
        const char *e = DevEnv("XBE_INSTANCE_DISTANCE");
        const double f = e ? std::atof(e) : 1.0;
        return f > 0.0 ? f : 1.0;
    }();
    const uint32_t ret = X86_MEM32(ctx.esp);
    __imp__sub_00137C00(ctx, base);
    static const bool trace = DevEnv("XBE_INSTANCE_TRACE") != nullptr;
    if (ret == TC_ADDR(0x00144670) && trace) {
        static uint32_t calls = 0, small = 0;
        ++calls;
        if (X87_ST(0) < 1.0) ++small;
        if ((calls & 0xFFFF) == 0) LOGR("instance cull: %u calls, last size %.3f, %u under 1.0", calls, X87_ST(0), small);
    }
    if (factor != 1.0 && ret == TC_ADDR(0x00144670)) X87_ST(0) *= factor;
}

// Capture the model's real LOD 0 switch_depth during parked-car construction (sub_001D0AC0 ->
// sub_001D0020) right before sub_001D0020 overwrites it with the 1e-9f "skip LOD 0" sentinel.
X86_EXTERN_FUNC(__imp__sub_0021CB40);
X86_FUNC(sub_0021CB40) {
    const bool capture = t_in_parked_ctor && X86_MEM32(ctx.esp) == TC_ADDR(0x001D07C0u);
    const uint32_t veh = capture ? X86_MEM32(ctx.esp + 4) : 0;
    __imp__sub_0021CB40(ctx, base);
    if (capture && veh && mem::IsCommitted(veh + 0x2Fu)) {
        const uint32_t body_lod = X86_MEM32(veh + 0x2Cu);
        if (body_lod && mem::IsCommitted(body_lod + 0x0Bu) && X86_MEM32(body_lod + 0x04u) != 0) {
            t_saved_switch_depth = X86_MEMF32(body_lod + 0x08u);
            t_captured_parked_lod = true;
        }
    }
}

// Parked car constructor (sub_001D0AC0): when Object detail is above Original, restore the
// model's real LOD 0 switch_depth on body, wheels, and child parts (sub_001B9930) instead of
// leaving them pinned to LOD 1 via 1e-9f, so parked cars share the same full-detail LOD range
// as moving cars while remaining parked and sleeping ([veh+0xC4] == 0, [veh+0x19] == 1).
X86_EXTERN_FUNC(__imp__sub_001D0AC0);
X86_FUNC(sub_001D0AC0) {
    const bool want_detail = ObjectDetailLevel() > 0 && !parked_cars::Vanilla();
    const bool prev_in = t_in_parked_ctor;
    const bool prev_cap = t_captured_parked_lod;
    const float prev_depth = t_saved_switch_depth;
    t_in_parked_ctor = want_detail;
    t_captured_parked_lod = false;
    t_saved_switch_depth = 0.0f;

    __imp__sub_001D0AC0(ctx, base);

    const uint32_t veh = ctx.eax;
    if (want_detail && t_captured_parked_lod && veh && mem::IsCommitted(veh + 0x39Fu)) {
        const uint32_t body_lod = X86_MEM32(veh + 0x2Cu);
        if (body_lod && mem::IsCommitted(body_lod + 0x0Bu)) {
            X86_MEMF32(body_lod + 0x08u) = t_saved_switch_depth;
            for (uint32_t i = 0; i < 4; ++i) {
                const uint32_t wheel = X86_MEM32(veh + 0x390u + i * 4u);
                if (!wheel || !mem::IsCommitted(wheel + 0x2Fu)) continue;
                const uint32_t wlod = X86_MEM32(wheel + 0x2Cu);
                if (!wlod || !mem::IsCommitted(wlod + 0x0Bu)) continue;
                if (X86_MEMF32(wlod + 0x08u) < 1e-6f) {
                    X86_MEMF32(wlod + 0x08u) = t_saved_switch_depth;
                }
            }
            const uint32_t saved_eax = ctx.eax;
            const uint32_t saved_ecx = ctx.ecx;
            const uint32_t saved_edx = ctx.edx;
            uint32_t depth_bits = 0;
            std::memcpy(&depth_bits, &t_saved_switch_depth, 4);
            X86_PUSH32(depth_bits);
            X86_PUSH32(veh);
            X86_PUSH32(0u);
            sub_001B9930(ctx, base);
            ctx.esp += 8;
            ctx.eax = saved_eax;
            ctx.ecx = saved_ecx;
            ctx.edx = saved_edx;
        }
    }

    t_in_parked_ctor = prev_in;
    t_captured_parked_lod = prev_cap;
    t_saved_switch_depth = prev_depth;
}
