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

    // A work order reserves a complete batch; twenty is a purchase size, not a total stock ceiling.
    inline uint32_t SupplyBatches(uint32_t held, uint32_t target, uint32_t pack, uint32_t price,
        uint32_t money, uint32_t reserve, uint32_t available)
    {
        if (held >= target || !pack || pack > 20 || money < reserve)
            return 0;
        uint64_t wanted = (uint64_t(target - held) + pack - 1) / pack;
        uint32_t batches = uint32_t(std::min(wanted, uint64_t(20 / pack)));
        batches = std::min(batches, available / pack);
        return price ? std::min(batches, (money - reserve) / price) : batches;
    }

    inline bool RecoveryNeeded(bool recovering, float health, float mana)
    {
        return recovering ? health < 90.0f || mana < 70.0f : health < 60.0f || mana < 25.0f;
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
