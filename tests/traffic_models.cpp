#include "game_addresses.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <vector>

X86_EXTERN_FUNC(sub_0007DBD0);
X86_EXTERN_FUNC(sub_0001E370);
X86_EXTERN_FUNC(sub_000143B0);
X86_EXTERN_FUNC(sub_000158F0);
X86_EXTERN_FUNC(sub_0007DD80);
X86_EXTERN_FUNC(sub_00083610);
X86_EXTERN_FUNC(sub_001B9A00);
X86_EXTERN_FUNC(sub_0021E7D0);
X86_EXTERN_FUNC(sub_0007D100);
X86_EXTERN_FUNC(sub_00086D60);

namespace {
constexpr uint32_t kWorldPtr = TC_ADDR(0x360E00);
constexpr uint32_t kAssetTable = TC_ADDR(0x37493C);
constexpr uint32_t kWorld = 0x1000;
constexpr uint32_t kTrafficRefs = kWorld + 0x2660;
constexpr uint32_t kRecords = kWorld + 0x27A0;
constexpr uint32_t kBodies = kWorld + 0x28E0;
constexpr uint32_t kHeads = kWorld + 0x2958;
constexpr uint32_t kStack = 0x8000;
constexpr uint32_t kQueue = 0x9000;
constexpr uint32_t kVehicle = 0xA000;
constexpr uint32_t kTarget = 15;
constexpr uint32_t kBodyName = 0x5000;
constexpr uint32_t kHeadName = 0x5010;
constexpr uint32_t kBodyKey = 80;
constexpr uint32_t kHeadKey = 81;

std::vector<uint8_t> memory(kAssetTable + 32 * 0x74);
uint8_t *const base = memory.data();
std::vector<uint32_t> clears;
uint32_t body_loads, head_loads, releases;
bool reject_head;
uint32_t observed_used_in_selector[16] = {};
uint32_t fallback_parked_calls = 0;
uint32_t observed_attach_flags = 0;
uint32_t observed_selection_id = 0;
uint32_t observed_non_perm_in_rotator = 0;

void Expect(bool condition, const char *message) {
    if (condition) return;
    std::cerr << message << '\n';
    std::exit(1);
}

uint32_t Record(uint32_t index) { return kRecords + index * 0x14; }

void Reset() {
    std::fill(memory.begin(), memory.end(), 0);
    X86_MEM32(kWorldPtr) = kWorld;
    for (uint32_t i = 0; i < 16; ++i) {
        X86_MEM8(Record(i) + 2) = 0xFF;
        X86_MEM8(kHeads + i * 0xC) = 0xFF;
    }
    for (uint32_t i = 0; i < 10; ++i) X86_MEM8(kBodies + i * 0xC) = 0xFF;
    clears.clear();
    body_loads = head_loads = releases = 0;
    reject_head = false;
}

void Own(uint32_t index, uint32_t body, uint32_t head) {
    X86_MEM16(Record(index)) = 2;
    X86_MEM8(Record(index) + 2) = uint8_t(body);
    X86_MEM32(Record(index) + 4) = 1u << head;
    X86_MEM16(Record(index) + 0xC) = 5;
    X86_MEM8(kBodies + body * 0xC) = uint8_t(body);
    X86_MEM8(kHeads + head * 0xC) = uint8_t(head);
    X86_MEM32(kBodies + body * 0xC + 4) |= 1u << index;
    X86_MEM32(kHeads + head * 0xC + 4) |= 1u << index;
}

void FillBodies() {
    for (uint32_t i = 0; i < 10; ++i) Own(i, i, 0);
}

void Add() {
    X86Context ctx{};
    ctx.ecx = kWorld;
    ctx.esp = kStack;
    const uint32_t words[] = {TC_ADDR(0x1E492), kTarget, 18, kBodyName, kHeadName, kBodyKey, kHeadKey, 6, 1};
    for (uint32_t i = 0; i < 9; ++i) X86_MEM32(kStack + i * 4) = words[i];
    sub_0007DBD0(ctx, base);
    Expect(ctx.esp == kStack + 36, "add must pop all eight arguments and its return address");
}
}  // namespace

namespace mem {
bool IsCommitted(uint32_t addr) { return addr < memory.size(); }
}  // namespace mem

namespace kernel {
uint32_t CallGuest(X86Context &ctx, uint32_t fn, const uint32_t *args, size_t count) {
    if (fn == TC_ADDR(0x0007E900u)) {
        const uint32_t ref = ctx.ecx;
        const int16_t slot = int16_t(X86_MEM16(ref + 6));
        if (slot < 0) return 0;
        const uint32_t entry = kAssetTable + uint32_t(slot) * 0x74;
        return X86_MEM32(entry) != 0 ? 1u : 0u;
    }
    if (fn == TC_ADDR(0x83240)) {
        Expect(count == 2 && args[0] == 0 && args[1] == 1, "unexpected guest clear arguments");
        const uint32_t record = ctx.ecx;
        const uint32_t index = (record - kRecords) / 0x14;
        Expect((X86_MEM16(record) & 0x108u) == 0x108u, "missing native rotation flags");
        clears.push_back(index);
        const uint32_t body = kBodies + X86_MEM8(record + 2) * 0xC;
        X86_MEM32(body + 4) &= ~(1u << index);
        if (!X86_MEM32(body + 4)) X86_MEM8(body) = 0xFF;
        for (uint32_t i = 0; i < 16; ++i) {
            if (!(X86_MEM32(record + 4) & (1u << i))) continue;
            const uint32_t head = kHeads + i * 0xC;
            X86_MEM32(head + 4) &= ~(1u << index);
            if (!X86_MEM32(head + 4)) X86_MEM8(head) = 0xFF;
        }
        X86_MEM8(record + 2) = 0xFF;
        X86_MEM16(record) = 0;
        return 1;
    }
    if (fn == TC_ADDR(0xDBDE0)) {
        Expect(ctx.ecx == TC_ADDR(0x37493C) - 4 && count == 2 && args[0] == 0x1C && args[1] == 0,
               "unexpected body asset release arguments");
        ++releases;
        return 0;
    }

    const bool body = fn == TC_ADDR(0x7D780) || fn == TC_ADDR(0x7D820);
    const bool load = fn == TC_ADDR(0x7D820) || fn == TC_ADDR(0x7DA50);
    Expect(body || fn == TC_ADDR(0x7D9B0) || fn == TC_ADDR(0x7DA50), "unexpected guest function");
    Expect(ctx.ecx == kWorld && count == 3 && args[0] == (body ? kBodyKey : kHeadKey) &&
           args[1] == (body ? kBodyName : kHeadName) && args[2] == uint32_t(load),
           "model lookup or load used the wrong guest arguments");
    if (load) {
        ++(body ? body_loads : head_loads);
        if (!body && reject_head) return 0;
    }
    uint32_t free = 0;
    for (uint32_t i = 0; i < (body ? 10u : 16u); ++i) {
        const uint32_t slot = (body ? kBodies : kHeads) + i * 0xC;
        if (X86_MEM8(slot) == 0xFF) {
            if (!free) free = slot;
        } else if (X86_MEM32(slot + 8) == args[0]) {
            return slot;
        }
    }
    if (!load || !free) return 0;
    X86_MEM8(free) = 0;
    return free;
}
}  // namespace kernel

void logx::Write(Level, const char *, ...) {}
X86_FUNC(__imp__sub_000143B0) {
    ++fallback_parked_calls;
    ctx.eax = 0xFFFFFFFFu;
    ctx.esp += 4;
}
X86_FUNC(__imp__sub_000158F0) {
    for (uint32_t i = 0; i < 16; ++i) {
        observed_used_in_selector[i] = X86_MEM32(kTrafficRefs + i * 0x14 + 0xC);
    }
    ctx.eax = 0;
    ctx.esp += 4;
}
X86_FUNC(__imp__sub_000823C0) {}
X86_FUNC(__imp__sub_0007DD80) {
    // Simulate spawning a parked vehicle bound to the requested traffic ref.
    const uint32_t ref = X86_MEM32(ctx.esp + 8);
    X86_MEM32(kVehicle + 0x59C) = ref;
    X86_MEM32(ref + 0xC) = X86_MEM32(ref + 0xC) + 1;
    ctx.eax = kVehicle;
    ctx.esp += 4;
}
X86_FUNC(__imp__sub_00083610) {
    const uint32_t ref = ctx.ecx;
    if (ref && X86_MEM32(ref + 0xC) > 0) X86_MEM32(ref + 0xC) = X86_MEM32(ref + 0xC) - 1;
    ctx.esp += 4;
}
X86_FUNC(__imp__sub_0021E7D0) {
    observed_attach_flags = X86_MEM32(ctx.esp + 0xC);
    ctx.esp += 16;
}
X86_FUNC(__imp__sub_001B9A00) {
    observed_selection_id = X86_MEM32(ctx.esp + 8);
    ctx.esp += 16;
}
X86_FUNC(__imp__sub_0007D100) {
    ctx.eax = 0;
    ctx.esp += 4;
}
X86_FUNC(__imp__sub_00086D60) {
    observed_non_perm_in_rotator = 0;
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t ref = kTrafficRefs + i * 0x14;
        if (int16_t(X86_MEM16(ref + 6)) >= 0 && !(X86_MEM16(ref + 4) & 0x0004u)) {
            ++observed_non_perm_in_rotator;
        }
    }
    ctx.esp += 12;
}
X86_FUNC(__imp__sub_00014170) {}
X86_FUNC(__imp__sub_00083240) {}
X86_FUNC(__imp__sub_0001E370) {
    // The guest queue marks the request as waiting for its assets after add.
    X86_MEM32(ctx.ecx + 0xC) = 3;
    ctx.esp += 4;
}

int main() {
    Reset();
    FillBodies();
    X86_MEM32(kBodies + 8) = kBodyKey;
    X86_MEM32(kHeads + 8) = kHeadKey;
    Add();
    Expect(clears.empty() && X86_MEM8(Record(kTarget) + 2) == 0 &&
           X86_MEM32(kBodies + 4) == (1u | (1u << kTarget)) &&
           X86_MEM32(Record(kTarget) + 4) == 1u && X86_MEM32(Record(kTarget) + 8) == 18 &&
           X86_MEM16(Record(kTarget) + 0xC) == 6, "resident request must reuse its models and publish the record");

    Reset();
    FillBodies();
    Own(10, 0, 0);
    for (uint32_t i = 1; i < 10; ++i) X86_MEM16(Record(i)) |= 0x200;
    X86_MEM32(kHeads + 8) = kHeadKey;
    X86_MEM32(Record(10) + 0x10) = 1;
    Add();
    Expect(clears.empty() && body_loads == 0 && head_loads == 0 &&
           X86_MEM8(Record(kTarget) + 2) == 0xFF, "cannot reclaim a shared slot with a live owner");

    X86Context queue{};
    queue.ecx = kQueue;
    queue.esp = kStack;
    X86_MEM32(kQueue + 8) = kTarget;
    sub_0001E370(queue, base);
    Expect(X86_MEM32(kQueue + 0xC) == 2, "queue must retry an unloaded model");

    X86_MEM32(Record(10) + 0x10) = 0;
    Add();
    Expect(clears == std::vector<uint32_t>{0, 10} && X86_MEM8(Record(kTarget) + 2) == 0 &&
           X86_MEM32(kHeads + 4) == (0x3FEu | (1u << kTarget)), "reclaim all owners of the shared body");
    queue.ecx = kQueue;
    sub_0001E370(queue, base);
    Expect(X86_MEM32(kQueue + 0xC) == 3, "loaded models must keep their queue state");

    Reset();
    for (uint32_t i = 0; i < 15; ++i) Own(i, 0, i);
    X86_MEM8(kHeads + 15 * 0xC) = 15;
    X86_MEM32(kHeads + 15 * 0xC + 4) = 1;
    X86_MEM32(Record(0) + 4) |= 1u << 15;
    Add();
    Expect(clears == std::vector<uint32_t>{0} && X86_MEM8(Record(kTarget) + 2) == 1 &&
           X86_MEM32(Record(kTarget) + 4) == 1u, "reclaim a head when the body pool has room");

    Reset();
    reject_head = true;
    Add();
    Expect(releases == 1 && X86_MEM8(kBodies) == 0xFF && X86_MEM8(Record(kTarget) + 2) == 0xFF,
           "head failure must release the unowned body and leave the target empty");

    Reset();
    Own(0, 0, 0);
    X86_MEM32(kBodies + 8) = kBodyKey;
    reject_head = true;
    Add();
    Expect(releases == 0 && X86_MEM32(kBodies + 4) == 1 && X86_MEM8(Record(kTarget) + 2) == 0xFF,
           "head failure must preserve an already-owned body");

    // Parked car variety: selects eligible resident models, skips excluded ones,
    // and compensates moving-traffic used counts while parked cars are alive.
    Reset();
    for (uint32_t i = 0; i < 16; ++i) X86_MEM16(kTrafficRefs + i * 0x14 + 6) = 0xFFFFu;
    auto set_ref = [&](uint32_t idx, int16_t slot, int16_t model, int16_t weight, uint16_t flags, bool resident) {
        const uint32_t ref = kTrafficRefs + idx * 0x14;
        X86_MEM16(ref + 4) = flags;
        X86_MEM16(ref + 6) = uint16_t(slot);
        X86_MEM16(ref + 8) = uint16_t(weight);
        X86_MEM32(ref + 0xC) = 0;
        const uint32_t asset = kAssetTable + uint32_t(slot) * 0x74;
        X86_MEM32(asset) = resident ? 1u : 0u;
        X86_MEM16(asset + 0x60) = uint16_t(model);
    };
    set_ref(0, 0, 7, 10, 0, true);     // SEDAN_CROWNWIG (eligible)
    set_ref(1, 1, 10, 10, 0, true);    // COUPE_CIVIL (eligible)
    set_ref(2, 2, 42, 10, 0, true);    // VAN_SAVANT (eligible, moderate weight)
    set_ref(3, 3, 62, 10, 0, true);    // SEDAN_POLICE (excluded)
    set_ref(4, 4, 43, 10, 0, true);    // MOTORCYCLE_9960 (excluded)
    set_ref(5, 5, 8, 10, 0, true);     // BUS_CITY (excluded)
    set_ref(6, 6, 11, 10, 0x100, true); // unloading (excluded)
    set_ref(7, 7, 12, 0, 0, true);     // zero traffic weight (excluded)
    set_ref(8, 8, 13, 10, 0, false);   // not resident (excluded)
    set_ref(9, 9, 63, 10, 0, true);    // SEDAN_TAXI (excluded)
    set_ref(10, 10, 61, 10, 0, true);  // SEDAN_FREDSCAB (excluded)
    set_ref(11, 11, 85, 10, 0, true);  // MUSCLECAR_BLITZER_UPGRADED (excluded)
    set_ref(12, 12, 87, 10, 0, true);  // REDMAN_BEATER_BLITZER (excluded)

    std::array<uint32_t, 16> picks = {};
    for (int n = 0; n < 400; ++n) {
        X86Context c{};
        c.esp = kStack;
        sub_000143B0(c, base);
        Expect(c.esp == kStack + 4 && c.eax < 16, "parked selector must return a valid traffic slot");
        Expect(c.eax <= 2, "parked selector must exclude taxis, police, bikes, buses, unloading, zero-weight, and nonresident");
        ++picks[c.eax];
    }
    Expect(picks[0] > 0 && picks[1] > 0 && picks[2] > 0, "parked selector must pick across eligible civilian models");

    // Spawn a parked car on ref 1, verify moving traffic sees used=0 while raw used=1,
    // then destroy it via sub_00083610 and verify raw used drops back to 0.
    {
        const uint32_t ref1 = kTrafficRefs + 1 * 0x14;
        X86Context c{};
        c.esp = kStack;
        X86_MEM32(kStack + 8) = ref1;
        sub_0007DD80(c, base);
        Expect(X86_MEM32(ref1 + 0xC) == 1, "parked spawn should increment raw traffic ref used count");

        c = {};
        c.esp = kStack;
        sub_000158F0(c, base);
        Expect(observed_used_in_selector[1] == 0, "moving traffic selector must exclude parked car refcount");
        Expect(X86_MEM32(ref1 + 0xC) == 1, "moving traffic selector must restore raw refcount after call");

        c = {};
        c.esp = kStack;
        c.ecx = ref1;
        c.edi = kVehicle;
        X86_MEM32(kStack) = TC_ADDR(0x001BA40Eu);
        sub_00083610(c, base);
        Expect(X86_MEM32(ref1 + 0xC) == 0, "destroying parked car must release traffic refcount");
    }

    // Fallback when no eligible models are ready.
    Reset();
    for (uint32_t i = 0; i < 16; ++i) X86_MEM16(kTrafficRefs + i * 0x14 + 6) = 0xFFFFu;
    fallback_parked_calls = 0;
    {
        X86Context c{};
        c.esp = kStack;
        sub_000143B0(c, base);
        Expect(fallback_parked_calls == 1, "parked selector must fall back to original when no candidate is ready");
    }

    // Parked car child-part creation (0x4A -> 0x48) and wake-up SelectionID preservation (-1 -> saved).
    {
        X86Context c{};
        c.esp = kStack;
        X86_MEM32(kStack) = TC_ADDR(0x001D0316u);
        X86_MEM32(kStack + 4) = kVehicle;
        X86_MEM32(kStack + 8) = 0;
        X86_MEM32(kStack + 12) = 0x4Au;
        sub_0021E7D0(c, base);
        Expect(observed_attach_flags == 0x48u, "parked car attach must clear flag 0x02 so child parts are built");

        X86_MEM16(kVehicle + 0x2F4) = 1002;
        c = {};
        c.esp = kStack;
        X86_MEM32(kStack) = TC_ADDR(0x001C7629u);
        X86_MEM32(kStack + 4) = kVehicle;
        X86_MEM32(kStack + 8) = 0xFFFFFFFFu;
        X86_MEM32(kStack + 12) = 0;
        sub_001B9A00(c, base);
        Expect(observed_selection_id == 1002u, "waking a parked car must preserve its saved SelectionID");
    }

    // Expanded vehicle pool budget (sub_0007D100) and rotator cap (sub_00086D60).
    Reset();
    for (uint32_t i = 0; i < 16; ++i) X86_MEM16(kTrafficRefs + i * 0x14 + 6) = 0xFFFFu;
    X86_MEM32(kWorld + 0xC8) = 4;
    // 3 permanent models (Crownwig/Police/Taxi) + 4 rotating models already loaded.
    for (uint32_t i = 0; i < 3; ++i) {
        X86_MEM32(kAssetTable + i * 0x74) = 0x1234;
        X86_MEM8(kAssetTable + i * 0x74 + 0x62) = 0x02;
        X86_MEM16(kTrafficRefs + i * 0x14 + 4) = 0x0004;
        X86_MEM16(kTrafficRefs + i * 0x14 + 6) = uint16_t(i);
    }
    for (uint32_t i = 3; i < 7; ++i) {
        X86_MEM32(kAssetTable + i * 0x74) = 0x1234;
        X86_MEM8(kAssetTable + i * 0x74 + 0x62) = 0x00;
        X86_MEM16(kTrafficRefs + i * 0x14 + 4) = 0x0000;
        X86_MEM16(kTrafficRefs + i * 0x14 + 6) = uint16_t(i);
    }
    {
        X86Context c{};
        c.ecx = kWorld;
        c.esp = kStack;
        sub_0007D100(c, base);
        Expect(c.eax == 4u, "expanded vehicle budget must allow 4 more rotating models beyond the original 4");

        c = {};
        c.ecx = kWorld;
        c.esp = kStack;
        sub_00086D60(c, base);
        Expect(observed_non_perm_in_rotator == 0u, "rotator hook must hide 4 rotating slots so up to 8 can load");
        for (uint32_t i = 3; i < 7; ++i) {
            Expect((X86_MEM16(kTrafficRefs + i * 0x14 + 4) & 0x0004u) == 0,
                   "rotator hook must restore temporary permanent flag after call");
        }
    }
}
