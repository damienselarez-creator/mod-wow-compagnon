/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#ifndef COMPANION_FARM_TRAVEL_POLICY_H
#define COMPANION_FARM_TRAVEL_POLICY_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <limits>
#include <set>
#include <tuple>

namespace CompanionFarm
{
    template<class Points>
    bool NextRouteStep(Points const& points, float maximum, typename Points::value_type& next)
    {
        if (points.size() < 2 || !std::isfinite(maximum) || maximum <= 0)
            return false;
        for (auto const& point : points)
            if (!std::isfinite(point.x) || !std::isfinite(point.y) || !std::isfinite(point.z))
                return false;
        next = points.front();
        for (std::size_t index = 1; index < points.size(); ++index)
        {
            auto const& point = points[index];
            float distance = std::hypot(std::hypot(point.x - next.x, point.y - next.y), point.z - next.z);
            if (distance > maximum)
            {
                float fraction = maximum / distance;
                next.x += (point.x - next.x) * fraction;
                next.y += (point.y - next.y) * fraction;
                next.z += (point.z - next.z) * fraction;
                return true;
            }
            maximum -= distance;
            next = point;
        }
        return true;
    }

    struct PositionSample
    {
        bool ready = false;
        float x = 0, y = 0, z = 0;

        bool Observe(float px, float py, float pz, uint32_t elapsed)
        {
            float distance = std::hypot(std::hypot(px - x, py - y), pz - z);
            bool relocated = ready && distance > std::max(256.0f, float(elapsed) * 0.05f);
            x = px;
            y = py;
            z = pz;
            ready = true;
            return relocated;
        }
    };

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
