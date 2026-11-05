#include "CompanionFarmRegionPolicy.h"
#include <cassert>
#include <iostream>

int main()
{
    using namespace CompanionFarm;
    assert(PeacefulTerritory(0, 4) && PeacefulTerritory(4, 4));
    assert(!PeacefulTerritory(2, 4));
    assert(PeacefulTerritory(2, 2) && !PeacefulTerritory(4, 2));
    assert(PeacefulTerritory(6, 4) && PeacefulTerritory(6, 2));
    assert(GatheringTier(false, 7, 75, 1) == 2); // Copper for an apprentice, regardless of character level.
    assert(GatheringTier(true, 7, 75, 65) == 0); // Tin is still inaccessible.
    assert(GatheringTier(false, 101, 150, 1) == 0); // Grey copper gives no gathering progression.
    assert(GatheringTier(true, 101, 150, 1) == 3); // Still useful for a real copper-based recipe.
    assert(GatheringTier(false, 75, 75, 65) == 0); // No fictitious progress at a rank cap.
    assert(GatheringTier(false, 75, 150, 65) == 2);

    std::vector<Site> sites = {{1, 130, 186, 2, 10, 10, 0},
        {2, 85, 186, 2, 300, 0, 0}, {3, 85, 186, 2, 400, 0, 0},
        {4, 85, 186, 2, 500, 0, 0}, {5, 85, 186, 2, 600, 0, 0}};
    auto region = ChooseRegion(sites, 0, 0, 0);
    assert(region.zone == 85 && region.coverage == 4); // Productive region beats one nearby spawn.
    for (uint32_t index = 0; index < 500; ++index)
        sites.push_back({1000 + index, 130, 186, 2, 10, 10, 0});
    assert(ChooseRegion(sites, 0, 0, 0).zone == 85); // Pooled duplicates cannot inflate regional density.
    sites.push_back({6, 215, 186, 3, 10000, 0, 0});
    assert(ChooseRegion(sites, 0, 0, 0).zone == 215); // A verified material need has priority over proximity.
    sites.back().tier = 0;
    assert(ChooseRegion(sites, 0, 0, 0).zone == 85);
    std::set<uint64_t> visited;
    size_t first = NextSurvey(sites, region, visited, 0, 0);
    assert(first == 1);
    visited.insert(SurveyCell(sites[first].x, sites[first].y));
    assert(NextSurvey(sites, region, visited, 0, 0) == 2);
    for (auto const& site : sites)
        visited.insert(SurveyCell(site.x, site.y));
    assert(NextSurvey(sites, region, visited, 0, 0) == sites.size());
    assert(ChooseRegion({}, 0, 0, 0).skill == 0);

    // Real 2026-11-05 profile: 55 useful copper areas / 83 usable areas locally,
    // versus 102 / 102 in the earlier region. Relocation is justified for a ten-craft project.
    std::vector<Site> copper;
    for (uint32_t index = 0; index < 83; ++index)
        copper.push_back({index + 1, 130, 186, index < 55 ? 3u : 0u,
            173.0f + float(index) * 96.0f, 0, 0});
    for (uint32_t index = 0; index < 102; ++index)
        copper.push_back({index + 100, 85, 186, 3, 2115.0f + float(index) * 96.0f, 500, 0});
    auto copperRegion = ChooseRegion(copper, 0, 0, 130);
    assert(copperRegion.zone == 85 && copperRegion.coverage == 102 && copperRegion.opportunities == 102);
    for (uint32_t index = 0; index < 1000; ++index)
        copper.push_back({index + 10000, 130, 186, 3, 173, 0, 0});
    assert(ChooseRegion(copper, 0, 0, 130).zone == 85);
    for (auto& site : copper)
        if (site.zone == 85)
            site.x += 100000; // A substantially remote region must not win on richness alone.
    assert(ChooseRegion(copper, 0, 0, 130).zone == 130);
    std::vector<Site> basin;
    for (uint32_t index = 0; index < 49; ++index)
        basin.push_back({index + 1, 215, 186, 3, 500.0f + index * 100.0f, 0, 0});
    for (uint32_t index = 0; index < 178; ++index)
        basin.push_back({index + 1000, 17, 186, index < 123 ? 3u : 0u,
            200.0f + index * 100.0f, 500, 0});
    assert(ChooseRegion(basin, 0, 0, 17, {215, 215, 215}).zone == 215);
    assert(ChooseRegion(basin, 0, 0, 17, {17, 215, 215}).zone == 215);
    for (auto& site : basin)
        if (site.zone == 215)
            site.tier = 0;
    assert(ChooseRegion(basin, 0, 0, 215, {215, 215, 215}).zone == 17);

    std::set<uint64_t> blocked;
    BlockSurveyNeighborhood({{1, 85, 186, 3, 0, 0, 0}, {2, 85, 186, 3, 100, 0, 0},
        {3, 85, 186, 3, 500, 0, 0}}, blocked, 0, 0);
    assert(blocked.count(SurveyCell(0, 0)) && blocked.count(SurveyCell(100, 0)));
    assert(!blocked.count(SurveyCell(500, 0)));
    assert(SurveyCell(-1, -1) != SurveyCell(1, 1));

    assert(!DefensiveAttack(true, false, false)); // No proactive attacks for experience or materials.
    assert(DefensiveAttack(true, true, false));
    assert(DefensiveAttack(true, false, true));
    assert(!DefensiveAttack(false, true, true));
    assert(WorkBudget(11, 59, 2, true));
    assert(!WorkBudget(12, 59, 0, true));
    assert(!WorkBudget(1, 60, 0, true));
    assert(WorkBudget(1, 1, 9, false));
    assert(!WorkBudget(1, 1, 10, false));
    std::cout << "PASS: profession thresholds, useful regions, real survey coverage, bounded work and defence\n";
}
