#include "CompanionEventCreatureSpawn.h"
#include <cassert>

int main()
{
#ifdef PERSONAL_CORE
    events = {10, 20};
#else
    manager.GameEventCreatureGuids = {{}, {10}, {20}};
#endif
    assert(IsCompanionEventCreatureSpawn(10));
    assert(IsCompanionEventCreatureSpawn(20));
    assert(!IsCompanionEventCreatureSpawn(30));
#ifdef PERSONAL_CORE
    events.erase(10);
    events.insert(30);
#else
    manager.GameEventCreatureGuids[1].clear();
    manager.GameEventCreatureGuids[2].push_back(30);
#endif
    assert(!IsCompanionEventCreatureSpawn(10));
    assert(IsCompanionEventCreatureSpawn(30));
}
