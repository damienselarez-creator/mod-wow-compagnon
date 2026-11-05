/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#ifndef COMPANION_FARM_PROJECT_POLICY_H
#define COMPANION_FARM_PROJECT_POLICY_H

#include <algorithm>
#include <cstdint>
#include <map>

namespace CompanionFarm
{
    inline uint32_t CorpseSkillRequirement(uint32_t level)
    {
        return level < 10 ? 1 : level < 20 ? (level - 10) * 10 : level * 5;
    }

    inline bool ProgressRecipe(uint32_t value, uint32_t maximum, uint32_t yellow, uint32_t grey)
    {
        if (value >= maximum)
            return false;
        // Match native DBC thresholds, including its fallback for malformed/equal boundaries.
        if (grey <= yellow)
            return value < grey;
        return value < yellow + (grey - yellow) / 2;
    }

    inline uint32_t MissingMaterial(uint32_t target, uint32_t held)
    {
        return target > held ? target - held : 0;
    }

    inline bool TrackingMatches(uint32_t skill, uint32_t creatureType, uint32_t aura, int32_t misc)
    {
        // Native TRACK_CREATURES (44) and TRACK_RESOURCES (45) store a type, not a bitmask.
        if (creatureType)
            return aura == 44 && misc == int32_t(creatureType);
        return aura == 45 && ((skill == 186 && misc == 3) || (skill == 182 && misc == 2));
    }

    inline bool HuntSafe(uint32_t level, uint32_t targetLevel, uint32_t rank, float health, float mana,
        bool claimed, bool controlled, bool inCombat)
    {
        return targetLevel && targetLevel <= level && !rank && health >= 75.0f && mana >= 40.0f &&
            !claimed && !controlled && !inCombat;
    }
}
#endif
