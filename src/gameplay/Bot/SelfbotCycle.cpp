#include "SelfbotCycle.h"
#include "SelfbotProfessions.h"
#include "SelfbotQuestSurvey.h"

#include "Chat.h"
#include "MotionMaster.h"
#include "NewRpgBaseAction.h"
#include "Playerbots.h"
#include "PlayerbotSpellRepository.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#endif

namespace
{
    char const* PhaseName(uint32 phase)
    {
        static char const* names[] = {"quetes", "metiers", "reputations (quetes)"};
        return names[phase % 3];
    }

    std::filesystem::path StatePath(Player* player)
    {
        return std::filesystem::path("selfbot-cycle") / (std::to_string(player->GetGUID().GetRawValue()) + ".txt");
    }

    void Notify(PlayerbotAI* ai, std::string const& message)
    {
        ChatHandler(ai->GetBot()->GetSession()).SendSysMessage(("[Cycle] " + message).c_str());
        LOG_INFO("playerbots", "[SelfbotCycle] {}: {}", ai->GetBot()->GetName(), message);
    }

    bool Load(Player* player, SelfbotCycle& state)
    {
        std::ifstream input(StatePath(player));
        if (!input)
            return false;
        return state.Read(input);
    }

    bool UsesQuestProgression(Player const* player)
    {
        return player->GetName() == "Brumecorne";
    }

    void Configure(PlayerbotAI* ai)
    {
        if (UsesQuestProgression(ai->GetBot()))
            ai->selfbotCycle.phase = 0;
        ai->ChangeStrategy("-follow,-stay,-passive,-rpg,-travel,-maintenance,-move random,+new rpg,+grind,+loot,+gather",
                           BOT_STATE_NON_COMBAT);
        ai->ChangeStrategy("-passive", BOT_STATE_COMBAT);
        if (ai->selfbotCycle.phase == 1)
            ai->ChangeStrategy("-grind", BOT_STATE_NON_COMBAT);
        ai->rpgInfo.ChangeToIdle();
        if (ai->selfbotCycle.phase == 1)
            ai->rpgInfo.ChangeToRest();
        ai->selfbotCycle.configured = true;
    }

    bool HasReputationReward(Quest const* quest)
    {
        for (uint32 i = 0; i < QUEST_REPUTATIONS_COUNT; ++i)
            if (quest->RewardFactionId[i] &&
                (quest->RewardFactionValueId[i] > 0 || quest->RewardFactionValueIdOverride[i] > 0))
                return true;
        return false;
    }

    class CycleAction : public NewRpgBaseAction
    {
    public:
        explicit CycleAction(PlayerbotAI* ai) : NewRpgBaseAction(ai, "selfbot cycle") { }

        bool Execute(Event) override
        {
            SelfbotCycle& state = botAI->selfbotCycle;
            if (!bot->IsAlive() || bot->IsInCombat() || bot->IsNonMeleeSpellCast(false) || bot->IsInFlight())
                return false;

            if (state.phase == 1)
                return ExecuteSelfbotProfessions(botAI);

            bool const progression = UsesQuestProgression(bot);
            if (progression && state.activeQuest && botAI->rpgInfo.GetStatus() != RPG_DO_QUEST)
            {
                auto const* quest = sObjectMgr->GetQuestTemplate(state.activeQuest);
                auto const status = bot->GetQuestStatus(state.activeQuest);
                if (quest && (status == QUEST_STATUS_INCOMPLETE || status == QUEST_STATUS_COMPLETE))
                {
                    uint32 const id = state.activeQuest;
                    uint64 const fingerprint = GetSelfbotQuestFingerprint(bot, id);
                    if (state.progress != fingerprint)
                    {
                        state.progress = fingerprint;
                        state.stalled = 0;
                    }
                    if (state.stalled >= 600000)
                        DeferSelfbotQuest(botAI, id);
                    else
                    {
                        botAI->rpgInfo.ChangeToDoQuest(id, quest);
                        return true;
                    }
                }
                else
                {
                    LOG_INFO("playerbots.companion", "[BrumecorneAudit] quest.end id={} rewarded={}",
                        state.activeQuest, bot->GetQuestRewardStatus(state.activeQuest));
                    state.activeQuest = 0;
                    SaveSelfbotCycle(botAI);
                }
            }

            if (botAI->rpgInfo.GetStatus() == RPG_DO_QUEST)
            {
                auto* questData = std::get_if<NewRpgInfo::DoQuest>(&botAI->rpgInfo.data);
                if (!questData)
                    return false;
                uint32 id = questData->questId;
                uint64 const fingerprint = GetSelfbotQuestFingerprint(bot, id);
                ObserveSelfbotQuestProgress(botAI, id, fingerprint, bot->GetQuestStatus(id) == QUEST_STATUS_COMPLETE);
                if (fingerprint != state.progress)
                {
                    state.progress = fingerprint;
                    state.stalled = 0;
                }
                if (state.stalled < 600000)
                    return false;
                DeferSelfbotQuest(botAI, id);
                Notify(botAI, "Quete sans progression depuis 10 minutes : autre objectif, sans abandon.");
                botAI->rpgInfo.ChangeToIdle();
            }

            if (ContinueSelfbotQuestSurvey(botAI))
            {
                state.stalled = 0;
                return true;
            }

            bool trainingComplete = false;
            if (!progression || state.trainedLevel < bot->GetLevel())
            {
                if (ExecuteSelfbotTraining(botAI, &trainingComplete))
                {
                    state.stalled = 0;
                    return true;
                }
                if (progression && trainingComplete)
                {
                    state.trainedLevel = bot->GetLevel();
                    LOG_INFO("playerbots.companion", "[BrumecorneAudit] training.circuit_complete level={}",
                        state.trainedLevel);
                    SaveSelfbotCycle(botAI);
                }
            }

            if (state.decisionElapsed < 15000)
                return false;
            state.decisionElapsed = 0;
            uint32 selected = 0;
            int32 bestScore = -100000;
            float bestDistance = 1500.0f;
            int32 bestLevel = 0;
            for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
            {
                uint32 id = bot->GetQuestSlotQuestId(slot);
                Quest const* quest = sObjectMgr->GetQuestTemplate(id);
                bool const complete = bot->GetQuestStatus(id) == QUEST_STATUS_COMPLETE;
                if (!quest || (!complete && !IsQuestCapableDoing(quest)) || IsSelfbotQuestDeferred(botAI, id))
                    continue;
                if (state.phase == 2 && !HasReputationReward(quest))
                    continue;
                std::vector<POIInfo> points;
                if (!GetQuestPOIPosAndObjectiveIdx(id, points, true))
                    continue;
                int32 score = (bot->GetQuestStatus(id) == QUEST_STATUS_COMPLETE ? 10000 : 0) -
                              std::abs(int32(bot->GetLevel()) - bot->GetQuestLevel(quest));
                float nearest = bot->GetDistance2d(points.front().pos.x, points.front().pos.y);
                for (auto const& point : points)
                    nearest = std::min(nearest, bot->GetDistance2d(point.pos.x, point.pos.y));
                if (bot->GetName() == "Brumecorne")
                    LOG_INFO("playerbots.companion", "[BrumecorneAudit] quest.candidate id={} score={} distance={}",
                        id, score, nearest);
                // Prefer a nearby accepted quest within the same completion category.
                bool const selectedComplete = selected && bot->GetQuestStatus(selected) == QUEST_STATUS_COMPLETE;
                int32 const level = bot->GetQuestLevel(quest);
                bool const preferred = progression ?
                    level < bestLevel || (level == bestLevel && (nearest < bestDistance ||
                        (nearest == bestDistance && id < selected))) :
                    (complete && !selectedComplete) || (complete == selectedComplete &&
                        (nearest < bestDistance || (nearest == bestDistance && score > bestScore)));
                if (!selected || preferred)
                {
                    bestScore = score;
                    bestDistance = nearest;
                    bestLevel = level;
                    selected = id;
                }
            }
            if (selected)
            {
                botAI->rpgInfo.ChangeToDoQuest(selected, sObjectMgr->GetQuestTemplate(selected));
                state.stalled = 0;
                state.progress = 0;
                if (progression)
                {
                    state.activeQuest = selected;
                    SaveSelfbotCycle(botAI);
                }
                if (bot->GetName() == "Brumecorne")
                    LOG_INFO("playerbots.companion",
                        "[BrumecorneAudit] quest.select id={} level={} distance={} phase={}",
                        selected, bestLevel, bestDistance, state.phase);
                state.objective = "Quete " + std::to_string(selected);
                Notify(botAI, state.objective + " / " + PhaseName(state.phase));
                return true;
            }
            if (ExecuteSelfbotQuestSurvey(botAI))
            {
                state.stalled = 0;
                return true;
            }
            state.objective = SelfbotQuestSurveyStatus(botAI);
            if (state.stalled >= 300000)
            {
                Notify(botAI, "Parcours sans nouvel objectif accessible; plage suivante. " + state.objective);
                state.remaining = 0;
                return true;
            }
            return false;
        }

    };
}

void SaveSelfbotCycle(PlayerbotAI* ai)
{
    auto& state = ai->selfbotCycle;
    if (!state.loaded)
        return;
    try
    {
        auto path = StatePath(ai->GetBot());
        std::filesystem::create_directories(path.parent_path());
        auto temporary = path;
        temporary += ".tmp";
        std::ofstream output(temporary, std::ios::trunc);
        state.Write(output);
        output.flush();
        if (!output)
            throw std::runtime_error("ecriture impossible");
        output.close();
#ifdef _WIN32
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("remplacement impossible");
#else
        std::filesystem::rename(temporary, path);
#endif
    }
    catch (std::exception const& error)
    {
        Notify(ai, std::string("Sauvegarde du cycle impossible : ") + error.what());
    }
}

void ResumeSelfbotCycle(PlayerbotAI* ai)
{
    if (IsSelfBot(ai->GetBot()) && Load(ai->GetBot(), ai->selfbotCycle) && ai->selfbotCycle.enabled)
    {
        Configure(ai);
        Notify(ai, std::string("Reprise : ") + PhaseName(ai->selfbotCycle.phase));
    }
}

void UpdateSelfbotCycle(PlayerbotAI* ai, uint32 elapsed)
{
    auto& state = ai->selfbotCycle;
    if (!state.enabled || !IsSelfBot(ai->GetBot()))
        return;
    if (!state.configured)
        Configure(ai);
    Player* bot = ai->GetBot();
    bool safe = bot->IsAlive() && !bot->IsInCombat() && !bot->IsNonMeleeSpellCast(false) && !bot->IsInFlight();
    state.decisionElapsed = std::min<uint32>(15000, state.decisionElapsed + elapsed);
    if (safe)
        state.stalled = std::min<uint32>(600000, state.stalled + elapsed);
    bool const progression = UsesQuestProgression(bot);
    if (progression && state.observedLevel != bot->GetLevel())
    {
        state.observedLevel = bot->GetLevel();
        if (state.trainedLevel < state.observedLevel)
            LOG_INFO("playerbots.companion", "[BrumecorneAudit] training.pending level={} after_quest={}",
                state.observedLevel, state.activeQuest);
    }
    bool const phaseBoundary = !progression && safe && ai->rpgInfo.GetStatus() != RPG_DO_QUEST &&
        !IsSelfbotVisitingTrainer(ai);
    auto previousSurvey = phaseBoundary && elapsed >= state.remaining ? state.surveyRuntime : nullptr;
    if (!progression && state.Tick(elapsed, phaseBoundary))
    {
        CarrySelfbotQuestRetries(ai, previousSurvey.get());
        bot->StopMoving();
        Configure(ai);
        ai->lowPriorityQuest.clear();
        state.objective = "Selection du prochain objectif";
        state.decisionElapsed = 15000;
        Notify(ai, std::string("Nouvelle plage : ") + PhaseName(state.phase));
        SaveSelfbotCycle(ai);
    }
    UpdateSelfbotProfessions(ai, elapsed);
    UpdateSelfbotQuestSurvey(ai, elapsed);
    state.saveElapsed += elapsed;
    if (state.saveElapsed >= 60000)
    {
        state.saveElapsed = 0;
        SaveSelfbotCycle(ai);
    }
}

bool ExecuteSelfbotCycle(PlayerbotAI* ai)
{
    return CycleAction(ai).Execute(Event());
}

bool HandleSelfbotCycleCommand(ChatHandler* handler, char const* args)
{
    Player* player = handler->GetPlayer();
    if (!player)
        return false;
    auto* session = player->GetSession();
    if (!SelfbotManualSessionAllowed(session->IsHeadless(), !session->IsSocketClosed(), session->IsLoggingOut()))
    {
        handler->SendSysMessage("[Cycle] Une connexion manuelle active est obligatoire.");
        return true;
    }
    std::istringstream input(args ? args : "");
    std::string command;
    std::string hours;
    input >> command >> hours;
    PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
    if (IsCompanionFarmObserver(ai))
    {
        handler->SendSysMessage("[Farming] Test actif : .playerbots farm status | stop");
        return true;
    }
    if (command == "status" || command.empty())
    {
        SelfbotCycle state;
        bool found = ai ? ai->selfbotCycle.loaded : Load(player, state);
        if (ai)
            state = ai->selfbotCycle;
        if (!found || !state.enabled)
            handler->SendSysMessage("[Cycle] Inactif. .playerbots cycle start 2 (ou 4)");
        else
        {
            std::string message = std::string("[Cycle] ") + (ai ? "Actif : " : "Pause : ") +
                PhaseName(state.phase) + ", reste " + std::to_string((state.remaining + 59999) / 60000) +
                " min. " + state.objective;
            handler->SendSysMessage(message.c_str());
        }
        return true;
    }
    if (ai && !IsSelfBot(ai->GetBot()))
    {
        handler->SendSysMessage("[Cycle] Commande reservee au personnage que vous jouez.");
        return true;
    }
    if (command == "survey")
    {
        if (!ai || !ai->selfbotCycle.enabled)
        {
            handler->SendSysMessage("[Exploration] Activez votre cycle pour consulter le parcours de la zone.");
            return true;
        }
        if (hours == "reset")
        {
            if (player->IsInCombat() || player->IsInFlight())
            {
                handler->SendSysMessage("[Exploration] Reinitialisez le parcours hors combat et hors vol.");
                return true;
            }
            ResetSelfbotQuestSurvey(ai);
        }
        handler->SendSysMessage(("[Exploration] " + SelfbotQuestSurveyStatus(ai)).c_str());
        return true;
    }
    if (command == "pause" || command == "stop")
    {
        if (!ai)
        {
            if (command == "stop")
            {
                std::error_code error;
                std::filesystem::remove(StatePath(player), error);
                if (error)
                {
                    handler->SendSysMessage("[Cycle] Impossible de supprimer le programme sauvegarde.");
                    return true;
                }
            }
        }
        else
        {
            if (command == "stop")
                ai->selfbotCycle.enabled = false;
            delete ai;
        }
        player->InterruptNonMeleeSpells(false);
        player->AttackStop();
        player->GetMotionMaster()->Clear();
        player->StopMoving();
        handler->SendSysMessage("[Cycle] Controle manuel retabli.");
        return true;
    }
    if (command == "professions" && ai && ai->selfbotCycle.enabled)
    {
        uint32 first = 0, second = 0;
        std::istringstream selection(args);
        selection >> command >> first >> second;
        if (!IsSelfbotPrimaryProfession(first) ||
            (second && (!IsSelfbotPrimaryProfession(second) || first == second)))
        {
            handler->SendSysMessage("[Cycle] professions <id metier> [id second metier]. Aucun metier oublie.");
            return true;
        }
        ai->selfbotCycle.profession1 = first;
        ai->selfbotCycle.profession2 = second;
        ai->selfbotCycle.trainedLevel = 0;
        ai->selfbotCycle.professions.reset();
        SaveSelfbotCycle(ai);
        handler->SendSysMessage("[Cycle] Metiers a apprendre enregistres; metiers existants conserves.");
        return true;
    }
    if (command == "next" && ai && ai->selfbotCycle.enabled)
    {
        if (UsesQuestProgression(player))
        {
            handler->SendSysMessage("[Cycle] Le prochain objectif depend des quetes et des lecons disponibles.");
            return true;
        }
        ai->selfbotCycle.remaining = 0;
        handler->SendSysMessage("[Cycle] Changement demande a la fin du combat/sort/trajet en vol.");
        return true;
    }
    if (command != "start" || (hours != "2" && hours != "4"))
    {
        handler->SendSysMessage("[Cycle] start 2|4, status, next, pause, stop. Reprise : .playerbots bot self");
        return true;
    }
    if (!sPlayerbotAIConfig.selfBotLevel ||
        (sPlayerbotAIConfig.selfBotLevel == 1 && player->GetSession()->GetSecurity() < SEC_GAMEMASTER))
    {
        handler->SendSysMessage("[Cycle] Le reglage SelfBotLevel n'autorise pas votre compte.");
        return true;
    }
    if (player->GetMap()->IsDungeon() || player->InBattleground() || player->IsInCombat())
    {
        handler->SendSysMessage("[Cycle] Demarrez le test en exterieur, hors combat.");
        return true;
    }
    if (!ai)
    {
        PlayerbotsMgr::instance().AddPlayerbotData(player, true);
        ai = GET_PLAYERBOT_AI(player);
        ai->SetMaster(player);
    }
    SelfbotCycle previous;
    if (ai->selfbotCycle.loaded)
        previous = ai->selfbotCycle;
    else
        Load(player, previous);
    ai->selfbotCycle = SelfbotCycle();
    ai->selfbotCycle.surveyProgress = previous.surveyProgress;
    ai->selfbotCycle.profession1 = previous.profession1;
    ai->selfbotCycle.profession2 = previous.profession2;
    ai->selfbotCycle.activeQuest = previous.activeQuest;
    ai->selfbotCycle.trainedLevel = previous.trainedLevel;
    ai->selfbotCycle.loaded = true;
    ai->selfbotCycle.enabled = true;
    ai->selfbotCycle.duration = hours == "2" ? 7200000 : 14400000;
    ai->selfbotCycle.remaining = ai->selfbotCycle.duration;
    Configure(ai);
    SaveSelfbotCycle(ai);
    Notify(ai, UsesQuestProgression(player) ? "Progression : quetes, maitre de classe, puis maitres de metier." :
        "Test demarre : quetes, metiers, reputations. Plages de " + hours + " h actives.");
    return true;
}
