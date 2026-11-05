/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#ifndef COMPANION_FARM_OBSERVER_H
#define COMPANION_FARM_OBSERVER_H

#include "CompanionFarmPolicy.h"

class ChatHandler;
class PlayerbotAI;

// Session-only assignment: observing a character must not replace its companion order.
struct CompanionFarmObserverState
{
    bool active = false;
    bool taxiCheaterBefore = false;
    CompanionFarm::Assignment assignment;
};

bool IsCompanionFarmObserver(PlayerbotAI* ai);
bool HandleCompanionFarmObserverCommand(ChatHandler* handler, char const* args);

#endif
