/*
 * WoW Compagnon, GNU GPL v2 or later.
 */
#ifndef COMPANION_EVENT_CREATURE_SPAWN_H
#define COMPANION_EVENT_CREATURE_SPAWN_H

#if __has_include("GameEventCreatureSpawn.h")
#include "GameEventCreatureSpawn.h"

inline bool IsCompanionEventCreatureSpawn(ObjectGuid::LowType spawn)
{
    return IsGameEventCreatureSpawn(spawn);
}
#else
#include "GameEventMgr.h"
#include <algorithm>

inline bool IsCompanionEventCreatureSpawn(ObjectGuid::LowType spawn)
{
    for (auto const& group : sGameEventMgr->GameEventCreatureGuids)
        if (std::find(group.begin(), group.end(), spawn) != group.end())
            return true;
    return false;
}
#endif

#endif
