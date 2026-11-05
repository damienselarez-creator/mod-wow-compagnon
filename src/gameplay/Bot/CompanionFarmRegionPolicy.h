/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#ifndef COMPANION_FARM_REGION_POLICY_H
#define COMPANION_FARM_REGION_POLICY_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <vector>

namespace CompanionFarm
{
    struct Site
    {
        uint64_t key = 0;
        uint32_t zone = 0, skill = 0, tier = 0;
        float x = 0, y = 0, z = 0;
    };

    struct Region
    {
        uint32_t zone = 0, skill = 0, tier = 0, coverage = 0;
        float cost = std::numeric_limits<float>::max();
        uint32_t opportunities = 0;
    };

    inline uint64_t SurveyCell(float x, float y)
    {
        return (uint64_t(uint32_t(int32_t(std::floor(x / 96.0f)))) << 32) |
            uint32_t(int32_t(std::floor(y / 96.0f)));
    }

    inline bool PeacefulTerritory(uint32_t areaTeamMask, uint32_t ownTeamMask)
    {
        return !areaTeamMask || (areaTeamMask & ownTeamMask);
    }

    // Native gathering thresholds: red, yellow +25, green +50, grey +100.
    inline uint32_t GatheringTier(bool needed, uint32_t value, uint32_t maximum, uint32_t required)
    {
        if (required > value)
            return 0;
        if (needed)
            return 3;
        return value < maximum && value < required + 100 ? 2 : 0;
    }

    struct Territory
    {
        uint32_t current = 0, home = 0, origin = 0;
    };

    inline Region ChooseRegion(std::vector<Site> const& sites, float x, float y, uint32_t current,
        Territory const& territory = {})
    {
        struct Coverage
        {
            uint32_t tier = 0;
            float nearest = std::numeric_limits<float>::max();
            std::set<uint64_t> cells, opportunities;
        };
        std::map<std::pair<uint32_t, uint32_t>, Coverage> regions;
        for (auto const& site : sites)
        {
            if (!site.zone || !site.skill)
                continue;
            auto& region = regions[{site.zone, site.skill}];
            region.opportunities.insert(SurveyCell(site.x, site.y));
            if (site.tier > region.tier)
            {
                region.tier = site.tier;
                region.cells.clear();
                region.nearest = std::numeric_limits<float>::max();
            }
            if (!site.tier)
                continue;
            if (site.tier != region.tier)
                continue;
            region.cells.insert(SurveyCell(site.x, site.y));
            region.nearest = std::min(region.nearest, std::hypot(site.x - x, site.y - y));
        }
        Region best;
        std::vector<Region> candidates;
        std::map<uint32_t, float> nearbyShare;
        for (auto const& [key, region] : regions)
        {
            if (!region.tier || region.cells.empty())
                continue;
            // Amortize relocation over a work batch, then prefer regions rich in the needed material.
            // Tier-zero sites describe other usable nodes; duplicates in one survey cell add no density.
            float coverage = float(region.cells.size());
            float usefulShare = coverage / float(region.opportunities.size());
            float visits = std::min(coverage, 10.0f);
            float density = std::sqrt(std::min(coverage, 10.0f)) * usefulShare;
            float cost = (region.nearest / visits + 1200.0f) / density;
            if (key.first == current)
                cost *= 0.95f;
            Region candidate{key.first, key.second, region.tier, uint32_t(region.cells.size()), cost,
                uint32_t(region.opportunities.size())};
            candidates.push_back(candidate);
            if (region.nearest <= 3000 || key.first == territory.home || key.first == territory.origin)
                nearbyShare[region.tier] = std::max(nearbyShare[region.tier], usefulShare);
            if (region.tier > best.tier || (region.tier == best.tier && cost < best.cost))
                best = candidate;
        }
        // A large province is not a better working territory merely because it has more total spawns.
        // Keep a suitable home/current/origin territory; migrate for an actual resource or rank mismatch.
        for (uint32_t anchor : {territory.home, territory.current, territory.origin})
        {
            Region anchored;
            for (auto const& candidate : candidates)
                if (anchor && candidate.zone == anchor && candidate.tier == best.tier &&
                    candidate.coverage >= std::min(3u, best.coverage) &&
                    float(candidate.coverage) / float(candidate.opportunities) >= nearbyShare[best.tier] * 0.85f &&
                    candidate.cost < anchored.cost)
                    anchored = candidate;
            if (anchored.zone)
                return anchored;
        }
        return best;
    }

    inline size_t NextSurvey(std::vector<Site> const& sites, Region const& region,
        std::set<uint64_t> const& visited, float x, float y)
    {
        size_t best = sites.size();
        float distance = std::numeric_limits<float>::max();
        for (size_t index = 0; index < sites.size(); ++index)
        {
            auto const& site = sites[index];
            if (site.zone != region.zone || site.skill != region.skill || site.tier != region.tier ||
                visited.count(SurveyCell(site.x, site.y)))
                continue;
            float candidate = std::hypot(site.x - x, site.y - y);
            if (candidate < distance)
            {
                best = index;
                distance = candidate;
            }
        }
        return best;
    }

    inline void BlockSurveyNeighborhood(std::vector<Site> const& sites, std::set<uint64_t>& visited,
        float x, float y)
    {
        visited.insert(SurveyCell(x, y));
        for (auto const& site : sites)
            if (std::hypot(site.x - x, site.y - y) <= 192.0f)
                visited.insert(SurveyCell(site.x, site.y));
    }

    inline bool WorkBudget(uint32_t products, uint32_t actions, uint32_t secondary, bool primary)
    {
        return products < 12 && actions < 60 && (primary || secondary < 10);
    }

    inline bool DefensiveAttack(bool hostile, bool combatWithCompanion, bool attackingCompanionOrPet)
    {
        return hostile && (combatWithCompanion || attackingCompanionOrPet);
    }
}
#endif
