/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#include "CompanionFarmObserver.h"
#include "CompanionFarming.h"
#include "CompanionProfessions.h"
#include "Chat.h"
#include "DBCStores.h"
#include "MotionMaster.h"
#include "ObjectMgr.h"
#include "Playerbots.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

#include <atomic>
#include <sstream>

namespace
{
    // A new session cannot accept a bank operation queued by an earlier observation.
    std::atomic<uint64_t> observerSerial{0};

    bool ManualConnection(Player* player)
    {
        auto* session = player ? player->GetSession() : nullptr;
        return session && SelfbotManualSessionAllowed(session->IsHeadless(), !session->IsSocketClosed(),
            session->IsLoggingOut());
    }

    bool SafeStart(Player* player)
    {
        return player && player->IsInWorld() && player->IsAlive() && !player->IsInCombat() &&
            !player->IsBeingTeleported() && !player->IsInFlight() && !player->IsFlying() && !player->IsFalling() &&
            !player->GetTransport() && !player->GetVehicle() && !player->GetTradeData() &&
            !player->IsNonMeleeSpellCast(false) && !player->InBattleground() && !player->GetMap()->IsDungeon();
    }

    void StopObserver(PlayerbotAI* ai)
    {
        auto assignment = GetCompanionFarmAssignment(ai);
        assignment.mode = CompanionFarm::Mode::Follow;
        assignment.status = "observer_stopped";
        SetCompanionFarmAssignment(ai, assignment);
        CancelCompanionFarmRuntime(ai);
        Player* player = ai->GetBot();
        delete ai;
        player->InterruptNonMeleeSpells(false);
        player->AttackStop();
        player->GetMotionMaster()->Clear();
        player->StopMoving();
    }

    char const* Activity(std::string const& status)
    {
        if (status == "recovering_before_work")
            return "Repos avant de reprendre le travail";
        if (status == "awaiting_profession_supply_budget")
            return "Projet conserve : argent insuffisant pour acheter les composants manquants";
        if (status == "scouting_local_territory")
            return "Recherche des composants dans mon secteur de travail";
        if (status == "travelling_for_required_resources")
            return "Trajet vers un autre secteur adapte aux composants necessaires";
        if (status == "local_resources_temporarily_unavailable")
            return "Ressources locales temporairement indisponibles : je reste dans mon secteur de travail";
        if (status == "movement_temporarily_blocked")
            return "Deplacement temporairement empeche";
        if (status == "route_retry_pending")
            return "Trajet en cours de verification avant une nouvelle tentative";
        if (status == "farm_position_changed")
            return "Position changee : reevaluation du projet depuis ici";
        if (status == "travelling_to_workshop")
            return "Trajet vers un atelier pour transformer ou fabriquer";
        if (status == "scouting_profession_region" || status == "profession_region_selected")
            return "Trajet vers la region choisie pour les composants du projet";
        if (status == "resource_route_unavailable")
            return "Trajet impraticable : choix d'une autre destination";
        if (status == "resource_unsafe_or_invisible")
            return "Destination dangereuse ou inaccessible : nouvelle piste";
        if (status == "craft_requested")
            return "Fabrication en cours";
        if (status == "craft_confirmed")
            return "Fabrication confirmee";
        if (status == "hunting_required_component" || status == "required_component_target_observed")
            return "Chasse ciblee pour les composants du projet";
        if (status == "resource_observed" || status == "gathering_observed_resource")
            return "Recolte d'une ressource reperee";
        if (status == "harvest_confirmed")
            return "Recolte confirmee";
        if (status == "resource_tracking_requested")
            return "Activation de la detection des ressources";
        if (status == "guild_transfer_requested")
            return "Rangement au coffre de guilde";
        if (status == "profession_material_purchase_confirmed")
            return "Achat de composants confirme";
        if (status == "resource_unreachable_or_timed_out")
            return "Ressource inaccessible : choix d'une autre piste";
        if (status == "craft_refused" || status == "craft_not_created")
            return "Fabrication non realisee : reevaluation du projet";
        if (status == "awaiting_safe_start")
            return "En attente d'une situation sure";
        if (status == "bags_full")
            return "Sacs pleins : rangement ou vente necessaire";
        if (status == "no_useful_profession_region")
            return "Aucune region ou recette adaptee accessible sur cette carte";
        if (status == "assignment_map_changed")
            return "Carte changee : arretez puis relancez le test ici";
        if (status == "gathering_deferred_or_forbidden")
            return "Travail suspendu par une consigne de metier";
        return "Recherche d'une ressource ou d'une etape de travail realisable";
    }

    void ShowStatus(ChatHandler* handler, PlayerbotAI* ai)
    {
        if (!IsCompanionFarmObserver(ai))
        {
            handler->SendSysMessage("[Farming] Inactif. .playerbots farm start");
            return;
        }
        auto assignment = GetCompanionFarmAssignment(ai);
        auto work = GetCompanionFarmWorkSnapshot(ai);
        auto plan = GetCompanionFarmProfessionPlan(ai);
        if (work.supplyShortfall)
            handler->SendSysMessage(("[Farming] Manque pour le prochain achat : " +
                std::to_string(work.supplyShortfall) + " pieces de cuivre, reserve comprise.").c_str());
        handler->SendSysMessage((std::string("[Farming] ") + Activity(assignment.status) + ".").c_str());
        if (!IsCompanionFarming(ai))
            handler->SendSysMessage("[Farming] Mission suspendue. Reprenez la main : .playerbots farm stop");
        auto locale = ai->GetBot()->GetSession()->GetSessionDbcLocale();
        if (auto const* region = sAreaTableStore.LookupEntry(work.region))
            handler->SendSysMessage((std::string("[Farming] Region visee : ") + region->area_name[locale]).c_str());
        if (auto const* recipe = sSpellMgr->GetSpellInfo(work.project))
        {
            std::string message = std::string("[Farming] Projet : ") + recipe->SpellName[locale] +
                ", fabrications restantes : " + std::to_string(work.batchRemaining) + "/10.";
            handler->SendSysMessage(message.c_str());
        }
        for (auto const& [item, quantity] : plan.missing)
            if (auto const* proto = sObjectMgr->GetItemTemplate(item))
            {
                std::string message = "[Farming] Manque : " + std::to_string(quantity) + " x " + proto->Name1;
                handler->SendSysMessage(message.c_str());
            }
        handler->SendSysMessage(work.trackingActive ? "[Farming] Detection des ressources active." :
            work.trackingKnown ? "[Farming] Detection connue, actuellement inactive." :
                "[Farming] Aucune detection selectionnee pour le moment.");
        handler->SendSysMessage(("[Farming] Objets recoltes confirmes : " + std::to_string(assignment.harvested) +
            ". Arret : .playerbots farm stop").c_str());
    }
}

bool IsCompanionFarmObserver(PlayerbotAI* ai)
{
    return ai && ai->farmObserver.active && ai->GetBot() && ai->GetMaster() == ai->GetBot() &&
        ManualConnection(ai->GetBot());
}

bool HandleCompanionFarmObserverCommand(ChatHandler* handler, char const* args)
{
    Player* player = handler->GetPlayer();
    if (!ManualConnection(player))
        return false;
    auto* ai = GET_PLAYERBOT_AI(player);
    std::istringstream input(args ? args : "");
    std::string command, extra;
    input >> command >> extra;
    if (!extra.empty() || (command != "start" && command != "stop" && command != "status" && !command.empty()))
    {
        handler->SendSysMessage("[Farming] .playerbots farm start | status | stop");
        return true;
    }
    if (command.empty() || command == "status")
    {
        ShowStatus(handler, ai);
        return true;
    }
    if (command == "stop")
    {
        if (IsCompanionFarmObserver(ai))
        {
            StopObserver(ai);
            handler->SendSysMessage("[Farming] Arrete. Vous avez repris la main.");
        }
        else
            handler->SendSysMessage("[Farming] Aucun test actif.");
        return true;
    }
    if (IsCompanionFarmObserver(ai))
    {
        ShowStatus(handler, ai);
        return true;
    }
    if (ai)
    {
        handler->SendSysMessage("[Farming] Desactivez d'abord le pilotage actuel : .playerbots bot self");
        return true;
    }
    if (sPlayerbotAIConfig.selfBotLevel < 1 ||
        (sPlayerbotAIConfig.selfBotLevel == 1 && player->GetSession()->GetSecurity() < SEC_GAMEMASTER))
    {
        handler->SendSysMessage("[Farming] Le reglage SelfBotLevel n'autorise pas votre compte.");
        return true;
    }
    if (!SafeStart(player))
    {
        handler->SendSysMessage("[Farming] Demarrez en exterieur, vivant, hors combat et hors vol.");
        return true;
    }
    uint64_t serial = observerSerial.fetch_add(1) + 1;
    if (serial >= UINT32_MAX)
        return false;
    bool taxiCheater = player->isTaxiCheater();
    PlayerbotsMgr::instance().AddPlayerbotData(player, true);
    ai = GET_PLAYERBOT_AI(player);
    if (!ai)
        return false;
    ai->SetMaster(player);
    ai->farmObserver.active = true;
    ai->farmObserver.taxiCheaterBefore = taxiCheater;
    player->SetTaxiCheater(taxiCheater);
    ai->farmObserver.assignment.revision = serial << 32;
    auto assignment = GetCompanionFarmAssignment(ai);
    assignment.mode = CompanionFarm::Mode::Working;
    assignment.status = "start_requested";
    if (!SetCompanionFarmAssignment(ai, assignment))
    {
        StopObserver(ai);
        return false;
    }
    // Keep the normal combat/rest engines; only the independent companion actor chooses work.
    ai->ChangeStrategy("+follow,-stay,-passive,-grind,-rpg,-new rpg,-travel,-move random,-maintenance",
        BOT_STATE_NON_COMBAT);
    ai->ChangeStrategy("-passive", BOT_STATE_COMBAT);
    handler->SendSysMessage("[Farming] Test demarre sur votre personnage. Inventaire et argent reels.");
    handler->SendSysMessage("[Farming] .playerbots farm status pour observer ; .playerbots farm stop pour arreter.");
    return true;
}
