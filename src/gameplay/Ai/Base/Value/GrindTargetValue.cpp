/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "GrindTargetValue.h"
#include "CompanionLootSources.h"
#include "NewRpgInfo.h"
#include "Playerbots.h"
#include "ReputationMgr.h"
#include "ServerFacade.h"
#include "SharedDefines.h"
#include "World.h"

namespace
{
    bool IsSafeSoloPull(Creature const& target, Player const& bot, GuidVector const& nearby, PlayerbotAI& ai)
    {
        int32 const level = bot.GetLevel();
        if (target.GetLevel() > level + 1 || target.GetCreatureTemplate()->rank != CREATURE_ELITE_NORMAL)
            return false;

        float const assistanceRadius = sWorld->getFloatConfig(CONFIG_CREATURE_FAMILY_ASSISTANCE_RADIUS);
        uint32 weakAdds = 0;
        for (ObjectGuid const guid : nearby)
        {
            if (guid == target.GetGUID())
                continue;
            Unit* unit = ai.GetUnit(guid);
            Creature* add = unit ? unit->ToCreature() : nullptr;
            if (!add || !add->IsInWorld() || !add->IsAlive() || !add->IsHostileTo(&bot) ||
                !add->IsWithinLOSInMap(&target))
                continue;

            bool const assists = add->IsWithinDistInMap(&target, assistanceRadius) && add->CanAssistTo(&target, &bot);
            bool const nearbyAggro = add->HasReactState(REACT_AGGRESSIVE) &&
                add->IsWithinDistInMap(&target, add->GetAggroRange(&bot));
            if (!assists && !nearbyAggro)
                continue;

            if (add->GetCreatureTemplate()->rank != CREATURE_ELITE_NORMAL || add->GetLevel() > level - 2 ||
                target.GetLevel() > level - 2 || ++weakAdds > 1)
                return false;
        }
        return true;
    }
}

Unit* GrindTargetValue::Calculate()
{
    uint32 memberCount = 1;
    Group* group = bot->GetGroup();
    if (group)
        memberCount = group->GetMembersCount();

    Unit* target = nullptr;
    uint32 assistCount = 0;
    while (!target && assistCount < memberCount)
    {
        target = FindTargetForGrinding(assistCount++);
    }

    return target;
}

Unit* GrindTargetValue::FindTargetForGrinding(uint32 assistCount)
{
    Group* group = bot->GetGroup();
    Player* master = GetMaster();

    if (master && (master == bot || master->GetMapId() != bot->GetMapId() || master->IsBeingTeleported() ||
                   !GET_PLAYERBOT_AI(master)))
        master = nullptr;

    GuidVector attackers = context->GetValue<GuidVector>("attackers")->Get();
    for (ObjectGuid const guid : attackers)
    {
        Unit* unit = botAI->GetUnit(guid);
        if (!unit || !unit->IsAlive())
            continue;

        return unit;
    }

    GuidVector targets = *context->GetValue<GuidVector>("possible targets");
    if (targets.empty())
        return nullptr;

    bool const cautiousSolo = !bot->InBattleground() && IsSelfBot(bot) &&
        (!group || group->GetMembersCount() <= 1);
    bool const questCycle = botAI->selfbotCycle.enabled && IsSelfBot(bot) &&
        botAI->rpgInfo.GetStatus() == RPG_DO_QUEST;
    bool const focused = botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne";
    if (focused && !questCycle)
        return nullptr;
    float distance = 0;
    Unit* result = nullptr;
    std::unordered_map<uint32, bool> needForQuestMap;

    for (ObjectGuid const guid : targets)
    {
        Unit* unit = botAI->GetUnit(guid);
        if (!unit)
            continue;

        if (!unit->IsInWorld() || unit->IsDuringRemoveFromWorld())
            continue;

        if (unit->ToCreature() && !unit->ToCreature()->GetCreatureTemplate()->lootid &&
            bot->GetReactionTo(unit) >= REP_NEUTRAL)
            continue;

        if (!bot->IsHostileTo(unit) && unit->GetNpcFlags() != UNIT_NPC_FLAG_NONE)
            continue;

        bool const givesExperience = bot->isHonorOrXPTarget(unit);
        if (!givesExperience && !questCycle)
            continue;

        if (abs(bot->GetPositionZ() - unit->GetPositionZ()) > INTERACTION_DISTANCE)
            continue;

        if (!bot->InBattleground() && GetTargetingPlayerCount(unit) > assistCount)
            continue;

        // if (!bot->InBattleground() && master && master->GetDistance(unit) >= sPlayerbotAIConfig.grindDistance &&
        // !sRandomPlayerbotMgr.IsRandomBot(bot)) continue;

        // Bots in bot-groups no have a more limited range to look for grind target
        if (!bot->InBattleground() && master && botAI->HasStrategy("follow", BotState::BOT_STATE_NON_COMBAT) &&
            ServerFacade::instance().GetDistance2d(master, unit) > sPlayerbotAIConfig.lootDistance)
        {
            if (botAI->HasStrategy("debug grind", BotState::BOT_STATE_NON_COMBAT))
                botAI->TellMaster(chat->FormatWorldobject(unit) + " ignored (far from master).");
            continue;
        }

        if (!bot->InBattleground() && (int)unit->GetLevel() - (int)bot->GetLevel() > 4 && !unit->GetGUID().IsPlayer())
            continue;

        if (Creature* creature = unit->ToCreature())
            if (CreatureTemplate const* CreatureTemplate = creature->GetCreatureTemplate())
                if (CreatureTemplate->rank > CREATURE_ELITE_NORMAL && !AI_VALUE(bool, "can fight elite"))
                    continue;

        if (!bot->IsWithinLOSInMap(unit))
        {
            continue;
        }

        bool inactiveGrindStatus = botAI->rpgInfo.GetStatus() != RPG_WANDER_RANDOM && botAI->rpgInfo.GetStatus() != RPG_IDLE;

        float aggroRange = 30.0f;
        if (unit->ToCreature())
            aggroRange = std::min(30.0f, unit->ToCreature()->GetAggroRange(bot) + 10.0f);
        bool outOfAggro = unit->ToCreature() && bot->GetDistance(unit) > aggroRange;
        if (questCycle || (inactiveGrindStatus && outOfAggro))
        {
            if (needForQuestMap.find(unit->GetEntry()) == needForQuestMap.end())
                needForQuestMap[unit->GetEntry()] = needForQuest(unit);

            if (!needForQuestMap[unit->GetEntry()])
                continue;
        }

        if (cautiousSolo)
            if (Creature const* creature = unit->ToCreature())
                if (!IsSafeSoloPull(*creature, *bot, targets, *botAI))
                    continue;

        if (group)
        {
            Group::MemberSlotList const& groupSlot = group->GetMemberSlots();
            for (Group::member_citerator itr = groupSlot.begin(); itr != groupSlot.end(); itr++)
            {
                Player* member = ObjectAccessor::FindPlayer(itr->guid);
                if (!member || !member->IsAlive())
                    continue;

                float d = member->GetDistance(unit);
                if (!result || d < distance)
                {
                    distance = d;
                    result = unit;
                }
            }
        }
        else
        {
            float newdistance = bot->GetDistance(unit);
            if (!result || (newdistance < distance))
            {
                distance = newdistance;
                result = unit;
            }
        }
    }

    return result;
}

bool GrindTargetValue::needForQuest(Unit* target)
{
    QuestStatusMap& questMap = bot->getQuestStatusMap();
    if (botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne")
    {
        auto const* active = std::get_if<NewRpgInfo::DoQuest>(&botAI->rpgInfo.data);
        if (!active || bot->GetQuestStatus(active->questId) != QUEST_STATUS_INCOMPLETE)
            return false;
        auto const* quest = sObjectMgr->GetQuestTemplate(active->questId);
        auto const status = questMap.find(active->questId);
        auto const* creature = target->ToCreature();
        if (!quest || status == questMap.end() || !creature)
            return false;

        for (uint32 i = 0; i < QUEST_OBJECTIVES_COUNT; ++i)
            if (quest->RequiredNpcOrGo[i] == int32(target->GetEntry()) &&
                status->second.CreatureOrGOCount[i] < quest->RequiredNpcOrGoCount[i])
                return true;

        uint32 const loot = creature->GetCreatureTemplate()->lootid;
        for (uint32 i = 0; loot && i < QUEST_ITEM_OBJECTIVES_COUNT; ++i)
            if (status->second.ItemCount[i] < quest->RequiredItemCount[i] &&
                CompanionLootSources::Has(CompanionLootSourceIndex::Kind::Creature, loot,
                    quest->RequiredItemId[i], true))
                return true;

        return false;
    }
    for (auto& quest : questMap)
    {
        Quest const* questTemplate = sObjectMgr->GetQuestTemplate(quest.first);
        if (!questTemplate)
            continue;

        uint32 questId = questTemplate->GetQuestId();
        if (!questId)
            continue;

        QuestStatus status = bot->GetQuestStatus(questId);

        if (status == QUEST_STATUS_INCOMPLETE)
        {
            QuestStatusData const* questStatus = &bot->getQuestStatusMap()[questId];

            if (questTemplate->GetQuestLevel() > bot->GetLevel() + 5)
                continue;

            for (int j = 0; j < QUEST_OBJECTIVES_COUNT; j++)
            {
                int32 entry = questTemplate->RequiredNpcOrGo[j];

                if (entry && entry > 0)
                {
                    int required = questTemplate->RequiredNpcOrGoCount[j];
                    int available = questStatus->CreatureOrGOCount[j];

                    if (required && available < required && target->GetEntry() == uint32(entry))
                        return true;
                }
            }
        }
    }

    if (CreatureTemplate const* data = sObjectMgr->GetCreatureTemplate(target->GetEntry()))
    {
        if (uint32 lootId = data->lootid)
        {
            if (LootTemplates_Creature.HaveQuestLootForPlayer(lootId, bot))
            {
                return true;
            }
        }
    }

    return false;
}

uint32 GrindTargetValue::GetTargetingPlayerCount(Unit* unit)
{
    Group* group = bot->GetGroup();
    if (!group)
        return 0;

    uint32 count = 0;
    Group::MemberSlotList const& groupSlot = group->GetMemberSlots();
    for (Group::member_citerator itr = groupSlot.begin(); itr != groupSlot.end(); itr++)
    {
        Player* member = ObjectAccessor::FindPlayer(itr->guid);
        if (!member || !member->IsAlive() || member == bot)
            continue;

        PlayerbotAI* botAI = GET_PLAYERBOT_AI(member);
        if ((botAI && *botAI->GetAiObjectContext()->GetValue<Unit*>("current target") == unit) ||
            (!botAI && member->GetTarget() == unit->GetGUID()))
            ++count;
    }

    return count;
}
