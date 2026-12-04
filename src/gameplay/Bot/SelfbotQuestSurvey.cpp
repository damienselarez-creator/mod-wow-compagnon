#include "SelfbotQuestSurvey.h"
#include "CompanionElevatorRoute.h"
#include "CompanionLearningRoute.h"

#include "Chat.h"
#include "EventMap.h"
#include "MotionMaster.h"
#include "NewRpgBaseAction.h"
#include "Playerbots.h"
#include "QuestSurveyProgress.h"
#include "SelfbotProgressWatch.h"
#include "SelfbotQuestRetry.h"
#include "Timer.h"

#include <limits>
#include <tuple>

#include <set>
#include <unordered_map>

namespace
{
    enum SurveyEvent : uint32 { Decision = 1, NoProgress, TripLimit };

    uint64 Stamp(Player* player)
    {
        uint64 stamp = player->GetLevel();
        stamp = stamp * 1099511628211ULL + player->GetPhaseMask();
        stamp = stamp * 1099511628211ULL + player->GetRewardedQuestCount();
        for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            uint32 quest = player->GetQuestSlotQuestId(slot);
            if (quest && player->GetQuestStatus(quest) == QUEST_STATUS_COMPLETE)
                stamp = stamp * 1099511628211ULL + quest;
        }
        return stamp;
    }

    void Message(PlayerbotAI* ai, std::string const& text)
    {
        ai->selfbotCycle.objective = text;
        ChatHandler(ai->GetBot()->GetSession()).SendSysMessage(("[Exploration] " + text).c_str());
        LOG_INFO("playerbots", "[SelfbotQuestSurvey] {}: {}", ai->GetBot()->GetName(), text);
    }
}

namespace
{
    using AuditCell = std::tuple<uint32, int32, int32, int32>;

    AuditCell CellFor(uint32 map, float x, float y, float z)
    {
        return {map, int32(std::floor(x / 8.0f)), int32(std::floor(y / 8.0f)), int32(std::floor(z / 8.0f))};
    }

    struct TravelWatch
    {
        SelfbotAudit::ProgressWatch progress;
        AuditCell destination;
        std::set<AuditCell> visited;
        float bestDistance = std::numeric_limits<float>::max();
        char const* reason = "travel_requested";
        uint32 lastObservation = 0;
        uint32 quest = 0;
    };

    struct QuestWatch
    {
        SelfbotAudit::ProgressWatch progress;
        uint64 fingerprint = 0;
        uint32 quest = 0;
    };

    bool CanObserve(PlayerbotAI* ai)
    {
        Player* bot = ai->GetBot();
        return ai->selfbotCycle.enabled && IsSelfBot(bot) && bot->IsAlive() && !bot->IsInCombat() &&
            !bot->IsNonMeleeSpellCast(false) && !bot->IsInFlight() && !bot->IsBeingTeleported() &&
            !bot->GetLootGUID() && ai->CanMove();
    }
}

struct SelfbotQuestSurveyState
{
    TravelWatch travelWatch;
    CompanionElevatorRoute elevatorRoute;
    CompanionLearningRoute learningRoute;
    CompanionQuestDetour questDetour;
    QuestWatch questWatch;
    std::map<std::tuple<uint32, AuditCell>, uint32> incidents;
    uint32 map = 0, zone = 0, phaseMask = 0;
    std::vector<SelfbotSurvey::Node> nodes;
    EventMap events;
    bool ready = true, travelling = false, keepSector = false, timeout = false;
    std::pair<int32, int32> sector;
    SelfbotSurvey::Node target;
    float bestDistance = 0;
    std::unordered_map<uint32, SelfbotAudit::QuestRetry> questAttempts;
};

CompanionElevatorRoute* GetCompanionElevatorRoute(PlayerbotAI* ai, bool create)
{
    auto& runtime = ai->selfbotCycle.surveyRuntime;
    if (create && !runtime)
        runtime = std::make_shared<SelfbotQuestSurveyState>();
    return runtime ? &runtime->elevatorRoute : nullptr;
}

CompanionLearningRoute* GetCompanionLearningRoute(PlayerbotAI* ai, bool create)
{
    if (!CompanionLearningRoute::Enabled())
        return nullptr;
    auto& runtime = ai->selfbotCycle.surveyRuntime;
    if (create && !runtime)
        runtime = std::make_shared<SelfbotQuestSurveyState>();
    return runtime ? &runtime->learningRoute : nullptr;
}

CompanionQuestDetour* GetCompanionQuestDetour(PlayerbotAI* ai, bool create)
{
    if (!CompanionLearningRoute::Enabled())
        return nullptr;
    auto& runtime = ai->selfbotCycle.surveyRuntime;
    if (create && !runtime)
        runtime = std::make_shared<SelfbotQuestSurveyState>();
    return runtime ? &runtime->questDetour : nullptr;
}

namespace
{
    SelfbotAudit::QuestRetry& QuestAttempt(SelfbotQuestSurveyState& state, Player* bot, uint32 questId)
    {
        auto& attempts = state.questAttempts;
        if (attempts.size() >= MAX_QUEST_LOG_SIZE && !attempts.count(questId))
        {
            for (auto it = attempts.begin(); it != attempts.end();)
            {
                auto const status = bot->GetQuestStatus(it->first);
                if (status != QUEST_STATUS_INCOMPLETE && status != QUEST_STATUS_COMPLETE)
                    it = attempts.erase(it);
                else
                    ++it;
            }
        }
        return attempts[questId];
    }

    uint64 QuestRetryContext(Player* bot, uint32 questId)
    {
        uint64 context = GetSelfbotQuestFingerprint(bot, questId);
        auto mix = [&context](uint32 value) { context = (context ^ value) * 1099511628211ULL; };
        mix(bot->GetLevel());
        mix(bot->GetPhaseMask());
        mix(bot->GetFreeInventorySpace() > 0);
        if (auto const* quest = sObjectMgr->GetQuestTemplate(questId))
        {
            mix(quest->GetSrcItemId() ? bot->GetItemCount(quest->GetSrcItemId()) : 0);
            for (uint32 item : quest->ItemDrop)
                if (item)
                    mix(bot->GetItemCount(item));
        }
        return context;
    }

    class SurveyAction : public NewRpgBaseAction
    {
    public:
        explicit SurveyAction(PlayerbotAI* ai) : NewRpgBaseAction(ai, "selfbot quest survey") { }

        void Prepare()
        {
            auto& stored = botAI->selfbotCycle.surveyRuntime;
            if (stored && stored->map == bot->GetMapId() && stored->phaseMask == bot->GetPhaseMask() &&
                (stored->travelling || stored->zone == bot->GetZoneId()))
                return;
            auto prior = std::move(stored);
            stored = std::make_shared<SelfbotQuestSurveyState>();
            if (prior)
            {
                stored->questAttempts = std::move(prior->questAttempts);
                stored->travelWatch = std::move(prior->travelWatch);
                stored->elevatorRoute = std::move(prior->elevatorRoute);
                stored->learningRoute = std::move(prior->learningRoute);
                stored->questDetour = std::move(prior->questDetour);
                stored->questWatch = std::move(prior->questWatch);
                stored->incidents = std::move(prior->incidents);
            }
            auto& state = *stored;
            state.map = bot->GetMapId();
            state.zone = bot->GetZoneId();
            state.phaseMask = bot->GetPhaseMask();
            if (bot->GetMap()->IsDungeon() || bot->InBattleground())
                return;
            for (auto const& [spawn, data] : sObjectMgr->GetAllCreatureData())
            {
                if (data.mapid != state.map || !(data.phaseMask & state.phaseMask))
                    continue;
                auto const* proto = sObjectMgr->GetCreatureTemplate(data.id);
                if (!proto || !((data.npcflag ? data.npcflag : proto->npcflag) & UNIT_NPC_FLAG_QUESTGIVER))
                    continue;
                auto const starters = sObjectMgr->GetCreatureQuestRelationBounds(data.id);
                auto const enders = sObjectMgr->GetCreatureQuestInvolvedRelationBounds(data.id);
                if (starters.first == starters.second && enders.first == enders.second)
                    continue;
                auto const* faction = sFactionTemplateStore.LookupEntry(proto->faction);
                if (!faction || bot->GetFactionTemplateEntry()->IsHostileTo(*faction))
                    continue;
                if (bot->GetMap()->GetZoneId(state.phaseMask, data.posX, data.posY, data.posZ) != state.zone)
                    continue;
                state.nodes.push_back({uint64(spawn), data.id, data.posX, data.posY, data.posZ});
            }
            for (auto const& [spawn, data] : sObjectMgr->GetAllGOData())
            {
                if (data.mapid != state.map || !(data.phaseMask & state.phaseMask))
                    continue;
                auto const* proto = sObjectMgr->GetGameObjectTemplate(data.id);
                auto starters = sObjectMgr->GetGOQuestRelationBounds(data.id);
                auto enders = sObjectMgr->GetGOQuestInvolvedRelationBounds(data.id);
                if (!proto || (proto->type != GAMEOBJECT_TYPE_QUESTGIVER &&
                    starters.first == starters.second && enders.first == enders.second))
                    continue;
                if (bot->GetMap()->GetZoneId(state.phaseMask, data.posX, data.posY, data.posZ) != state.zone)
                    continue;
                state.nodes.push_back({(uint64(1) << 32) | spawn, data.id, data.posX, data.posY, data.posZ});
            }
        }

        bool Execute(Event) override
        {
            Prepare();
            auto& state = *botAI->selfbotCycle.surveyRuntime;
            auto& progress = botAI->selfbotCycle.surveyProgress;
            if (!state.ready)
                return true;
            state.ready = false;
            state.events.RescheduleEvent(Decision, Milliseconds(1000));
            if (state.timeout && state.travelling)
            {
                Finish(SelfbotSurvey::Outcome::Blocked, "Donneur inaccessible : reporte pour 30 minutes actives.");
                return true;
            }
            if (!state.travelling)
            {
                uint32 free = 0;
                for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
                    free += bot->GetQuestSlotQuestId(slot) == 0;
                std::vector<SelfbotSurvey::Node> candidates;
                for (auto const& node : state.nodes)
                    if (free || HasReward(node))
                        candidates.push_back(node);
                std::size_t selected = SelfbotSurvey::Select(candidates, progress, Stamp(bot),
                    bot->GetPositionX(), bot->GetPositionY(), state.keepSector, state.sector);
                if (selected == candidates.size())
                    return false;
                state.target = candidates[selected];
                auto const& node = state.target;
                state.sector = node.Sector();
                state.keepSector = true;
                state.travelling = true;
                state.timeout = false;
                state.bestDistance = bot->GetDistance(node.x, node.y, node.z);
                state.events.RescheduleEvent(NoProgress, Milliseconds(120000));
                state.events.RescheduleEvent(TripLimit, Milliseconds(600000));
                bot->GetMotionMaster()->Clear();
                bot->StopMoving();
                botAI->rpgInfo.ChangeToRest();
                Message(botAI, "Secteur " + std::to_string(state.sector.first) + "," +
                    std::to_string(state.sector.second) + " : visite du donneur " + std::to_string(node.entry));
            }
            auto const& node = state.target;
            WorldObject* object = node.key >> 32 ?
                static_cast<WorldObject*>(ObjectAccessor::GetSpawnedGameObjectByDBGUID(state.map, uint32(node.key))) :
                static_cast<WorldObject*>(ObjectAccessor::GetSpawnedCreatureByDBGUID(state.map, uint32(node.key)));
            if (object && object->IsInWorld() && object->GetPhaseMask() & bot->GetPhaseMask())
            {
                if (bot->CanInteractWithQuestGiver(object))
                {
                    uint32 before = QuestCount();
                    uint32 rewards = uint32(bot->GetRewardedQuestCount());
                    bool available = HasQuestToAcceptOrReward(object);
                    bool interacted = InteractWithNpcOrGameObjectForQuest(object->GetGUID());
                    if (!interacted)
                    {
                        Finish(SelfbotSurvey::Outcome::Blocked, "Interaction impossible : donneur reporte.");
                        return true;
                    }
                    bool changed = before != QuestCount() || rewards != bot->GetRewardedQuestCount();
                    Finish(changed ? SelfbotSurvey::Outcome::Visited :
                        (available ? SelfbotSurvey::Outcome::Blocked : SelfbotSurvey::Outcome::Empty),
                        changed ? "Donneur visite : journal de quetes mis a jour." :
                        (available ? "Interaction sans progression : donneur reporte." :
                                     "Donneur visite : aucune quete adaptee disponible."));
                    return true;
                }
                MoveWorldObjectTo(object->GetGUID());
            }
            else
                MoveFarTo(WorldPosition(state.map, node.x, node.y, node.z));
            float distance = object ? bot->GetDistance(object) : bot->GetDistance(node.x, node.y, node.z);
            if (distance + 10 < state.bestDistance)
            {
                state.bestDistance = distance;
                state.events.RescheduleEvent(NoProgress, Milliseconds(120000));
            }
            return true;
        }

    private:
        bool HasReward(SelfbotSurvey::Node const& node)
        {
            auto bounds = node.key >> 32 ? sObjectMgr->GetGOQuestInvolvedRelationBounds(node.entry) :
                sObjectMgr->GetCreatureQuestInvolvedRelationBounds(node.entry);
            for (auto it = bounds.first; it != bounds.second; ++it)
                if (bot->GetQuestStatus(it->second) == QUEST_STATUS_COMPLETE)
                    return true;
            return false;
        }

        uint32 QuestCount()
        {
            uint32 count = 0;
            for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
                count += bot->GetQuestSlotQuestId(slot) != 0;
            return count;
        }

        void Finish(SelfbotSurvey::Outcome outcome, std::string const& message)
        {
            auto& state = *botAI->selfbotCycle.surveyRuntime;
            auto const& node = state.target;
            botAI->selfbotCycle.surveyProgress.Mark(node.key, state.map, state.zone, Stamp(bot), outcome);
            state.travelling = false;
            state.timeout = false;
            state.events.CancelEvent(NoProgress);
            state.events.CancelEvent(TripLimit);
            bot->GetMotionMaster()->Clear();
            bot->StopMoving();
            botAI->rpgInfo.ChangeToIdle();
            botAI->selfbotCycle.decisionElapsed = 15000;
            botAI->selfbotCycle.stalled = 0;
            Message(botAI, message);
            SaveSelfbotCycle(botAI);
        }
    };
}

void ObserveSelfbotTravel(PlayerbotAI* ai, WorldPosition const& destination, char const* reason, bool exhausted)
{
    if (!CanObserve(ai))
        return;

    Player* bot = ai->GetBot();
    if (destination.GetMapId() != bot->GetMapId())
        return;

    auto& stored = ai->selfbotCycle.surveyRuntime;
    if (!stored)
        stored = std::make_shared<SelfbotQuestSurveyState>();
    auto& watch = stored->travelWatch;
    AuditCell const target = CellFor(destination.GetMapId(), destination.GetPositionX(),
        destination.GetPositionY(), destination.GetPositionZ());
    uint32 const quest = ai->rpgInfo.GetStatus() == RPG_DO_QUEST ? ai->selfbotCycle.activeQuest : 0;
    if (watch.destination != target || watch.quest != quest)
    {
        watch = {};
        watch.destination = target;
        watch.quest = quest;
    }

    uint32 const now = getMSTime();
    watch.lastObservation = now;
    if (reason)
        watch.reason = reason;

    float const distance = bot->GetExactDist(destination);
    bool const closing = distance + 8.0f < watch.bestDistance;
    if (closing)
    {
        watch.bestDistance = distance;
        watch.visited.clear();
    }
    AuditCell const here = CellFor(bot->GetMapId(), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
    bool const newCell = watch.visited.size() < 32 && watch.visited.insert(here).second;
    if (quest == CompanionQuestDetour::QuestId && bot->isMoving() && (closing || newCell))
        ai->selfbotCycle.stalled = 0;
    auto const event = watch.progress.Observe(now, closing || newCell, 45000, exhausted);
    if (event != SelfbotAudit::ProgressWatch::Event::Stalled)
        return;

    auto& incidents = stored->incidents;
    auto const key = std::make_tuple(quest, target);
    if (incidents.size() >= 64 && !incidents.count(key))
        incidents.erase(incidents.begin());
    uint32 const count = ++incidents[key];
    LOG_INFO("playerbots.companion",
        "[SelfbotAudit] travel.stall bot={} quest={} map={} active_ms={} repeats={} reason={} moving={} "
        "at=({},{},{}) dest=({},{},{}) distance={}",
        bot->GetName(), quest, bot->GetMapId(), watch.progress.Elapsed(), count, watch.reason, bot->isMoving(),
        bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), destination.GetPositionX(),
        destination.GetPositionY(), destination.GetPositionZ(), distance);
}

uint64 GetSelfbotQuestFingerprint(Player* bot, uint32 questId)
{
    auto const& quests = bot->getQuestStatusMap();
    auto const it = quests.find(questId);
    if (it == quests.end())
        return questId;

    uint64 fingerprint = uint64(questId) * 31 + it->second.Status;
    for (uint32 count : it->second.CreatureOrGOCount)
        fingerprint = fingerprint * 31 + count;
    for (uint32 count : it->second.ItemCount)
        fingerprint = fingerprint * 31 + count;
    return fingerprint;
}

void ObserveSelfbotQuestProgress(PlayerbotAI* ai, uint32 quest, uint64 fingerprint, bool turningIn)
{
    if (!CanObserve(ai))
        return;

    auto& stored = ai->selfbotCycle.surveyRuntime;
    if (!stored)
        stored = std::make_shared<SelfbotQuestSurveyState>();
    Player* bot = ai->GetBot();
    if (bot->GetName() == "Brumecorne" && QuestAttempt(*stored, bot, quest).Observe(fingerprint))
        LOG_INFO("playerbots.companion", "[BrumecorneAudit] quest.progress id={} fingerprint={}", quest, fingerprint);

    auto& watch = stored->questWatch;
    if (watch.quest != quest)
    {
        watch = {};
        watch.quest = quest;
    }

    uint32 const now = getMSTime();
    bool const travelling = stored->travelWatch.quest == quest &&
        now - stored->travelWatch.lastObservation < 5000;
    bool const changed = watch.fingerprint != fingerprint;
    watch.fingerprint = fingerprint;
    auto const event = watch.progress.Observe(now, changed || travelling, 90000);
    if (event == SelfbotAudit::ProgressWatch::Event::Stalled)
    {
        LOG_INFO("playerbots.companion",
            "[SelfbotAudit] quest.stall bot={} id={} stage={} active_ms={} map={} at=({},{},{}) fingerprint={}",
            bot->GetName(), quest, turningIn ? "turn_in" : "objective", watch.progress.Elapsed(), bot->GetMapId(),
            bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), fingerprint);
    }
}

void DeferSelfbotQuest(PlayerbotAI* ai, uint32 questId)
{
    auto& cycle = ai->selfbotCycle;
    if (!cycle.surveyRuntime)
        cycle.surveyRuntime = std::make_shared<SelfbotQuestSurveyState>();
    auto& state = *cycle.surveyRuntime;
    Player* bot = ai->GetBot();
    bool const focused = bot->GetName() == "Brumecorne";
    auto& attempt = QuestAttempt(state, bot, questId);
    uint32 const delay = attempt.Defer(QuestRetryContext(bot, questId), cycle.surveyProgress.clock);
    state.questWatch = {};
    if (focused && cycle.activeQuest == questId)
    {
        cycle.activeQuest = 0;
        SaveSelfbotCycle(ai);
    }
    LOG_INFO("playerbots.companion", "{} quest.defer id={} retrySeconds={} failures={} state={} bot={}",
        focused ? "[BrumecorneAudit]" : "[SelfbotAudit]", questId, delay, attempt.Failures(),
        attempt.IsWaitingForChange() ? "awaiting_change" : "cooldown", bot->GetName());
}

bool IsSelfbotQuestDeferred(PlayerbotAI* ai, uint32 questId)
{
    auto& cycle = ai->selfbotCycle;
    if (!cycle.surveyRuntime)
        return false;
    Player* bot = ai->GetBot();
    auto& attempts = cycle.surveyRuntime->questAttempts;
    auto const attempt = attempts.find(questId);
    if (attempt == attempts.end() || !attempt->second.Failures())
        return false;
    if (attempt->second.Reconsider(QuestRetryContext(bot, questId)))
    {
        LOG_INFO("playerbots.companion", "{} quest.reconsider id={} reason=state_changed bot={}",
            bot->GetName() == "Brumecorne" ? "[BrumecorneAudit]" : "[SelfbotAudit]", questId, bot->GetName());
        return false;
    }
    return attempt->second.IsDeferred(cycle.surveyProgress.clock);
}

void CarrySelfbotQuestRetries(PlayerbotAI* ai, SelfbotQuestSurveyState* previous)
{
    if (!previous || previous->questAttempts.empty())
        return;
    auto& stored = ai->selfbotCycle.surveyRuntime;
    if (!stored)
        stored = std::make_shared<SelfbotQuestSurveyState>();
    stored->questAttempts = std::move(previous->questAttempts);
}

void UpdateSelfbotQuestSurvey(PlayerbotAI* ai, uint32 elapsed)
{
    auto& cycle = ai->selfbotCycle;
    if (cycle.phase == 1 || !ai->GetBot()->IsAlive() || ai->GetBot()->IsInCombat() ||
        ai->GetBot()->IsNonMeleeSpellCast(false) || ai->GetBot()->IsInFlight())
        return;
    cycle.surveyProgress.clock += elapsed;
    auto& stored = cycle.surveyRuntime;
    if (!stored)
        return;
    if (stored->travelling && ai->rpgInfo.GetStatus() != RPG_REST)
    {
        stored->travelling = false;
        stored->events.CancelEvent(NoProgress);
        stored->events.CancelEvent(TripLimit);
    }
    stored->events.Update(elapsed);
    while (uint32 event = stored->events.ExecuteEvent())
        if (event == Decision)
            stored->ready = true;
        else if (stored->travelling)
        {
            stored->timeout = true;
            stored->ready = true;
        }
}

bool ExecuteSelfbotQuestSurvey(PlayerbotAI* ai)
{
    return SurveyAction(ai).Execute(Event());
}

bool ContinueSelfbotQuestSurvey(PlayerbotAI* ai)
{
    return ai->selfbotCycle.surveyRuntime && ai->selfbotCycle.surveyRuntime->travelling &&
        ai->rpgInfo.GetStatus() == RPG_REST && ExecuteSelfbotQuestSurvey(ai);
}

std::string SelfbotQuestSurveyStatus(PlayerbotAI* ai)
{
    SurveyAction(ai).Prepare();
    auto const& state = *ai->selfbotCycle.surveyRuntime;
    auto const& progress = ai->selfbotCycle.surveyProgress;
    std::map<std::pair<int32, int32>, uint32> sectors;
    uint32 pending = 0, visited = 0, blocked = 0;
    uint64 stamp = Stamp(ai->GetBot());
    for (auto const& node : state.nodes)
    {
        uint32& outstanding = sectors[node.Sector()];
        if (progress.Pending(node.key, stamp))
        {
            ++pending;
            ++outstanding;
        }
        else if (progress.visits.at(node.key).outcome == SelfbotSurvey::Outcome::Blocked)
        {
            ++blocked;
            ++outstanding;
        }
        else
            ++visited;
    }
    uint32 complete = 0;
    for (auto const& pair : sectors)
        complete += pair.second == 0;
    return "Zone " + std::to_string(state.zone) + ": secteurs verifies " + std::to_string(complete) + "/" +
        std::to_string(sectors.size()) + "; donneurs visites " + std::to_string(visited) +
        ", a visiter " + std::to_string(pending) + ", inaccessibles/reportes " + std::to_string(blocked);
}

void ResetSelfbotQuestSurvey(PlayerbotAI* ai)
{
    ai->selfbotCycle.surveyProgress.Reset(ai->GetBot()->GetMapId(), ai->GetBot()->GetZoneId());
    ai->selfbotCycle.surveyRuntime.reset();
    ai->GetBot()->GetMotionMaster()->Clear();
    ai->GetBot()->StopMoving();
    ai->rpgInfo.ChangeToIdle();
    SaveSelfbotCycle(ai);
}
