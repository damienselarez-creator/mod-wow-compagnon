/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#ifndef COMPANION_FARM_TRAVEL_POLICY_H
#define COMPANION_FARM_TRAVEL_POLICY_H

#include <cmath>
#include <cstdint>
#include <limits>
#include <set>
#include <tuple>

namespace CompanionFarm
{
    struct RouteProgress
    {
        static constexpr uint32_t Timeout = 30000;
        float closest = std::numeric_limits<float>::max();
        std::set<std::tuple<int32_t, int32_t, int32_t>> cells;

        bool Observe(float x, float y, float z, float distance)
        {
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(distance) ||
                std::abs(x) > 100000 || std::abs(y) > 100000 || std::abs(z) > 100000 || distance < 0)
                return false;
            bool closer = distance + 5.0f < closest;
            if (closer)
                closest = distance;
            auto cell = std::make_tuple(int32_t(std::floor(x / 16.0f)),
                int32_t(std::floor(y / 16.0f)), int32_t(std::floor(z / 16.0f)));
            // Real detours may move away from the destination; revisiting the same hollows is not progress.
            bool unexplored = cells.size() < 2048 && cells.insert(cell).second;
            return closer || unexplored;
        }
    };
}
#endif
