#pragma once
#include <cstdint>

namespace parked_cars {

// True when XBE_VANILLA_PARKED_CARS is set in a developer build.
bool Vanilla();

// Record a parked vehicle spawned through sub_0007DD80 so its traffic-pool
// reference count can be excluded when moving traffic selects a model.
void OnParkedSpawn(uint8_t *base, uint32_t vehicle);

// Temporarily subtracts live parked-car counts from each traffic slot's used
// count ([ref + 0xC]) while sub_000158F0 chooses a moving-traffic model.
class ScopedTrafficUsedAdjust {
public:
    explicit ScopedTrafficUsedAdjust(uint8_t *base);
    ~ScopedTrafficUsedAdjust();

    ScopedTrafficUsedAdjust(const ScopedTrafficUsedAdjust &) = delete;
    ScopedTrafficUsedAdjust &operator=(const ScopedTrafficUsedAdjust &) = delete;

private:
    uint8_t *base_ = nullptr;
    uint32_t world_ = 0;
    uint32_t saved_used_[16] = {};
    bool adjusted_[16] = {};
};

} // namespace parked_cars
