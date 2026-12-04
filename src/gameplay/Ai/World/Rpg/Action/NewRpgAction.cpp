/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "NewRpgAction.h"
#include "AreaDefines.h"
#include "BroadcastHelper.h"
#include "CellImpl.h"
#include "ChatHelper.h"
#include "CompanionElevatorRoute.h"
#include "CompanionFarming.h"
#include "CompanionLearningRoute.h"
#include "ConditionMgr.h"
#include "DBCStores.h"
#include "G3D/Vector2.h"
#include "GossipDef.h"
#include "GridNotifiersImpl.h"
#include "Item.h"
#include "IVMapMgr.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "NewRpgInfo.h"
#include "NewRpgStrategy.h"
#include "Object.h"
#include "ObjectAccessor.h"
#include "ObjectDefines.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "PathGenerator.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotCooldowns.h"
#include "PlayerbotTextMgr.h"
#include "QuestDef.h"
#include "Random.h"
#include "SelfbotQuestSurvey.h"
#include "SharedDefines.h"
#include "SmartScriptMgr.h"
#include "Spell.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Timer.h"
#include "TravelMgr.h"
#include "WaypointMovementGenerator.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <list>
#include <optional>
#include <string_view>

void TellRpgStatusAction::WhisperStatusChange(Player* owner, std::string const& statusName)
{
    std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
        RPG_STATUS_CHANGED_KEY, RPG_STATUS_CHANGED_DEFAULT,
        {{"%status", statusName}});
    bot->Whisper(msg, LANG_UNIVERSAL, owner);
}

bool TellRpgStatusAction::Execute(Event event)
{
    Player* owner = event.getOwner();
    if (!owner)
        return false;

    std::string const text = event.getParam();
    if (text.empty())
    {
        std::string out = botAI->rpgInfo.ToString();
        bot->Whisper(out.c_str(), LANG_UNIVERSAL, owner);
        return true;
    }

    Player* master = botAI->GetMaster();
    bool isMaster = master && master->GetGUID() == owner->GetGUID();
    bool isGM = owner->GetSession() && owner->GetSession()->GetSecurity() >= SEC_GAMEMASTER;
    if (!isMaster && !isGM)
    {
        std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
            "rpg_debug_permission_error",
            "Only your master or a GM can change my rpg status.", {});
        bot->Whisper(msg, LANG_UNIVERSAL, owner);
        return false;
    }

    std::string name = text;
    uint32 questId = 0;
    static std::string const doQuestPrefix = "do quest ";
    size_t doQuestPos = text.find(doQuestPrefix);
    if (doQuestPos != std::string::npos)
    {
        name = "do quest";
        std::string idStr = text.substr(doQuestPos + doQuestPrefix.length());
        try
        {
            questId = static_cast<uint32>(std::stoul(idStr));
        }
        catch (std::exception const&)
        {
            questId = 0;
        }
    }

    NewRpgStatus status = NewRpgInfo::StatusFromString(name);
    NewRpgInfo& info = botAI->rpgInfo;

    if (status == RPG_IDLE)
    {
        info.ChangeToIdle();
        WhisperStatusChange(owner, "IDLE");
        return true;
    }
    else if (status == RPG_REST)
    {
        info.ChangeToRest();
        bot->SetStandState(UNIT_STAND_STATE_SIT);
        WhisperStatusChange(owner, "REST");
        return true;
    }
    else if (status == RPG_WANDER_RANDOM)
    {
        info.ChangeToWanderRandom();
        WhisperStatusChange(owner, "WANDER_RANDOM");
        return true;
    }
    else if (status == RPG_WANDER_NPC)
    {
        info.ChangeToWanderNpc();
        WhisperStatusChange(owner, "WANDER_NPC");
        return true;
    }
    else if (status == RPG_GO_GRIND)
    {
        WorldPosition pos = SelectRandomGrindPos(bot);
        if (pos == WorldPosition())
        {
            std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
                "rpg_no_grind_pos_error", "No grind position available.", {});
            bot->Whisper(msg, LANG_UNIVERSAL, owner);
            return false;
        }
        info.ChangeToGoGrind(pos);
        WhisperStatusChange(owner, "GO_GRIND");
        return true;
    }
    else if (status == RPG_GO_CAMP)
    {
        WorldPosition pos = SelectRandomCampPos(bot);
        if (pos == WorldPosition())
        {
            std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
                "rpg_no_camp_pos_error", "No camp position available.", {});
            bot->Whisper(msg, LANG_UNIVERSAL, owner);
            return false;
        }
        info.ChangeToGoCamp(pos);
        WhisperStatusChange(owner, "GO_CAMP");
        return true;
    }
    else if (status == RPG_TRAVEL_FLIGHT)
    {
        uint32 flightMasterEntry = 0;
        WorldPosition flightMasterPos;
        std::vector<uint32> path;
        if (!SelectRandomFlightTaxiNode(flightMasterEntry, flightMasterPos, path))
        {
            std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
                "rpg_no_flight_path_error", "No flight path available.", {});
            bot->Whisper(msg, LANG_UNIVERSAL, owner);
            return false;
        }
        info.ChangeToTravelFlight(flightMasterEntry, flightMasterPos, std::move(path));
        WhisperStatusChange(owner, "TRAVEL_FLIGHT");
        return true;
    }
    else if (status == RPG_OUTDOOR_PVP)
    {
        info.ChangeToOutdoorPvp();
        WhisperStatusChange(owner, "OUTDOOR_PVP");
        return true;
    }
    else if (status == RPG_DO_QUEST)
    {
        if (!questId)
        {
            for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
            {
                uint32 qid = bot->GetQuestSlotQuestId(slot);
                if (!qid)
                    continue;
                std::vector<POIInfo> poi;
                if (GetQuestPOIPosAndObjectiveIdx(qid, poi, true))
                {
                    questId = qid;
                    break;
                }
            }
        }
        if (!questId)
        {
            std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
                "rpg_no_quest_error", "No quest available; use 'do quest <id>'.", {});
            bot->Whisper(msg, LANG_UNIVERSAL, owner);
            return false;
        }
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        QuestStatus questStatus = bot->GetQuestStatus(questId);
        if (!quest || (questStatus != QUEST_STATUS_INCOMPLETE && questStatus != QUEST_STATUS_COMPLETE))
        {
            std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
                "rpg_invalid_quest_error", "Invalid quest %quest_id",
                {{"%quest_id", std::to_string(questId)}});
            bot->Whisper(msg, LANG_UNIVERSAL, owner);
            return false;
        }
        info.ChangeToDoQuest(questId, quest);
        WhisperStatusChange(owner, "DO_QUEST " + std::to_string(questId));
        return true;
    }

    std::string msg = PlayerbotTextMgr::instance().GetBotTextOrDefault(
        "rpg_unknown_status_error",
        "Unknown rpg status. Options: idle, rest, wander random, wander npc, "
        "go grind, go camp, do quest [<id>], travel flight, outdoor pvp.", {});
    bot->Whisper(msg, LANG_UNIVERSAL, owner);
    return false;
}

bool StartRpgDoQuestAction::Execute(Event event)
{
    Player* owner = event.getOwner();
    if (!owner)
        return false;

    std::string const text = event.getParam();
    PlayerbotChatHandler ch(owner);
    uint32 questId = ch.extractQuestId(text);
    Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
    if (quest)
    {
        botAI->rpgInfo.ChangeToDoQuest(questId, quest);
        bot->Whisper("Start to do quest " + std::to_string(questId), LANG_UNIVERSAL, owner);
        return true;
    }
    bot->Whisper("Invalid quest " + text, LANG_UNIVERSAL, owner);
    return false;
}

bool NewRpgStatusUpdateAction::Execute(Event /*event*/)
{
    if (IsCompanionFarmObserver(botAI))
        return ExecuteCompanionFarming(botAI);
    if (botAI->selfbotCycle.enabled && IsSelfBot(botAI->GetBot()))
        return ExecuteSelfbotCycle(botAI);

    NewRpgInfo& info = botAI->rpgInfo;
    NewRpgStatus status = info.GetStatus();
    switch (status)
    {
        case RPG_IDLE:
            return RandomChangeStatus({RPG_GO_CAMP, RPG_GO_GRIND, RPG_WANDER_RANDOM, RPG_WANDER_NPC, RPG_DO_QUEST,
                                       RPG_TRAVEL_FLIGHT, RPG_REST, RPG_OUTDOOR_PVP});

        case RPG_GO_GRIND:
        {
            auto& data = std::get<NewRpgInfo::GoGrind>(info.data);
            WorldPosition& originalPos = data.pos;
            assert(data.pos != WorldPosition());
            // GO_GRIND -> WANDER_RANDOM
            if (bot->GetExactDist(originalPos) < 10.0f)
            {
                info.ChangeToWanderRandom();
                return true;
            }
            break;
        }
        case RPG_GO_CAMP:
        {
            auto& data = std::get<NewRpgInfo::GoCamp>(info.data);
            WorldPosition& originalPos = data.pos;
            assert(data.pos != WorldPosition());
            // GO_CAMP -> WANDER_NPC
            if (bot->GetExactDist(originalPos) < 10.0f)
            {
                info.ChangeToWanderNpc();
                return true;
            }
            break;
        }
        case RPG_WANDER_RANDOM:
        {
            // WANDER_RANDOM -> IDLE
            if (info.HasStatusPersisted(statusWanderRandomDuration))
            {
                info.ChangeToIdle();
                return true;
            }
            break;
        }
        case RPG_WANDER_NPC:
        {
            if (info.HasStatusPersisted(statusWanderNpcDuration))
            {
                info.ChangeToIdle();
                return true;
            }
            break;
        }
        case RPG_DO_QUEST:
        {
            // DO_QUEST -> IDLE
            if (info.HasStatusPersisted(statusDoQuestDuration))
            {
                info.ChangeToIdle();
                return true;
            }
            break;
        }
        case RPG_TRAVEL_FLIGHT:
        {
            auto& data = std::get<NewRpgInfo::TravelFlight>(info.data);
            if (data.inFlight && !bot->IsInFlight())
            {
                // flight arrival
                info.ChangeToIdle();
                return true;
            }
            break;
        }
        case RPG_REST:
        {
            // REST -> IDLE
            if (info.HasStatusPersisted(statusRestDuration))
            {
                info.ChangeToIdle();
                return true;
            }
            break;
        }
        case RPG_OUTDOOR_PVP:
        {
            if (info.HasStatusPersisted(statusOutDoorPvPDuration))
            {
                info.ChangeToIdle();
                return true;
            }
            break;
        }
        default:
            break;
    }
    return false;
}

bool NewRpgGoGrindAction::Execute(Event /*event*/)
{
    if (SearchQuestGiverAndAcceptOrReward())
        return true;
    if (auto* data = std::get_if<NewRpgInfo::GoGrind>(&botAI->rpgInfo.data))
    {
        if (MoveFarTo(data->pos))
            return true;
        // Small nudge so the next tick's MoveFarTo starts from a
        // slightly different position. Kept small so it doesn't look
        // like the bot is abandoning its destination.
        return MoveRandomNear(10.0f);
    }

    return false;
}

bool NewRpgGoCampAction::Execute(Event /*event*/)
{
    if (SearchQuestGiverAndAcceptOrReward())
        return true;

    if (auto* data = std::get_if<NewRpgInfo::GoCamp>(&botAI->rpgInfo.data))
    {
        if (MoveFarTo(data->pos))
            return true;
        return MoveRandomNear(10.0f);
    }

    return false;
}

bool NewRpgWanderRandomAction::Execute(Event /*event*/)
{
    if (SearchQuestGiverAndAcceptOrReward())
        return true;

    return MoveRandomNear();
}

bool NewRpgWanderNpcAction::Execute(Event /*event*/)
{
    if (SearchQuestGiverAndAcceptOrReward())
        return true;

    NewRpgInfo& info = botAI->rpgInfo;
    auto* dataPtr = std::get_if<NewRpgInfo::WanderNpc>(&info.data);
    if (!dataPtr)
        return false;
    auto& data = *dataPtr;
    if (!data.npcOrGo)
    {
        // No npc can be found, switch to IDLE
        ObjectGuid npcOrGo = ChooseNpcOrGameObjectToInteract();
        if (npcOrGo.IsEmpty())
        {
            info.ChangeToIdle();
            return true;
        }
        data.npcOrGo = npcOrGo;
        data.lastReach = 0;
        return true;
    }

    WorldObject* object = ObjectAccessor::GetWorldObject(*bot, data.npcOrGo);
    if (object && IsWithinInteractionDist(object))
    {
        if (!data.lastReach)
        {
            data.lastReach = getMSTime();
            if (bot->CanInteractWithQuestGiver(object))
                InteractWithNpcOrGameObjectForQuest(data.npcOrGo);
            return true;
        }

        if (data.lastReach && GetMSTimeDiffToNow(data.lastReach) < npcStayTime)
            return false;

        // has reached the npc for more than `npcStayTime`, select the next target
        data.npcOrGo = ObjectGuid();
        data.lastReach = 0;
    }
    else
    {
        if (MoveWorldObjectTo(data.npcOrGo))
            return true;
        // NPC pathing failed (random offset in a wall, mmap hiccup, etc).
        // Take a small random step so the next tick retries from a
        // different spot instead of staring at the NPC from afar.
        return MoveRandomNear(15.0f);
    }

    return true;
}

bool NewRpgDoQuestAction::Execute(Event /*event*/)
{
    // A quest action can advance its waypoint before the next ground movement update.
    if (auto* detour = GetCompanionQuestDetour(botAI))
        if (auto const* quest = std::get_if<NewRpgInfo::DoQuest>(&botAI->rpgInfo.data))
            detour->FinishLeg(bot, botAI->rpgInfo.moveFarPos, quest->questId);

    auto const* learning = GetCompanionLearningRoute(botAI);
    if ((!learning || !learning->ControlsQuest(bot, botAI->selfbotCycle.activeQuest)) &&
        SearchQuestGiverAndAcceptOrReward())
        return true;

    NewRpgInfo& info = botAI->rpgInfo;
    auto* dataPtr = std::get_if<NewRpgInfo::DoQuest>(&info.data);
    if (!dataPtr)
        return false;
    auto& data = *dataPtr;
    uint32 questId = data.questId;
    uint8 questStatus = bot->GetQuestStatus(questId);
    if (IsSelfBot(bot) && botAI->selfbotCycle.enabled && TryUseQuestItem(data))
        return true;

    switch (questStatus)
    {
        case QUEST_STATUS_INCOMPLETE:
            return DoIncompleteQuest(data);
        case QUEST_STATUS_COMPLETE:
            return DoCompletedQuest(data);
        default:
            break;
    }
    info.ChangeToIdle();
    return true;
}

namespace
{
    constexpr int32 QuestCompletion = -1;
    constexpr uint32 QuestItemSearchInterval = 350;
    constexpr uint32 QuestItemDiagnosticInterval = 10000;
    constexpr uint32 QuestItemCreditWait = 20000;
    constexpr float QuestItemCreatureApproachLimit = 300.0f;

    bool CoversPatrolCells(CellArea const& active, CellArea const& required)
    {
        return active.low_bound.x_coord <= required.low_bound.x_coord &&
            active.low_bound.y_coord <= required.low_bound.y_coord &&
            active.high_bound.x_coord >= required.high_bound.x_coord &&
            active.high_bound.y_coord >= required.high_bound.y_coord;
    }

    struct QuestItemObjective
    {
        int32 Index;
        uint32 Entry = 0;
        bool GameObjectTarget = false;
        bool ExplicitTarget = false;
        ConditionList* Conditions = nullptr;
    };

    uint32 QuestItemProgress(QuestStatusData const& status, int32 index)
    {
        if (index == QuestCompletion)
            return status.Status;
        if (index < QUEST_OBJECTIVES_COUNT)
            return status.CreatureOrGOCount[index];
        return status.ItemCount[index - QUEST_OBJECTIVES_COUNT];
    }

    bool IsQuestItemTargetCondition(Condition const* condition, uint32 entry, bool gameObject)
    {
        return condition && !condition->NegativeCondition && !condition->ConditionTarget &&
            condition->ConditionType == CONDITION_OBJECT_ENTRY_GUID && condition->ConditionValue2 == entry &&
            condition->ConditionValue1 == (gameObject ? TYPEID_GAMEOBJECT : TYPEID_UNIT);
    }

    std::optional<QuestItemObjective> GetQuestItemObjective(
        Quest const& quest, QuestStatusData const& status, SpellInfo const& spell)
    {
        for (SpellEffectInfo const& effect : spell.GetEffects())
        {
            // A cast which directly produces an outstanding turn-in item needs no target supplied by us.
            if (effect.IsEffect(SPELL_EFFECT_CREATE_ITEM) && effect.ItemType && !spell.GetExplicitTargetMask())
                for (uint32 index = 0; index < QUEST_ITEM_OBJECTIVES_COUNT; ++index)
                    if (quest.RequiredItemId[index] == effect.ItemType &&
                        status.ItemCount[index] < quest.RequiredItemCount[index])
                        return QuestItemObjective{int32(QUEST_OBJECTIVES_COUNT + index)};

            if (effect.IsEffect(SPELL_EFFECT_QUEST_COMPLETE) && effect.MiscValue > 0 &&
                uint32(effect.MiscValue) == quest.GetQuestId() && !spell.GetExplicitTargetMask())
                return QuestItemObjective{QuestCompletion};

            Targets const target = effect.TargetA.GetTarget();
            bool const gameObject = target == TARGET_GAMEOBJECT_NEARBY_ENTRY || target == TARGET_GAMEOBJECT_TARGET;
            bool const creature = target == TARGET_UNIT_NEARBY_ENTRY || target == TARGET_UNIT_TARGET_ANY ||
                target == TARGET_UNIT_TARGET_ALLY || target == TARGET_UNIT_TARGET_ENEMY;
            bool const explicitTarget = target != TARGET_UNIT_NEARBY_ENTRY && target != TARGET_GAMEOBJECT_NEARBY_ENTRY;
            for (int32 index = 0; index < QUEST_OBJECTIVES_COUNT; ++index)
            {
                int32 const objective = quest.RequiredNpcOrGo[index];
                if (!objective || status.CreatureOrGOCount[index] >= quest.RequiredNpcOrGoCount[index])
                    continue;

                if ((effect.IsEffect(SPELL_EFFECT_KILL_CREDIT) || effect.IsEffect(SPELL_EFFECT_KILL_CREDIT2)) &&
                    objective > 0 && effect.MiscValue == objective && !spell.GetExplicitTargetMask())
                    return QuestItemObjective{index};

                if (!effect.ImplicitTargetConditions || (objective < 0 ? !gameObject : !creature))
                    continue;

                uint32 const entry = uint32(objective < 0 ? -int64(objective) : objective);
                if (std::ranges::any_of(*effect.ImplicitTargetConditions, [entry, gameObject](Condition const* cond)
                    { return IsQuestItemTargetCondition(cond, entry, gameObject); }))
                    return QuestItemObjective{index, entry, gameObject, explicitTarget,
                        effect.ImplicitTargetConditions};
            }
        }
        return std::nullopt;
    }

    SpellInfo const* GetQuestItemSpell(Item const& item)
    {
        // ImbueItem sends the first spell on an item through the same handler as the client.
        for (auto const& spell : item.GetTemplate()->Spells)
            if (spell.SpellId > 0)
                return spell.SpellTrigger == ITEM_SPELLTRIGGER_ON_USE ?
                    sSpellMgr->GetSpellInfo(spell.SpellId) : nullptr;
        return nullptr;
    }

    GameObject* FindQuestItemFocus(Player* player, uint32 focusId, float searchRange)
    {
        GameObject* found = nullptr;
        float best = searchRange;
        bool inRange = false;
        Acore::GameObjectFocusCheck canUse(player, focusId);
        auto check = [&](GameObject* object)
        {
            auto const* info = object->GetGOInfo();
            if (info->type != GAMEOBJECT_TYPE_SPELL_FOCUS || !object->isSpawned() ||
                info->spellFocus.focusId != focusId)
                return false;

            float const distance = player->GetExactDist(object);
            bool const usable = canUse(object);
            if ((inRange && !usable) || (usable == inRange && distance >= best))
                return false;

            best = distance;
            inRange = usable;
            return true;
        };
        Acore::GameObjectLastSearcher<decltype(check)> searcher(player, found, check);
        Cell::VisitObjects(player, searcher, searchRange);
        return found;
    }

    struct QuestItemTarget
    {
        WorldObject* Object = nullptr;
        bool InRange = false;
        char const* Reason = "target_missing";
        uint32 NativeResult = 0;
        WorldObject* Observed = nullptr;
    };

    QuestItemTarget FindQuestItemTarget(Player* player, QuestItemObjective const& objective, SpellInfo const& spell,
        float spellRange, float searchRange, ObjectGuid::LowType knownCreatureSpawn)
    {
        QuestItemTarget result;
        Acore::WorldObjectSpellNearbyTargetCheck inRange(
            spellRange, player, &spell, TARGET_CHECK_ENTRY, objective.Conditions);
        auto consider = [&](WorldObject* candidate)
        {
            if (!candidate || !candidate->IsInWorld() || candidate->GetEntry() != objective.Entry)
                return;
            if (objective.GameObjectTarget)
            {
                GameObject* object = candidate->ToGameObject();
                if (!object || !object->isSpawned())
                    return;
            }
            else
            {
                Creature* creature = candidate->ToCreature();
                if (!creature || !creature->IsAlive())
                    return;
            }

            if (!result.Observed || player->GetExactDist(candidate) < player->GetExactDist(result.Observed))
                result.Observed = candidate;

            if (!candidate->InSamePhase(player) || !candidate->IsInMap(player))
            {
                if (!result.Object)
                    result.Reason = "target_phase_or_map_rejected";
                return;
            }

            if (!objective.ExplicitTarget && inRange(candidate))
            {
                result = {candidate, true, "target_ready", 0, candidate};
                return;
            }

            if (result.InRange)
                return;
            SpellCastResult const castResult = spell.CheckTarget(player, candidate, !objective.ExplicitTarget);
            if (castResult != SPELL_CAST_OK)
            {
                if (!result.Object)
                {
                    result.Reason = "native_target_rejected";
                    result.NativeResult = uint32(castResult);
                }
                return;
            }

            if (!sConditionMgr->IsObjectMeetToConditions(candidate, player, *objective.Conditions))
            {
                if (!result.Object)
                    result.Reason = "target_conditions_rejected";
                return;
            }

            float const distance = player->GetExactDist(candidate);
            float const approachLimit = objective.GameObjectTarget ? searchRange : QuestItemCreatureApproachLimit;
            if (distance > approachLimit || (result.Object && distance >= player->GetExactDist(result.Object)))
                return;

            bool const canCast = objective.ExplicitTarget && candidate->IsWithinDistInMap(player, spellRange);
            char const* reason = "target_out_of_range";
            if (!objective.ExplicitTarget &&
                candidate->GetDistance2d(player->GetPositionX(), player->GetPositionY()) < spellRange)
                reason = "native_nearby_rejected";
            result = {candidate, canCast, reason, 0, candidate};
        };

        player->DoForAllVisibleWorldObjects(consider);
        if (!result.InRange)
        {
            uint32 const container = objective.GameObjectTarget ? GRID_MAP_TYPE_MASK_GAMEOBJECT :
                GRID_MAP_TYPE_MASK_CREATURE;
            Acore::WorldObjectWorker<decltype(consider)> searcher(player, consider, container);
            Cell::VisitObjects(player, searcher, searchRange);
        }
        if (!result.InRange && knownCreatureSpawn && !objective.GameObjectTarget)
        {
            auto const spawns = player->GetMap()->GetCreatureBySpawnIdStore().equal_range(knownCreatureSpawn);
            for (auto spawn = spawns.first; spawn != spawns.second; ++spawn)
                consider(spawn->second);
        }
        return result;
    }

}

bool NewRpgDoQuestAction::SearchQuestItemPatrol(uint32 entry, float searchRange, Creature const* tracked)
{
    constexpr uint32 maxPatrolLegs = 16;
    constexpr uint32 patrolSearchTime = 150000;
    constexpr uint32 patrolMoveInterval = 2000;
    constexpr float patrolLegLength = 42.0f;

    if (_itemPatrol.Entry != entry || _itemPatrol.Map != bot->GetMapId() || (tracked && !_itemPatrol.WaitForPass))
    {
        _itemPatrol = {};
        _itemPatrol.Entry = entry;
        _itemPatrol.Map = bot->GetMapId();
        _itemPatrol.WaitForPass = tracked != nullptr;
    }

    if (_itemPatrol.NoRepeatingPath)
        return false;

    if (!_itemPatrol.Path)
    {
        // The last measured distance is a lower bound after subtracting the distance moved since that scan.
        bool const retrying = _itemPatrol.LastLookupAt != 0;
        constexpr float distanceTolerance = 0.01f;
        if (retrying && (GetMSTimeDiffToNow(_itemPatrol.LastLookupAt) < patrolMoveInterval ||
            bot->GetExactDist(_itemPatrol.LastLookupPosition) + searchRange + distanceTolerance <=
                _itemPatrol.WaypointDistanceAtLookup))
            return false;

        CreatureTemplate const* creature = sObjectMgr->GetCreatureTemplate(entry);
        if (!creature || creature->AIName != "SmartAI")
        {
            _itemPatrol.NoRepeatingPath = true;
            return false;
        }

        auto const scripts = SmartAIMgr::instance()->GetScript(int32(entry), SMART_SCRIPT_TYPE_CREATURE);
        float closestDistance = std::numeric_limits<float>::max();
        uint32 closestPath = 0;
        uint32 closestWaypoint = 0;
        for (SmartScriptHolder const& script : scripts)
        {
            if (script.GetActionType() != SMART_ACTION_ESCORT_START || script.GetEventType() != SMART_EVENT_RESET ||
                !script.action.wpStart.repeat)
                continue;
            auto const* path = sSmartWaypointMgr->GetPath(script.action.wpStart.pathID);
            if (!path || path->Nodes.size() < 2 || path->Nodes.size() > 256)
                continue;
            for (uint32 index = 0; index < path->Nodes.size(); ++index)
            {
                WaypointNode const& point = path->Nodes[index];
                float const distance = bot->GetExactDist(point.X, point.Y, point.Z);
                if (distance < closestDistance)
                {
                    closestDistance = distance;
                    closestPath = path->Id ? path->Id : script.action.wpStart.pathID;
                    closestWaypoint = index;
                }
            }
        }

        if (!closestPath)
        {
            _itemPatrol.NoRepeatingPath = true;
            return false;
        }
        if (closestDistance >= searchRange)
        {
            _itemPatrol.LastLookupAt = _itemCheckAt;
            _itemPatrol.LastLookupPosition = bot->GetPosition();
            _itemPatrol.WaypointDistanceAtLookup = closestDistance;
            if (!retrying)
                LOG_INFO("playerbots.companion", "[QuestItem] patrol_outside_range bot={} quest={} target={} "
                    "distance={} range={}", bot->GetName(), _itemQuest, entry, closestDistance, searchRange);
            return false;
        }

        _itemPatrol.Path = closestPath;
        _itemPatrol.Next = closestWaypoint;
        _itemPatrol.StartedAt = _itemCheckAt;
        if (retrying)
            LOG_INFO("playerbots.companion", "[QuestItem] patrol_acquired bot={} quest={} target={} path={} "
                "distance={} range={}", bot->GetName(), _itemQuest, entry, closestPath, closestDistance, searchRange);
    }

    auto const* path = sSmartWaypointMgr->GetPath(_itemPatrol.Path);
    if (!path || path->Nodes.size() < 2 || _itemPatrol.Next >= path->Nodes.size() ||
        GetMSTimeDiffToNow(_itemPatrol.StartedAt) >= patrolSearchTime)
        return false;

    if (_itemPatrol.WaitForPass && tracked)
    {
        float const activation = bot->GetGridActivationRange();
        auto const targetCell = Acore::ComputeCellCoord(tracked->GetPositionX(), tracked->GetPositionY()).normalize();
        CellArea const playerArea = Cell::CalculateCellArea(bot->GetPositionX(), bot->GetPositionY(), activation);
        CellArea patrolArea(targetCell, targetCell);
        if (!CoversPatrolCells(playerArea, patrolArea))
        {
            if (_itemPatrol.HasInterception && bot->isMoving())
                bot->StopMoving();
            _itemPatrol.HasInterception = false;
            return false;
        }

        if (!_itemPatrol.HasInterception &&
            (!_itemPatrol.PlanAt || GetMSTimeDiffToNow(_itemPatrol.PlanAt) >= patrolMoveInterval))
        {
            _itemPatrol.PlanAt = _itemCheckAt;
            auto const& nodes = path->Nodes;
            auto const nearestToTarget = std::ranges::min_element(nodes, {}, [tracked](WaypointNode const& point)
            {
                return tracked->GetExactDist(point.X, point.Y, point.Z);
            });
            uint32 const size = nodes.size();
            uint32 index = std::distance(nodes.begin(), nearestToTarget);
            float travelled = tracked->GetExactDist(nearestToTarget->X, nearestToTarget->Y, nearestToTarget->Z);
            float const targetSpeed = std::max(1.0f, tracked->GetSpeed(MOVE_RUN));
            float const botSpeed = std::max(1.0f, bot->GetSpeed(MOVE_RUN));
            for (uint32 step = 0; step < size; ++step)
            {
                auto const& from = nodes[index];
                index = (index + 1) % size;
                auto const& to = nodes[index];
                travelled += G3D::Vector3(to.X - from.X, to.Y - from.Y, to.Z - from.Z).length();
                CellCoord const cell = Acore::ComputeCellCoord(to.X, to.Y).normalize();
                patrolArea.low_bound.x_coord = std::min(patrolArea.low_bound.x_coord, cell.x_coord);
                patrolArea.low_bound.y_coord = std::min(patrolArea.low_bound.y_coord, cell.y_coord);
                patrolArea.high_bound.x_coord = std::max(patrolArea.high_bound.x_coord, cell.x_coord);
                patrolArea.high_bound.y_coord = std::max(patrolArea.high_bound.y_coord, cell.y_coord);

                // Allow time to reach casting distance and keep the approaching creature ticking.
                float const direct = bot->GetExactDist(to.X, to.Y, to.Z);
                float const arrival = std::max(0.0f, direct - 15.0f) * 1.35f / botSpeed + 5.0f;
                if (direct > searchRange * 2.0f || arrival >= travelled / targetSpeed)
                    continue;
                if (!CoversPatrolCells(Cell::CalculateCellArea(to.X, to.Y, activation), patrolArea))
                    continue;

                _itemPatrol.Next = index;
                _itemPatrol.HasInterception = true;
                break;
            }
        }
    }
    if (_itemPatrol.WaitForPass && !_itemPatrol.HasInterception)
        return false;

    auto const& next = path->Nodes[_itemPatrol.Next];
    if (_itemPatrol.WaitForPass && bot->GetExactDist(next.X, next.Y, next.Z) < 6.0f)
    {
        if (bot->isMoving())
            bot->StopMoving();
        return true;
    }
    if (!_itemPatrol.WaitForPass && (!_itemPatrol.Legs || bot->GetExactDist(next.X, next.Y, next.Z) < 6.0f))
    {
        uint32 const size = path->Nodes.size();
        if (_itemPatrol.Legs >= maxPatrolLegs || _itemPatrol.Segments >= size)
            return false;

        float length = 0.0f;
        for (; _itemPatrol.Segments < size && length < patrolLegLength; ++_itemPatrol.Segments)
        {
            auto const& from = path->Nodes[_itemPatrol.Next];
            _itemPatrol.Next = (_itemPatrol.Next + 1) % size;
            auto const& to = path->Nodes[_itemPatrol.Next];
            length += G3D::Vector3(to.X - from.X, to.Y - from.Y, to.Z - from.Z).length();
        }
        ++_itemPatrol.Legs;
    }

    if (bot->isMoving() || (_itemPatrol.LastMove && GetMSTimeDiffToNow(_itemPatrol.LastMove) < patrolMoveInterval))
        return true;
    _itemPatrol.LastMove = _itemCheckAt;

    auto const& goal = path->Nodes[_itemPatrol.Next];
    WorldPosition const destination(bot->GetMapId(), goal.X, goal.Y, goal.Z);
    return MoveFarTo(destination, false);
}

bool NewRpgDoQuestAction::TryUseQuestItem(NewRpgInfo::DoQuest const& data)
{
    if (_itemQuest != data.questId)
    {
        _itemQuest = data.questId;
        _itemCheckAt = 0;
        _itemDiagnosticAt = 0;
        _itemWorking = false;
        _pendingItem = {};
        _itemPatrol = {};
        _itemCreatureSpawn = 0;
    }

    auto const questStatus = bot->getQuestStatusMap().find(data.questId);
    if (!data.quest || questStatus == bot->getQuestStatusMap().end())
        return false;
    QuestStatusData const& status = questStatus->second;

    if (_pendingItem.Spell)
    {
        uint32 const progress = QuestItemProgress(status, _pendingItem.Objective);
        if (status.Status == QUEST_STATUS_COMPLETE || progress > _pendingItem.Progress)
        {
            LOG_INFO("playerbots.companion", "[QuestItem] confirmed bot={} quest={} item={} spell={} progress={}",
                bot->GetName(), data.questId, _pendingItem.Item, _pendingItem.Spell, progress);
        }
        else if (GetMSTimeDiffToNow(_pendingItem.StartedAt) < _pendingItem.Wait)
            return true;
        else
        {
            LOG_INFO("playerbots.companion", "[QuestItem] no_progress bot={} quest={} item={} spell={}",
                bot->GetName(), data.questId, _pendingItem.Item, _pendingItem.Spell);
        }
        _pendingItem = {};
    }

    auto const* elevator = GetCompanionElevatorRoute(botAI);
    if (status.Status != QUEST_STATUS_INCOMPLETE || !bot->IsAlive() || bot->IsInCombat() || bot->IsInFlight() ||
        bot->IsNonMeleeSpellCast(false) || bot->GetLootGUID() || bot->GetVehicle() || bot->GetTransport() ||
        bot->IsFlying() || bot->IsFalling() || !botAI->CanMove() || (elevator && elevator->OwnsTransport()))
        return false;

    if (_itemCheckAt && GetMSTimeDiffToNow(_itemCheckAt) < QuestItemSearchInterval)
        return _itemWorking;
    _itemCheckAt = getMSTime();
    _itemWorking = false;

    Quest const& quest = *data.quest;
    std::array<uint32, QUEST_SOURCE_ITEM_IDS_COUNT + 1> sourceItems{};
    sourceItems.front() = quest.GetSrcItemId();
    std::ranges::copy(quest.ItemDrop, sourceItems.begin() + 1);
    float const searchRange = std::min(bot->GetVisibilityRange(), 120.0f);
    for (uint32 entry : sourceItems)
    {
        Item* item = entry ? bot->GetItemByEntry(entry) : nullptr;
        if (!item || bot->CanUseItem(item) != EQUIP_ERR_OK)
            continue;
        SpellInfo const* spell = GetQuestItemSpell(*item);
        if (!spell)
            continue;
        auto audit = [&](char const* reason, uint32 expected = 0, float range = 0.0f, uint32 detail = 0,
                         WorldObject const* observed = nullptr)
        {
            if (_itemDiagnosticAt && GetMSTimeDiffToNow(_itemDiagnosticAt) < QuestItemDiagnosticInterval)
                return;
            _itemDiagnosticAt = _itemCheckAt;

            float const distance = observed ? bot->GetExactDist(observed) : 0.0f;
            float const distance2d = observed ?
                observed->GetDistance2d(bot->GetPositionX(), bot->GetPositionY()) : 0.0f;
            auto const* creature = observed ? observed->ToCreature() : nullptr;
            LOG_INFO("playerbots.companion",
                "[QuestItem] waiting bot={} quest={} item={} spell={} reason={} expected={} range={} detail={} "
                "target={} spawn={} target_at=({},{},{}) bot_at=({},{},{}) distance={} distance2d={}",
                bot->GetName(), data.questId, entry, spell->Id, reason, expected, range, detail,
                (observed ? observed->GetGUID() : ObjectGuid::Empty).ToString(),
                creature ? creature->GetSpawnId() : 0, observed ? observed->GetPositionX() : 0.0f,
                observed ? observed->GetPositionY() : 0.0f, observed ? observed->GetPositionZ() : 0.0f,
                bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), distance, distance2d);
        };

        auto const objective = GetQuestItemObjective(quest, status, *spell);
        if (!objective)
        {
            auto const& effect = spell->GetEffects().front();
            uint32 const conditions = effect.ImplicitTargetConditions ? effect.ImplicitTargetConditions->size() : 0;
            audit("objective_unmatched", uint32(effect.TargetA.GetTarget()), 0.0f, conditions);
            continue;
        }

        WorldObject* target = nullptr;
        GameObject* focus = nullptr;
        if (spell->RequiresSpellFocus)
        {
            focus = FindQuestItemFocus(bot, spell->RequiresSpellFocus, searchRange);
            if (!focus)
            {
                audit("focus_missing", spell->RequiresSpellFocus, searchRange);
                continue;
            }
            if (!Acore::GameObjectFocusCheck(bot, spell->RequiresSpellFocus)(focus))
            {
                audit("focus_out_of_range", spell->RequiresSpellFocus, focus->GetGOInfo()->spellFocus.dist, 0, focus);
                float const approach = std::max(0.5f, focus->GetGOInfo()->spellFocus.dist - 2.0f);
                _itemWorking = bot->isMoving() || MoveNear(focus, approach) ||
                    MoveWorldObjectTo(focus->GetGUID(), approach);
                return _itemWorking;
            }
        }

        if (objective->Entry)
        {
            float const spellRange = spell->GetMaxRange(spell->IsPositive(), bot);
            if (spellRange <= 0.0f)
            {
                audit("target_range_missing", objective->Entry);
                continue;
            }
            auto const found = FindQuestItemTarget(bot, *objective, *spell,
                spellRange, std::max(searchRange, spellRange), _itemCreatureSpawn);
            target = found.Object;
            WorldObject const* observed = target ? target : found.Observed;
            if (Creature const* creature = observed ? observed->ToCreature() : nullptr;
                creature && creature->GetSpawnId() && creature->InSamePhase(bot) && creature->IsInMap(bot))
                _itemCreatureSpawn = creature->GetSpawnId();

            if (!target)
            {
                if (!objective->GameObjectTarget && std::string_view(found.Reason) == "target_missing" &&
                    SearchQuestItemPatrol(objective->Entry, searchRange))
                {
                    _itemWorking = true;
                    audit(_itemPatrol.WaitForPass ? "patrol_wait" : "patrol_search",
                        objective->Entry, searchRange,
                        _itemPatrol.WaitForPass ? _itemPatrol.Next + 1 : _itemPatrol.Legs);
                    return true;
                }
                audit(found.Reason, objective->Entry, searchRange, found.NativeResult, found.Observed);
                continue;
            }

            if (!found.InRange || !bot->IsWithinLOSInMap(target))
            {
                if (!objective->GameObjectTarget && !found.InRange &&
                    std::string_view(found.Reason) == "target_out_of_range" &&
                    SearchQuestItemPatrol(objective->Entry, searchRange, target->ToCreature()))
                {
                    _itemWorking = true;
                    char const* reason = bot->isMoving() ? "patrol_intercept" : "patrol_wait";
                    audit(reason, objective->Entry, spellRange, _itemPatrol.Next + 1, target);
                    return true;
                }
                char const* reason = found.InRange ? "target_line_of_sight" : found.Reason;
                if (!found.InRange && _itemPatrol.WaitForPass && _itemPatrol.Path)
                    reason = "patrol_approach";
                audit(reason, objective->Entry, spellRange, 0, target);
                if (std::string_view(found.Reason) == "native_nearby_rejected")
                    continue;

                float const approach = std::max(0.5f, spellRange - 4.0f);
                if (bot->isMoving())
                    _itemWorking = true;
                else if (bot->GetExactDist(target) > 40.0f)
                    _itemWorking = MoveFarTo(WorldPosition(target), false);
                else
                    _itemWorking = MoveNear(target, approach) || MoveWorldObjectTo(target->GetGUID(), approach);
                return _itemWorking;
            }
        }

        if (bot->isMoving())
        {
            bot->StopMoving();
            _itemWorking = true;
            return true;
        }

        if (PlayerbotCooldowns::Has(bot, spell->Id))
        {
            audit("spell_cooldown");
            continue;
        }

        uint32 const wait = objective->Entry ? QuestItemCreditWait :
            std::max<uint32>(5000, uint32(spell->CalcCastTime()) + 3000);
        _pendingItem = {spell->Id, entry, _itemCheckAt, wait, QuestItemProgress(status, objective->Index),
            objective->Index};
        _itemWorking = true;
        LOG_INFO("playerbots.companion", "[QuestItem] requested bot={} quest={} item={} spell={} target={} focus={}",
            bot->GetName(), data.questId, entry, spell->Id,
            (target ? target->GetGUID() : ObjectGuid::Empty).ToString(),
            (focus ? focus->GetGUID() : ObjectGuid::Empty).ToString());
        if (objective->ExplicitTarget && target)
            botAI->ImbueItem(item, objective->GameObjectTarget ? TARGET_FLAG_GAMEOBJECT : TARGET_FLAG_UNIT,
                target->GetGUID());
        else
            botAI->ImbueItem(item);
        return true;
    }
    return false;
}

bool NewRpgDoQuestAction::DoIncompleteQuest(NewRpgInfo::DoQuest& data)
{
    uint32 questId = data.questId;
    if (data.pos != WorldPosition())
    {
        /// @TODO: extract to a new function
        int32 currentObjective = data.objectiveIdx;
        // check if the objective has completed
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        QuestStatusData const& q_status = bot->getQuestStatusMap().at(questId);
        bool completed = true;
        if (currentObjective < QUEST_OBJECTIVES_COUNT)
        {
            if (q_status.CreatureOrGOCount[currentObjective] < quest->RequiredNpcOrGoCount[currentObjective])
                completed = false;
        }
        else if (currentObjective < QUEST_OBJECTIVES_COUNT + QUEST_ITEM_OBJECTIVES_COUNT)
        {
            if (q_status.ItemCount[currentObjective - QUEST_OBJECTIVES_COUNT] <
                quest->RequiredItemCount[currentObjective - QUEST_OBJECTIVES_COUNT])
                completed = false;
        }
        // the current objective is completed, clear and find a new objective later
        if (completed)
        {
            data.lastReachPOI = 0;
            data.pos = WorldPosition();
            data.objectiveIdx = 0;
        }
    }
    if (data.pos == WorldPosition())
    {
        std::vector<POIInfo> poiInfo;
        if (!GetQuestPOIPosAndObjectiveIdx(questId, poiInfo))
        {
            // can't find a poi pos to go, stop doing quest for now
            botAI->rpgInfo.ChangeToIdle();
            return true;
        }
        uint32 rndIdx = 0;
        if (botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne")
        {
            for (uint32 i = 1; i < poiInfo.size(); ++i)
                if (bot->GetDistance2d(poiInfo[i].pos.x, poiInfo[i].pos.y) <
                    bot->GetDistance2d(poiInfo[rndIdx].pos.x, poiInfo[rndIdx].pos.y))
                    rndIdx = i;
        }
        else
            rndIdx = urand(0, poiInfo.size() - 1);
        G3D::Vector2 nearestPoi = poiInfo[rndIdx].pos;
        int32 objectiveIdx = poiInfo[rndIdx].objectiveIdx;

        float dx = nearestPoi.x, dy = nearestPoi.y;

        // z = MAX_HEIGHT as we do not know accurate z
        float dz = std::max(bot->GetMap()->GetHeight(dx, dy, MAX_HEIGHT), bot->GetMap()->GetWaterLevel(dx, dy));

        // double check for GetQuestPOIPosAndObjectiveIdx
        if (dz == INVALID_HEIGHT || dz == VMAP_INVALID_HEIGHT_VALUE)
            return false;

        WorldPosition pos(bot->GetMapId(), dx, dy, dz);
        data.lastReachPOI = 0;
        data.pos = pos;
        data.objectiveIdx = objectiveIdx;
    }

    if (bot->GetDistance(data.pos) > 10.0f && !data.lastReachPOI)
    {
        if (botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne")
        {
            char const* routeStatus = nullptr;
            return MoveFarTo(data.pos, false, &routeStatus);
        }
        if (MoveFarTo(data.pos))
            return true;
        // Long-range sampler couldn't land a candidate — nudge the
        // bot a short distance so the next tick retries from a
        // different position instead of sitting idle.
        return MoveRandomNear(10.0f);
    }
    // Now we are near the quest objective
    // kill mobs and looting quest should be done automatically by grind strategy

    if (!data.lastReachPOI)
    {
        data.lastReachPOI = getMSTime();
        return true;
    }
    // stayed at this POI for more than 5 minutes
    if (GetMSTimeDiffToNow(data.lastReachPOI) >= poiStayTime)
    {
        bool hasProgression = false;
        int32 currentObjective = data.objectiveIdx;
        // check if the objective has progression
        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        QuestStatusData const& q_status = bot->getQuestStatusMap().at(questId);
        if (currentObjective < QUEST_OBJECTIVES_COUNT)
        {
            if (q_status.CreatureOrGOCount[currentObjective] != 0 && quest->RequiredNpcOrGoCount[currentObjective])
                hasProgression = true;
        }
        else if (currentObjective < QUEST_OBJECTIVES_COUNT + QUEST_ITEM_OBJECTIVES_COUNT)
        {
            if (q_status.ItemCount[currentObjective - QUEST_OBJECTIVES_COUNT] != 0 &&
                quest->RequiredItemCount[currentObjective - QUEST_OBJECTIVES_COUNT])
                hasProgression = true;
        }
        if (!hasProgression)
        {
            // we has reach the poi for more than 5 mins but no progession
            // may not be able to complete this quest, marked as abandoned
            /// @TODO: It may be better to make lowPriorityQuest a global set shared by all bots (or saved in db)
            if (botAI->selfbotCycle.enabled && IsSelfBot(bot))
                DeferSelfbotQuest(botAI, questId);
            else
            {
                botAI->lowPriorityQuest.insert(questId);
                botAI->rpgStatistic.questAbandoned++;
                LOG_DEBUG("playerbots", "[New RPG] {} marked as abandoned quest {}", bot->GetName(), questId);
            }
            botAI->rpgInfo.ChangeToIdle();
            return true;
        }
        // clear and select another poi later
        data.lastReachPOI = 0;
        data.pos = WorldPosition();
        data.objectiveIdx = 0;
        return true;
    }

    // At the POI: keep the bot actively placed but avoid large
    // random 20yd hops that look like pacing back and forth. A small
    // ~8yd wander reads as the bot looking around while grind/loot
    // strategies do their work.
    return !(botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne") &&
        MoveRandomNear(8.0f);
}

bool NewRpgDoQuestAction::DoCompletedQuest(NewRpgInfo::DoQuest& data)
{
    uint32 questId = data.questId;
    Quest const* quest = data.quest;

    if (data.objectiveIdx != -1)
    {
        // if quest is completed, back to poi with -1 idx to reward
        BroadcastHelper::BroadcastQuestUpdateComplete(botAI, bot, quest);
        botAI->rpgStatistic.questCompleted++;
        std::vector<POIInfo> poiInfo;
        if (!GetQuestPOIPosAndObjectiveIdx(questId, poiInfo, true))
        {
            // can't find a poi pos to reward, stop doing quest for now
            botAI->rpgInfo.ChangeToIdle();
            return false;
        }
        assert(poiInfo.size() > 0);
        // now we get the place to get rewarded
        float dx = poiInfo[0].pos.x, dy = poiInfo[0].pos.y;
        // z = MAX_HEIGHT as we do not know accurate z
        float dz = std::max(bot->GetMap()->GetHeight(dx, dy, MAX_HEIGHT), bot->GetMap()->GetWaterLevel(dx, dy));

        // double check for GetQuestPOIPosAndObjectiveIdx
        if (dz == INVALID_HEIGHT || dz == VMAP_INVALID_HEIGHT_VALUE)
            return false;

        WorldPosition pos(bot->GetMapId(), dx, dy, dz);
        data.lastReachPOI = 0;
        data.pos = pos;
        data.objectiveIdx = -1;
    }

    if (data.pos == WorldPosition())
        return false;

    if (bot->GetDistance(data.pos) > 10.0f && !data.lastReachPOI)
    {
        if (botAI->selfbotCycle.enabled && IsSelfBot(bot) &&
            (bot->GetName() == "Brumecorne" || CompanionLearningRoute::Enabled()))
        {
            char const* routeStatus = nullptr;
            return MoveFarTo(data.pos, false, &routeStatus);
        }
        if (MoveFarTo(data.pos))
            return true;
        return MoveRandomNear(10.0f);
    }

    // Now we are near the qoi of reward
    // the quest should be rewarded by SearchQuestGiverAndAcceptOrReward
    if (!data.lastReachPOI)
    {
        data.lastReachPOI = getMSTime();
        return true;
    }
    // stayed at this POI for more than 5 minutes
    if (GetMSTimeDiffToNow(data.lastReachPOI) >= poiStayTime)
    {
        // e.g. Can not reward quest to gameobjects
        /// @TODO: It may be better to make lowPriorityQuest a global set shared by all bots (or saved in db)
        if (botAI->selfbotCycle.enabled && IsSelfBot(bot))
            DeferSelfbotQuest(botAI, questId);
        else
        {
            botAI->lowPriorityQuest.insert(questId);
            botAI->rpgStatistic.questAbandoned++;
            LOG_DEBUG("playerbots", "[New RPG] {} marked as abandoned quest {}", bot->GetName(), questId);
        }
        botAI->rpgInfo.ChangeToIdle();
        return true;
    }
    return false;
}

bool NewRpgTravelFlightAction::Execute(Event /*event*/)
{
    NewRpgInfo& info = botAI->rpgInfo;
    auto* dataPtr = std::get_if<NewRpgInfo::TravelFlight>(&info.data);
    if (!dataPtr)
        return false;

    auto& data = *dataPtr;
    if (bot->IsInFlight())
    {
        data.inFlight = true;
        ContinueCrossMapTaxi();
        return false;
    }

    if (bot->GetDistance(data.flightMasterPos) > INTERACTION_DISTANCE)
        return MoveFarTo(data.flightMasterPos);

    Creature* flightMaster = bot->FindNearestCreature(data.flightMasterEntry, INTERACTION_DISTANCE * 3);
    if (!flightMaster || !flightMaster->IsAlive())
    {
        info.ChangeToIdle();
        return true;
    }
    if (bot->GetDistance(flightMaster) > INTERACTION_DISTANCE)
        return MoveFarTo(flightMaster);

    std::vector<uint32> nodes = data.path;

    botAI->RemoveShapeshift();
    if (bot->IsMounted())
        bot->Dismount();

    bot->GetSession()->SendLearnNewTaxiNode(flightMaster);

    if (!bot->ActivateTaxiPathTo(nodes, flightMaster, 0))
    {
        LOG_DEBUG("playerbots", "[New RPG] {} active taxi path {} (from {} to {}) failed", bot->GetName(),
                  flightMaster->GetEntry(), nodes.empty() ? 0 : nodes.front(), nodes.empty() ? 0 : nodes.back());
        info.ChangeToIdle();
        return true;
    }
    return true;
}

void NewRpgTravelFlightAction::ContinueCrossMapTaxi()
{
    if (bot->IsBeingTeleported())
        return;

    if (!bot->movespline->Finalized())
        return;

    MotionMaster* mm = bot->GetMotionMaster();
    if (!mm || mm->GetCurrentMovementGeneratorType() != FLIGHT_MOTION_TYPE)
        return;

    // Check if we are at our destination.
    uint32 nextDest = bot->m_taxi.GetTaxiDestination();
    if (!nextDest)
        return;

    // Confirm next node needs different map.
    TaxiNodesEntry const* nextNode = sTaxiNodesStore.LookupEntry(nextDest);
    if (!nextNode || nextNode->map_id == bot->GetMapId())
        return;

    FlightPathMovementGenerator* flight = dynamic_cast<FlightPathMovementGenerator*>(mm->top());
    if (!flight)
        return;

    LOG_DEBUG("playerbots", "[New RPG] {} continuing taxi across map boundary (next node {} on map {})",
              bot->GetName(), nextDest, nextNode->map_id);

    flight->SetCurrentNodeAfterTeleport();

    if (flight->HasArrived())
        return;

    TaxiPathNodeEntry const* node = flight->GetPath()[flight->GetCurrentNode()];
    flight->SkipCurrentNode();

    bot->TeleportTo(nextNode->map_id, node->x, node->y, node->z, bot->GetOrientation(), TELE_TO_NOT_LEAVE_TAXI);
}
