/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */

#ifndef COMPANION_QUEST_CORPSE_LOOT_H
#define COMPANION_QUEST_CORPSE_LOOT_H

#include "Define.h"

class Creature;
class Player;
class WorldPacket;
class WorldSession;

// Return an outstanding quest item in the native loot generated for this body.
uint32 FindNeededQuestCorpseItem(Player* player, Creature* creature);

// Internal world-thread loot exchanges use the native response without opening a client loot window.
bool CaptureQuestCorpseLootResponse(WorldSession* session, WorldPacket const& packet);
bool IsInternalQuestCorpseLootPacket(WorldSession* session, WorldPacket const& packet);

#endif
