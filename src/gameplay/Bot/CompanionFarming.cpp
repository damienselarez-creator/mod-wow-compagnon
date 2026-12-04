/*
 * WoW Compagnon, GNU GPL v2 or later. See the preserved component author notices.
 */
#include "CompanionFarming.h"
#include "AttackAction.h"
#include "Bag.h"
#include "CastCustomSpellAction.h"
#include "CellImpl.h"
#include "CompanionErrandPolicy.h"
#include "CompanionErrands.h"
#include "CompanionFarmProjectPolicy.h"
#include "CompanionFarmRegionPolicy.h"
#include "CompanionFarmTravelPolicy.h"
#include "CompanionGoals.h"
#include "CompanionGuildBank.h"
#include "CompanionLootSources.h"
#include "CompanionProfessions.h"
#include "DBCEnums.h"
#include "EventMap.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "LootAction.h"
#include "LootObjectStack.h"
#include "MotionMaster.h"
#include "NearestGameObjects.h"
#include "NewRpgBaseAction.h"
#include "NonCombatActions.h"
#include "pbc_companion_language.h"
#include "PlayerbotCooldowns.h"
#include "Playerbots.h"
#include "PlayerbotSpellRepository.h"
#include "World.h"
#include <algorithm>
#include <limits>
#include <map>
#include <set>

namespace
{
    enum FarmEvent : uint32 { Decision = 1, Retry, Progress, Expired, PlanDue, WorkReset, TrackingDue, BankDone };
    enum class SourceKind : uint8 { Deposit, Creature, Survey, Workshop, Bank, Vendor, InventoryVendor };
    struct FarmSource
    {
        SourceKind kind = SourceKind::Deposit;
        uint32 spawn = 0;
        uint32 loot = 0;
        uint32 skin = 0;
        float x = 0, y = 0, z = 0;
        uint32 skill = 0, required = 0, level = 0;
        uint32 zone = 0, tier = 0;
        uint32 entry = 0, creatureType = 0;
        bool hunt = false;
        uint64 Key() const { return (uint64(kind) << 32) | spawn; }
    };

    bool FarmOwner(PlayerbotAI* ai)
    {
        if (!IsCompanionInventoryManaged(ai))
            return false;
        if (IsCompanionFarmObserver(ai))
            return true;
        Player* master = ai->GetMaster();
        Player* bot = ai->GetBot();
        return master->GetSession() && bot->GetSession() &&
            !master->GetSession()->IsLoggingOut() &&
            master->GetSession()->GetAccountId() == bot->GetSession()->GetAccountId() &&
            master->GetGroup() && master->GetGroup() == bot->GetGroup();
    }

    bool FarmSafe(Player* bot)
    {
        return bot && bot->IsInWorld() && bot->IsAlive() && !bot->IsInCombat() &&
            !bot->IsBeingTeleported() && !bot->IsInFlight() && !bot->IsFlying() && !bot->IsFalling() &&
            !bot->GetTransport() && !bot->GetVehicle() && !bot->InBattleground() && !bot->GetMap()->IsDungeon();
    }

    uint32 GatherSkill(Player* bot, GameObjectTemplate const* object, uint32& required)
    {
        auto const* lock = object && object->type == GAMEOBJECT_TYPE_CHEST ?
            sLockStore.LookupEntry(object->GetLockId()) : nullptr;
        if (!lock)
            return 0;
        for (uint32 index = 0; index < 8; ++index)
            if (lock->Type[index] == LOCK_KEY_SKILL)
            {
                uint32 skill = SkillByLockType(LockType(lock->Index[index]));
                if ((skill == SKILL_MINING || skill == SKILL_HERBALISM) && bot->HasSkill(skill) &&
                    bot->GetSkillValue(skill) >= lock->Skill[index] && bot->HasSpell(skill == SKILL_MINING ? 2575 : 2366))
                {
                    required = lock->Skill[index];
                    return skill;
                }
            }
        return 0;
    }

    uint32 FindFarmTracker(Player* bot, uint32 skill, uint32 creatureType)
    {
        uint32 selected = 0;
        for (auto const& [id, known] : bot->GetSpellMap())
        {
            auto const* spell = sSpellMgr->GetSpellInfo(id);
            if (!spell || known->State == PLAYERSPELL_REMOVED || !known->Active || !bot->HasSpell(id))
                continue;
            for (auto const& effect : spell->GetEffects())
                if (CompanionFarm::TrackingMatches(skill, creatureType, effect.ApplyAuraName, effect.MiscValue))
                {
                    if (bot->HasAura(id))
                        return id;
                    if (!selected || id < selected)
                        selected = id;
                }
        }
        return selected;
    }

    uint32 CarriedCount(PlayerbotAI* ai)
    {
        uint32 count = 0;
        for (Item* item : ai->GetInventoryItems())
            count += item->GetCount();
        return count;
    }

    bool HasRoom(Player* bot)
    {
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
            if (!bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                return true;
        for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
            if (Bag* bag = bot->GetBagByPos(slot); bag && !bag->GetTemplate()->BagFamily && bag->GetFreeSlots())
                return true;
        return false;
    }
}

struct CompanionFarmingState
{
    EventMap events;
    bool ready = true;
    uint64 revision = UINT64_MAX;
    bool indexed = false, sitesDue = true, suppliesAllowed = false, territoryExhausted = false;
    bool awayForResources = false;
    bool recovering = false, wasInCombat = false;
    uint32 supplyShortfall = 0, supplyItem = 0;
    uint32 originZone = 0;
    float originX = 0, originY = 0;
    uint32 project = 0, reserve = 0, trackingSpell = 0, observedMoney = 0;
    uint32 batchRemaining = 0, completedBatches = 0;
    std::map<uint32, uint32> materialTargets;
    std::map<uint32, double> sourceCosts;
    bool selected = false;
    bool awaitingLoot = false;
    bool corpseLooted = false;
    bool skinning = false;
    bool planDue = true, trackingDue = true, awaitingCraft = false, bankPending = false;
    uint32 products = 0, actions = 0, secondary = 0;
    uint32 craftSpell = 0, craftOutput = 0, craftBefore = 0, craftSkill = 0, skillBefore = 0;
    uint32 lastRecipe = 0, lastSkill = 0, lastSkillBefore = 0, lastSkillAfter = 0;
    bool craftPrimary = false, craftIntermediate = false, bankCleanup = false;
    uint64 skills = 0;
    ObjectGuid defenseTarget;
    CompanionProfessionPlan plan;
    CompanionFarm::Region region;
    std::vector<CompanionFarm::Site> sites;
    std::set<uint64> visited;
    std::set<uint32> rejectedCrafts;
    std::vector<FarmSource> facilities;
    CompanionFarm::RouteProgress route;
    CompanionFarm::PositionSample position;
    uint32 before = 0;
    ObjectGuid target;
    FarmSource source;
    std::vector<FarmSource> sources;
    std::set<uint64> rejected;
    std::string notice;
};

bool IsCompanionFarming(PlayerbotAI* ai)
{
    return IsCompanionInventoryManaged(ai) &&
        GetCompanionFarmAssignment(ai).mode == CompanionFarm::Mode::Working;
}

bool IsCompanionReturningFromFarm(PlayerbotAI* ai)
{
    return IsCompanionInventoryManaged(ai) &&
        GetCompanionFarmAssignment(ai).mode == CompanionFarm::Mode::Returning;
}

namespace
{
    void ClearFarmTarget(PlayerbotAI* ai, CompanionFarmingState& state)
    {
        auto* context = ai->GetAiObjectContext();
        if (!state.target.IsEmpty())
        {
            if (context->GetValue<LootObject>("loot target")->Get().guid == state.target)
                context->GetValue<LootObject>("loot target")->Set(LootObject());
            context->GetValue<LootObjectStack*>("available loot")->Get()->Remove(state.target);
        }
        if (state.awaitingLoot && !ai->GetBot()->IsInCombat())
            ai->GetBot()->InterruptNonMeleeSpells(false);
        if (FarmSafe(ai->GetBot()))
        {
            ai->GetBot()->StopMoving();
            ai->GetBot()->GetMotionMaster()->Clear();
        }
        state.events.CancelEvent(Progress);
        state.events.CancelEvent(Expired);
        state.selected = state.awaitingLoot = state.corpseLooted = state.skinning = false;
        state.target.Clear();
    }
}

bool CompanionFarmAttackAllowed(PlayerbotAI* ai, Unit* target)
{
    if (!IsCompanionFarming(ai) || !target)
        return true;
    Player* bot = ai->GetBot();
    if (CompanionFarm::DefensiveAttack(target->IsHostileTo(bot), target->IsInCombatWith(bot),
        target->GetVictim() && target->GetVictim()->GetCharmerOrOwnerPlayerOrPlayerItself() == bot))
        return true;
    auto const& stored = CompanionFarmRuntime(ai);
    if (!stored || stored->revision != GetCompanionFarmAssignment(ai).revision || !stored->selected ||
        stored->source.kind != SourceKind::Creature || !stored->source.hunt ||
        stored->target != target->GetGUID() || !stored->project || !target->ToCreature() ||
        target->GetCharmerOrOwnerPlayerOrPlayerItself() || !bot->IsValidAttackTarget(target))
        return false;
    for (auto const& [item, amount] : stored->materialTargets)
        if (CompanionFarm::MissingMaterial(amount, bot->GetItemCount(item, false)) &&
            (CompanionLootSources::Has(CompanionLootSourceIndex::Kind::Creature, stored->source.loot, item) ||
                (stored->source.skill && bot->HasSkill(stored->source.skill) &&
                    bot->GetSkillValue(stored->source.skill) >= stored->source.required &&
                    CompanionLootSources::Has(CompanionLootSourceIndex::Kind::Skinning, stored->source.skin, item))))
            return true;
    return false;
}

bool CompanionFarmAreaAttackAllowed(PlayerbotAI* ai, Unit* center, float radius)
{
    if (!IsCompanionFarming(ai) || !center || radius <= 0.0f)
        return true;
    std::list<Unit*> enemies;
    Acore::AnyUnfriendlyUnitInObjectRangeCheck check(center, ai->GetBot(), radius + 10.0f);
    Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> search(center, enemies, check);
    Cell::VisitObjects(center, search, radius + 10.0f);
    for (Unit* enemy : enemies)
        if (enemy->IsAlive() && center->IsWithinDistInMap(enemy, radius + enemy->GetCombatReach()) &&
            !CompanionFarmAttackAllowed(ai, enemy))
            return false;
    return true;
}

void CancelCompanionFarmRuntime(PlayerbotAI* ai)
{
    if (!IsCompanionInventoryManaged(ai) || !ai->companionErrands)
        return;
    auto& stored = CompanionFarmRuntime(ai);
    if (!stored)
        return;
    if (stored->awaitingCraft && !ai->GetBot()->IsInCombat())
        ai->GetBot()->InterruptNonMeleeSpells(false);
    ClearFarmTarget(ai, *stored);
    stored.reset();
}

bool IsCompanionFarmLoot(PlayerbotAI* ai, ObjectGuid guid)
{
    if (!IsCompanionFarming(ai))
        return false;
    auto const& stored = CompanionFarmRuntime(ai);
    return stored && stored->revision == GetCompanionFarmAssignment(ai).revision &&
        stored->awaitingLoot && stored->target == guid;
}

bool FinishCompanionFarmLoot(PlayerbotAI* ai, ObjectGuid guid)
{
    if (!IsCompanionFarmLoot(ai, guid))
        return false;
    auto& state = *CompanionFarmRuntime(ai);
    uint32 count = CarriedCount(ai);
    ObserveCompanionFarming(ai, state.revision, count > state.before ? "harvest_confirmed" : "visit_finished",
        count > state.before ? 1 : 0);
    state.awaitingLoot = false;
    if (!state.skinning && state.source.kind == SourceKind::Creature && state.source.skin &&
        state.source.skill && ai->GetBot()->HasSkill(state.source.skill))
    {
        state.corpseLooted = true;
        state.events.RescheduleEvent(Progress, Milliseconds(5000));
        return true;
    }
    state.selected = false;
    state.target.Clear();
    state.rejected.insert(state.source.Key());
    state.events.CancelEvent(Progress);
    state.events.CancelEvent(Expired);
    state.notice.clear();
    state.planDue = true;
    return true;
}

namespace
{
    class FarmHuntAction : public AttackAction
    {
    public:
        explicit FarmHuntAction(PlayerbotAI* ai) : AttackAction(ai, "companion component hunt") { }
        bool Engage(Unit* target) { return Attack(target); }
    };

    class FarmingAction : public NewRpgBaseAction
    {
    public:
        explicit FarmingAction(PlayerbotAI* ai) : NewRpgBaseAction(ai, "independent companion farming"),
            state(*CompanionFarmRuntime(ai)), assignment(GetCompanionFarmAssignment(ai)) { }

        bool Execute(Event) override
        {
            if (!FarmSafe(bot) || bot->GetTradeData())
                return false;
            if (assignment.mode != CompanionFarm::Mode::Working || assignment.revision != state.revision ||
                assignment.status == "start_requested" || assignment.status == "awaiting_safe_start")
                return true;
            if (!state.ready)
                return true;
            state.ready = false;
            state.events.RescheduleEvent(Decision, Milliseconds(1000));
            if (bot->IsNonMeleeSpellCast(false) || !bot->GetLootGUID().IsEmpty() || state.bankPending)
                return true;
            if (state.awaitingCraft)
                return FinishCraft();
            if (!CompanionGoalAllowed(botAI, CompanionGoals::Domain::Gathering))
                return Wait("gathering_deferred_or_forbidden", "Je mets mon travail en pause, comme demande.",
                    "I am pausing my work as requested.");
            if (bot->GetMapId() != assignment.map)
                return Wait("assignment_map_changed", "Je dois choisir une nouvelle region de travail ici.",
                    "I need to choose a new working region on this map.");
            if (Recover())
                return true;
            if (PrepareCompanionInventory(botAI))
            {
                state.planDue = true;
                return true;
            }
            if (!state.indexed)
                Index();
            RefreshPlan();
            if (state.sitesDue)
                BuildSites();
            if (PrepareDestination())
                return true;
            if (EnsureTracking())
                return true;
            if (state.awaitingLoot)
                return true;
            if (state.source.kind == SourceKind::Survey)
            {
                if (bot->GetDistance(state.source.x, state.source.y, state.source.z) < 40.0f)
                {
                    state.visited.insert(CompanionFarm::SurveyCell(state.source.x, state.source.y));
                    ClearFarmTarget(botAI, state);
                    return true;
                }
                return Travel(state.awayForResources ? "travelling_for_required_resources" :
                    "scouting_local_territory");
            }
            if (state.source.kind == SourceKind::Workshop && botAI->CanCastSpell(state.craftSpell, bot))
                return CastWork();
            WorldObject* object = (state.source.kind == SourceKind::Creature ||
                state.source.kind == SourceKind::Vendor || state.source.kind == SourceKind::InventoryVendor) ?
                static_cast<WorldObject*>(state.target.IsEmpty() ?
                    ObjectAccessor::GetSpawnedCreatureByDBGUID(assignment.map, state.source.spawn) :
                    botAI->GetCreature(state.target)) :
                state.source.kind == SourceKind::Deposit ?
                static_cast<WorldObject*>(botAI->GetGameObject(state.target)) :
                static_cast<WorldObject*>(ObjectAccessor::GetSpawnedGameObjectByDBGUID(assignment.map,
                    state.source.spawn));
            float distance = object ? bot->GetDistance(object) :
                bot->GetDistance(state.source.x, state.source.y, state.source.z);
            if (!object || distance > 25.0f)
            {
                if (!object && distance < 15.0f)
                    return Reject("observed_resource_disappeared");
                return Travel(state.source.kind == SourceKind::Workshop ? "travelling_to_workshop" :
                    state.source.kind == SourceKind::Bank ? "travelling_to_guild_bank" :
                    state.source.kind == SourceKind::InventoryVendor ? "travelling_to_inventory_vendor" :
                    state.source.kind == SourceKind::Vendor ? "travelling_to_profession_supplier" :
                        "approaching_observed_resource");
            }
            bool workshop = state.source.kind == SourceKind::Workshop;
            if ((!workshop && (!bot->CanSeeOrDetect(object) || !bot->IsWithinLOSInMap(object))) || !Safe(object))
                return Reject("resource_unsafe_or_invisible");
            if (GameObject* go = object->ToGameObject(); go &&
                (!go->isSpawned() || (!workshop && go->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_NOT_SELECTABLE))))
                return Reject("resource_unavailable");
            if (Creature* creature = object->ToCreature(); creature && creature->IsAlive() &&
                state.source.kind == SourceKind::Creature)
            {
                if (!CanHunt(creature) || !CompanionFarmAttackAllowed(botAI, creature))
                    return Reject("component_hunt_no_longer_needed_or_safe");
                if (!FarmHuntAction(botAI).Engage(creature))
                    return Reject("native_component_attack_refused");
                state.defenseTarget = creature->GetGUID();
                ObserveCompanionFarming(botAI, state.revision, "hunting_required_component");
                return true;
            }
            if (distance > INTERACTION_DISTANCE - 2.0f)
            {
                MoveTo(assignment.map, object->GetPositionX(), object->GetPositionY(), object->GetPositionZ(),
                    false, false, true, true);
                return true;
            }
            if (bot->isMoving())
            {
                bot->StopMoving();
                return true;
            }
            if (bot->IsMounted())
            {
                bot->RemoveAurasByType(SPELL_AURA_MOUNTED);
                return true;
            }
            if (state.source.kind == SourceKind::InventoryVendor)
            {
                Creature* vendor = object->ToCreature();
                if (!vendor || !bot->GetNPCIfCanInteractWith(vendor->GetGUID(), UNIT_NPC_FLAG_VENDOR))
                    return Reject("inventory_vendor_unavailable");
                if (ServiceCompanionInventoryAt(botAI, vendor, state.reserve))
                {
                    state.planDue = true;
                    return true;
                }
                return Reject("inventory_service_visit_finished");
            }
            if (state.source.kind == SourceKind::Vendor)
                return BuyMaterials(object->ToCreature());
            if (state.source.kind == SourceKind::Workshop)
                return CastWork();
            if (state.source.kind == SourceKind::Bank)
            {
                if (!QueueCompanionGuildBank(botAI, object->GetGUID(), state.bankCleanup))
                    return Reject("guild_operation_unavailable");
                ClearFarmTarget(botAI, state);
                state.bankPending = true;
                state.events.RescheduleEvent(BankDone, Milliseconds(10000));
                ObserveCompanionFarming(botAI, state.revision, "guild_transfer_requested");
                return true;
            }
            state.target = object->GetGUID();
            if (Creature* creature = object->ToCreature(); creature && state.corpseLooted &&
                !creature->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_SKINNABLE))
                return true;
            LootObject loot(bot, state.target);
            if (loot.IsEmpty() || !loot.IsLootPossible(bot))
                return Reject("native_loot_unavailable");
            state.before = CarriedCount(botAI);
            state.skinning = state.corpseLooted;
            state.awaitingLoot = true;
            context->GetValue<LootObject>("loot target")->Set(loot);
            if (!OpenLootAction(botAI).Execute(Event()))
                return Reject("native_gathering_failed");
            ObserveCompanionFarming(botAI, state.revision, "gathering_observed_resource");
            return true;
        }

    private:
        CompanionFarmingState& state;
        CompanionFarm::Assignment assignment;

        bool Recover()
        {
            float mana = bot->getPowerType() == POWER_MANA ? bot->GetPowerPct(POWER_MANA) : 100.0f;
            if (!CompanionFarm::RecoveryNeeded(state.recovering, bot->GetHealthPct(), mana))
            {
                if (state.recovering)
                {
                    state.route = {};
                    state.events.RescheduleEvent(Progress, Milliseconds(CompanionFarm::RouteProgress::Timeout));
                }
                state.recovering = false;
                return false;
            }
            if (!Safe(bot))
            {
                state.recovering = false;
                return false;
            }
            state.recovering = true;
            bot->StopMoving();
            bot->GetMotionMaster()->Clear();
            if (bot->IsMounted())
                bot->RemoveAurasByType(SPELL_AURA_MOUNTED);
            ObserveCompanionFarming(botAI, state.revision, "recovering_before_work");
            EatAction food(botAI);
            DrinkAction drink(botAI);
            if (bot->GetHealthPct() < 90.0f && !bot->HasAuraType(SPELL_AURA_MOD_REGEN) &&
                food.isPossible() && food.isUseful() && food.Execute(Event()))
                return true;
            if (mana < 70.0f && !bot->HasAuraType(SPELL_AURA_MOD_POWER_REGEN) &&
                drink.isPossible() && drink.isUseful() && drink.Execute(Event()))
                return true;
            return true;
        }

        bool Wait(std::string const& reason, char const* french, char const* english)
        {
            if (state.selected)
                ClearFarmTarget(botAI, state);
            ObserveCompanionFarming(botAI, state.revision, reason);
            if (state.notice != reason)
            {
                botAI->TellMaster(PBC_IsFrenchClient(PBC_CompanionClientLocale(bot, botAI->GetMaster())) ? french : english);
                state.notice = reason;
            }
            return true;
        }

        bool Reject(std::string const& reason)
        {
            state.rejected.insert(state.source.Key());
            state.sourceCosts.clear();
            state.planDue = state.sitesDue = true;
            if (state.source.kind == SourceKind::Survey)
                CompanionFarm::BlockSurveyNeighborhood(state.sites, state.visited, state.source.x, state.source.y);
            ClearFarmTarget(botAI, state);
            ObserveCompanionFarming(botAI, state.revision, reason);
            return true;
        }

        void Start(FarmSource const& source, ObjectGuid guid = ObjectGuid::Empty)
        {
            ClearFarmTarget(botAI, state);
            state.source = source;
            state.selected = true;
            state.target = guid;
            state.route = {};
            state.route.Observe(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(),
                bot->GetDistance(source.x, source.y, source.z));
            state.events.RescheduleEvent(Progress, Milliseconds(CompanionFarm::RouteProgress::Timeout));
            float distance = bot->GetDistance(source.x, source.y, source.z);
            uint32 deadline = uint32(std::clamp(180.0f + distance / 2.0f, 300.0f, 3600.0f) * 1000.0f);
            state.events.RescheduleEvent(Expired, Milliseconds(deadline));
        }

        bool Travel(char const* status)
        {
            if (!botAI->CanMove())
            {
                ObserveCompanionFarming(botAI, state.revision, "movement_temporarily_blocked");
                return true;
            }
            float distance = bot->GetDistance(state.source.x, state.source.y, state.source.z);
            if (state.route.Observe(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), distance))
                state.events.RescheduleEvent(Progress, Milliseconds(CompanionFarm::RouteProgress::Timeout));
            ObserveCompanionFarming(botAI, state.revision, status);
            if (!MoveFarTo(WorldPosition(assignment.map, state.source.x, state.source.y, state.source.z), false) &&
                !bot->isMoving() && !IsWaitingForLastMove(MovementPriority::MOVEMENT_NORMAL))
            {
                state.events.RescheduleEvent(Decision, Milliseconds(3000));
                ObserveCompanionFarming(botAI, state.revision, "route_retry_pending");
            }
            return true;
        }

        bool CollectingMaterials()
        {
            if (!state.project || state.materialTargets.empty())
                return false;
            bool missing = false;
            for (auto const& [item, target] : state.materialTargets)
                missing = missing || CompanionFarm::MissingMaterial(target, bot->GetItemCount(item, false));
            return missing && std::any_of(state.sources.begin(), state.sources.end(),
                [this](FarmSource const& source) { return Needed(source); });
        }

        bool GatheringRoom()
        {
            if (HasRoom(bot))
                return true;
            for (auto const& [item, target] : state.materialTargets)
                if (CompanionFarm::MissingMaterial(target, bot->GetItemCount(item, false)))
                {
                    double cost = SourceCost(item);
                    if (cost < 0 || cost >= 30)
                        continue;
                    ItemPosCountVec destination;
                    if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, destination, item, 1) == EQUIP_ERR_OK)
                        return true;
                }
            return false;
        }

        // Return true only when the decision already consumed this action tick.
        bool PrepareDestination()
        {
            bool gathering = CollectingMaterials();
            bool room = GatheringRoom();
            if (state.selected && state.source.kind == SourceKind::Workshop &&
                (state.plan.next != state.craftSpell ||
                    (gathering && !botAI->CanCastSpell(state.craftSpell, bot))))
                ClearFarmTarget(botAI, state);
            if (state.selected && !state.awaitingLoot &&
                (((state.source.kind == SourceKind::Deposit || state.source.kind == SourceKind::Survey) &&
                    state.project) || state.source.hunt))
            {
                FarmSource resource = state.source;
                if (resource.kind == SourceKind::Survey)
                    resource.kind = resource.hunt ? SourceKind::Creature : SourceKind::Deposit;
                if (!Needed(resource))
                {
                    ClearFarmTarget(botAI, state);
                    ObserveCompanionFarming(botAI, state.revision, "project_component_already_covered");
                }
            }
            if (state.selected && !state.awaitingLoot && (state.source.kind == SourceKind::Survey ||
                state.source.kind == SourceKind::Deposit || state.source.hunt) && state.plan.next && !gathering)
            {
                ClearFarmTarget(botAI, state);
                if (SelectWork())
                    return true;
            }
            if (!state.selected)
            {
                if (!room && SelectInventoryService())
                    return true;
                if (!room && SelectBank())
                    return true;
                if (gathering && room &&
                    (SelectDefenceLoot() || SelectVisible() || SelectHunt() || SelectSurvey()))
                    return false;
                if (SelectWork())
                    return true;
                if (SelectSupply())
                    return true;
                if (!gathering && state.supplyShortfall)
                    return Wait("awaiting_profession_supply_budget",
                        "Il me manque de l'argent pour les composants du lot. Je garde mon projet en attente.",
                        "I cannot afford the batch supplies yet. I am keeping my project on hold.");
                if (SelectBank())
                    return true;
                if (!room)
                    return Wait("bags_full", "Mes sacs sont pleins, je ne peux plus recolter pour le moment.",
                        "My bags are full; I cannot gather more for now.");
                if (!SelectDefenceLoot() && !SelectVisible() && !SelectHunt() && !SelectSurvey())
                {
                    if (state.territoryExhausted)
                        return Wait("local_resources_temporarily_unavailable",
                            "Je reste dans mon secteur de travail et reverifie les ressources accessibles.",
                            "I am staying in my working territory and checking accessible resources again.");
                    return Wait("no_useful_profession_region", "Je n'ai pas de ressource adaptee a chercher ici. "
                        "Je garde mes materiaux pour mon artisanat.",
                        "I have no suitable resource to seek here. I am keeping my materials for crafting.");
                }
            }
            else if (state.source.kind == SourceKind::Survey)
            {
                if (!SelectDefenceLoot() && !SelectVisible())
                    SelectHunt();
            }
            return false;
        }

        void RefreshPlan()
        {
            if (!state.planDue)
                return;
            state.planDue = false;
            state.events.RescheduleEvent(PlanDue, Milliseconds(5000));
            RestoreCompanionProfessionDefaults(botAI);
            bool supplies = CompanionGoalAllowed(botAI, CompanionGoals::Domain::Supplies);
            if (supplies != state.suppliesAllowed)
                state.sourceCosts.clear();
            state.suppliesAllowed = supplies;
            auto cost = [this](uint32 item) { return SourceCost(item); };
            auto plan = PlanCompanionProfession(botAI, state.rejectedCrafts, state.project, cost,
                state.project && state.batchRemaining ? state.batchRemaining : 10, true);
            if (state.project && plan.root != state.project)
                plan = PlanCompanionProfession(botAI, state.rejectedCrafts, 0, cost, 10, true);
            if (plan.root != state.project)
                state.batchRemaining = plan.root ? 10 : 0;
            uint64 skills = 0;
            for (uint32 skill : {SKILL_MINING, SKILL_HERBALISM, SKILL_SKINNING})
                skills = skills * 997 + bot->GetPureSkillValue(skill);
            if (skills != state.skills)
                state.indexed = false;
            if (plan.missing != state.plan.missing || plan.root != state.plan.root)
                state.sitesDue = true;
            if (plan.root != state.plan.root || plan.next != state.plan.next || plan.missing != state.plan.missing)
                LOG_INFO("playerbots.companion", "[FarmProject] {} root={} skill={} next={} missing_types={}",
                    bot->GetName(), plan.root, plan.skill, plan.next, plan.missing.size());
            state.skills = skills;
            state.project = plan.root;
            state.materialTargets.clear();
            for (auto const& [item, missing] : plan.missing)
                state.materialTargets[item] = bot->GetItemCount(item, false) + missing;
            state.plan = std::move(plan);
        }

        bool CanSkin(FarmSource const& source) const
        {
            if (!source.skin || !source.skill || !bot->HasSkill(source.skill) ||
                bot->GetSkillValue(source.skill) < source.required)
                return false;
            if (source.skill != SKILL_SKINNING)
                return true;
            for (uint32 tool : {7005u, 40772u, 40893u, 12709u, 19901u})
                if (bot->GetItemCount(tool, false))
                    return true;
            return false;
        }

        bool Needed(FarmSource const& source) const
        {
            for (auto const& [item, target] : state.materialTargets)
                if (CompanionFarm::MissingMaterial(target, bot->GetItemCount(item, false)))
                {
                    auto kind = source.kind == SourceKind::Creature ? CompanionLootSourceIndex::Kind::Creature :
                        CompanionLootSourceIndex::Kind::Gameobject;
                    if (CompanionLootSources::Has(kind, source.loot, item) ||
                        (source.kind == SourceKind::Creature && CanSkin(source) &&
                            CompanionLootSources::Has(CompanionLootSourceIndex::Kind::Skinning, source.skin, item)))
                        return true;
                }
            return false;
        }

        uint32 Tier(FarmSource const& source) const
        {
            if (state.project || source.kind == SourceKind::Creature)
                return Needed(source) ? 3 : 0;
            return CompanionFarm::GatheringTier(false, bot->GetPureSkillValue(source.skill),
                bot->GetPureMaxSkillValue(source.skill), source.required);
        }

        double SourceCost(uint32 item)
        {
            if (auto it = state.sourceCosts.find(item); it != state.sourceCosts.end())
                return it->second;
            double cost = -1.0;
            std::set<std::pair<uint32, uint32>> checked;
            for (auto const& source : state.sources)
            {
                // Temporary route/node failures do not erase the known origin of a component.
                auto kind = source.kind == SourceKind::Creature ? CompanionLootSourceIndex::Kind::Creature :
                    CompanionLootSourceIndex::Kind::Gameobject;
                if (checked.insert({uint32(kind), source.loot}).second &&
                    CompanionLootSources::Has(kind, source.loot, item))
                    cost = cost < 0 ? 10.0 : std::min(cost, 10.0);
                if (source.kind == SourceKind::Creature && CanSkin(source) &&
                    checked.insert({uint32(CompanionLootSourceIndex::Kind::Skinning), source.skin}).second &&
                    CompanionLootSources::Has(CompanionLootSourceIndex::Kind::Skinning, source.skin, item))
                    cost = cost < 0 ? 20.0 : std::min(cost, 20.0);
            }
            if (CompanionGoalAllowed(botAI, CompanionGoals::Domain::Supplies))
                for (auto const& vendor : state.facilities)
                    if (vendor.kind == SourceKind::Vendor)
                        if (auto const* goods = sObjectMgr->GetNpcVendorItemList(vendor.entry))
                            for (uint32 slot = 0; slot < goods->GetItemCount(); ++slot)
                                if (auto const* offer = goods->GetItem(slot); offer && offer->item == item &&
                                    !offer->ExtendedCost)
                                    cost = cost < 0 ? 30.0 : std::min(cost, 30.0);
            state.sourceCosts[item] = cost;
            return cost;
        }

        void BuildSites()
        {
            state.sites.clear();
            for (auto const& source : state.sources)
            {
                uint32 tier = Tier(source);
                if (tier || source.kind == SourceKind::Deposit)
                    state.sites.push_back({source.Key(), source.zone,
                        source.kind == SourceKind::Creature ? state.plan.skill : source.skill, tier,
                        source.x, source.y, source.z});
            }
            state.sitesDue = false;
        }

        bool AreaAllowed(uint32 zone)
        {
            auto const* area = sAreaTableStore.LookupEntry(zone);
            uint32 ownTeam = bot->GetTeamId() == TEAM_HORDE ? AREATEAM_HORDE : AREATEAM_ALLY;
            return area && area->area_level <= int32(bot->GetLevel()) &&
                CompanionFarm::PeacefulTerritory(area->team, ownTeam);
        }

        void Index()
        {
            state.sources.clear();
            state.sites.clear();
            state.facilities.clear();
            state.sourceCosts.clear();
            for (auto const& [spawn, data] : sObjectMgr->GetAllGOData())
            {
                if (data.mapid != assignment.map || !(data.phaseMask & bot->GetPhaseMask()))
                    continue;
                auto const* object = sObjectMgr->GetGameObjectTemplate(data.id);
                if (!object)
                    continue;
                uint32 required = 0;
                uint32 skill = GatherSkill(bot, object, required);
                if (skill && state.sources.size() < 16384)
                {
                    FarmSource source{SourceKind::Deposit, uint32(spawn), object->GetLootId(), 0,
                        data.posX, data.posY, data.posZ, skill, required};
                    source.zone = bot->GetMap()->GetZoneId(bot->GetPhaseMask(), source.x, source.y, source.z);
                    if (!AreaAllowed(source.zone))
                        continue;
                    state.sources.push_back(source);

                }
                else if (state.facilities.size() < 4096 &&
                    (object->type == GAMEOBJECT_TYPE_SPELL_FOCUS || object->type == GAMEOBJECT_TYPE_GUILD_BANK))
                {
                    uint32 zone = bot->GetMap()->GetZoneId(bot->GetPhaseMask(), data.posX, data.posY, data.posZ);
                    if (!AreaAllowed(zone))
                        continue;
                    state.facilities.push_back({object->type == GAMEOBJECT_TYPE_GUILD_BANK ?
                        SourceKind::Bank : SourceKind::Workshop, uint32(spawn), 0, 0,
                        data.posX, data.posY, data.posZ, 0, object->type == GAMEOBJECT_TYPE_SPELL_FOCUS ?
                        object->spellFocus.focusId : 0});
                }
            }
            for (auto const& [spawn, data] : sObjectMgr->GetAllCreatureData())
            {
                if (data.mapid != assignment.map || !(data.phaseMask & bot->GetPhaseMask()))
                    continue;
                auto const* info = sObjectMgr->GetCreatureTemplate(data.id);
                if (!info)
                    continue;
                auto const* faction = sFactionTemplateStore.LookupEntry(info->faction);
                bool friendly = faction && bot->GetFactionTemplateEntry()->IsFriendlyTo(*faction);
                if (friendly && (info->npcflag & UNIT_NPC_FLAG_VENDOR) && state.facilities.size() < 8192)
                {
                    FarmSource vendor{SourceKind::Vendor, uint32(spawn), 0, 0,
                        data.posX, data.posY, data.posZ};
                    vendor.zone = bot->GetMap()->GetZoneId(bot->GetPhaseMask(), vendor.x, vendor.y, vendor.z);
                    if (AreaAllowed(vendor.zone))
                    {
                        vendor.entry = data.id;
                        state.facilities.push_back(vendor);
                    }
                }
                if (friendly || info->rank || !info->maxlevel || info->maxlevel > bot->GetLevel() ||
                    (!info->lootid && !info->SkinLootId) || state.sources.size() >= 65536)
                    continue;
                FarmSource source{SourceKind::Creature, uint32(spawn), info->lootid, info->SkinLootId,
                    data.posX, data.posY, data.posZ, info->GetRequiredLootSkill(),
                    CompanionFarm::CorpseSkillRequirement(info->maxlevel), info->maxlevel};
                source.zone = bot->GetMap()->GetZoneId(bot->GetPhaseMask(), source.x, source.y, source.z);
                if (!AreaAllowed(source.zone))
                    continue;
                source.entry = data.id;
                source.creatureType = info->type;
                source.hunt = true;
                state.sources.push_back(source);
            }
            state.sitesDue = true;
            state.indexed = true;
            state.events.RescheduleEvent(Retry, Milliseconds(300000));
        }

        bool EnsureTracking()
        {
            uint32 spell = FindFarmTracker(bot, state.source.skill, state.source.creatureType);
            if (spell != state.trackingSpell)
                state.trackingDue = true;
            state.trackingSpell = spell;
            if (!spell || !state.trackingDue || bot->HasAura(spell))
                return false;
            state.trackingDue = false;
            state.events.RescheduleEvent(TrackingDue, Milliseconds(30000));
            if (!bot->HasSpell(spell))
                return false;
            if (botAI->CanCastSpell(spell, bot) && botAI->CastSpell(spell, bot))
            {
                ObserveCompanionFarming(botAI, state.revision, "resource_tracking_requested");
                return true;
            }
            return false;
        }

        bool SelectVisible()
        {
            std::list<GameObject*> objects;
            AnyGameObjectInObjectRangeCheck check(bot, 180.0f);
            Acore::GameObjectListSearcher<AnyGameObjectInObjectRangeCheck> search(bot, objects, check);
            Cell::VisitObjects(bot, search, 180.0f);
            FarmSource best;
            ObjectGuid guid;
            float distance = std::numeric_limits<float>::max();
            for (GameObject* object : objects)
            {
                uint32 required = 0;
                uint32 skill = GatherSkill(bot, object->GetGOInfo(), required);
                if (!skill || !object->isSpawned() || object->getLootState() != GO_READY ||
                    object->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_NOT_SELECTABLE) || !bot->CanSeeOrDetect(object))
                    continue;
                FarmSource source{SourceKind::Deposit, uint32(object->GetSpawnId()), object->GetGOInfo()->GetLootId(),
                    0, object->GetPositionX(), object->GetPositionY(), object->GetPositionZ(), skill, required};
                source.tier = Tier(source);
                if (!source.tier || state.rejected.count(source.Key()) || !Safe(object))
                    continue;
                LootObject loot(bot, object->GetGUID());
                if (loot.IsEmpty() || !loot.IsLootPossible(bot, false))
                    continue;
                bool claimed = false;
                if (Group* group = bot->GetGroup())
                    for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                        if (Player* member = ref->GetSource(); member && member != bot && member->IsInWorld() &&
                            member->GetMap() == bot->GetMap())
                            if (PlayerbotAI* other = GET_PLAYERBOT_AI(member))
                                claimed = claimed || IsCompanionGatherLoot(other, object->GetGUID());
                if (claimed)
                    continue;
                float candidate = bot->GetDistance(object);
                if (source.tier > best.tier || (source.tier == best.tier && candidate < distance))
                {
                    best = source;
                    guid = object->GetGUID();
                    distance = candidate;
                }
            }
            if (guid.IsEmpty())
                return false;
            Start(best, guid);
            ObserveCompanionFarming(botAI, state.revision, "resource_observed");
            return true;
        }

        bool SelectSurvey()
        {
            std::vector<CompanionFarm::Site> remaining;
            for (auto const& site : state.sites)
                if (!state.visited.count(CompanionFarm::SurveyCell(site.x, site.y)) &&
                    !state.rejected.count(site.key))
                    remaining.push_back(site);
            uint32 home = 0;
            if (bot->m_homebindMapId == assignment.map &&
                std::hypot(bot->m_homebindX - state.originX, bot->m_homebindY - state.originY) <= 5000)
                home = bot->GetMap()->GetZoneId(bot->GetPhaseMask(), bot->m_homebindX,
                    bot->m_homebindY, bot->m_homebindZ);
            auto region = CompanionFarm::ChooseRegion(state.sites, bot->GetPositionX(), bot->GetPositionY(),
                state.region.zone, {bot->GetZoneId(), home, state.originZone});
            size_t next = CompanionFarm::NextSurvey(remaining, region, state.visited,
                bot->GetPositionX(), bot->GetPositionY());
            if (region.zone != state.region.zone || region.skill != state.region.skill)
            {
                state.trackingDue = true;
                LOG_INFO("playerbots.companion",
                    "[FarmPlan] {} region={} skill={} value={} maximum={} areas={} opportunities={} tier={} cost={}",
                    bot->GetName(), region.zone, region.skill, bot->GetPureSkillValue(region.skill),
                    bot->GetPureMaxSkillValue(region.skill), region.coverage, region.opportunities,
                    region.tier, region.cost);
            }
            state.region = region;
            state.awayForResources = region.zone != state.originZone && region.zone != home;
            state.territoryExhausted = region.zone && next == remaining.size();
            if (next == remaining.size())
            {
                state.events.RescheduleEvent(Decision, Milliseconds(5000));
                return false;
            }
            auto const& site = remaining[next];
            auto found = std::find_if(state.sources.begin(), state.sources.end(),
                [&site](FarmSource const& source) { return source.Key() == site.key; });
            if (found == state.sources.end())
                return false;
            FarmSource source = *found;
            source.kind = SourceKind::Survey;
            Start(source);
            ObserveCompanionFarming(botAI, state.revision, "profession_region_selected", 0, region.zone);
            return true;
        }

        bool CanHunt(Creature* creature)
        {
            if (!creature || !creature->IsAlive() || !bot->IsValidAttackTarget(creature) ||
                !bot->CanSeeOrDetect(creature) || creature->HasBreakableByDamageCrowdControlAura())
                return false;
            auto const* info = creature->GetCreatureTemplate();
            float mana = bot->getPowerType() == POWER_MANA ? bot->GetPowerPct(POWER_MANA) : 100.0f;
            return CompanionFarm::HuntSafe(bot->GetLevel(), creature->GetLevel(), info->rank,
                bot->GetHealthPct(), mana, creature->hasLootRecipient(),
                creature->GetCharmerOrOwnerPlayerOrPlayerItself() != nullptr, creature->IsInCombat()) && Safe(creature);
        }

        bool SelectHunt()
        {
            if (!state.project || state.materialTargets.empty())
                return false;
            std::list<Unit*> units;
            Acore::AnyUnitInObjectRangeCheck check(bot, 100.0f);
            Acore::UnitListSearcher<Acore::AnyUnitInObjectRangeCheck> search(bot, units, check);
            Cell::VisitObjects(bot, search, 100.0f);
            FarmSource best;
            ObjectGuid guid;
            float distance = std::numeric_limits<float>::max();
            for (Unit* unit : units)
                if (Creature* creature = unit->ToCreature(); CanHunt(creature))
                {
                    auto const* info = creature->GetCreatureTemplate();
                    FarmSource source{SourceKind::Creature, uint32(creature->GetSpawnId()), info->lootid,
                        info->SkinLootId, creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ(),
                        info->GetRequiredLootSkill(), CompanionFarm::CorpseSkillRequirement(creature->GetLevel())};
                    if (!Needed(source) || state.rejected.count(source.Key()))
                        continue;
                    if (float candidate = bot->GetDistance(creature); candidate < distance)
                    {
                        best = source;
                        best.creatureType = info->type;
                        best.hunt = true;
                        guid = creature->GetGUID();
                        distance = candidate;
                    }
                }
            if (guid.IsEmpty())
                return false;
            Start(best, guid);
            ObserveCompanionFarming(botAI, state.revision, "required_component_target_observed");
            return true;
        }

        bool SelectDefenceLoot()
        {
            Creature* creature = botAI->GetCreature(state.defenseTarget);
            if (!creature || creature->IsAlive() || bot->GetDistance(creature) > 80.0f)
                return false;
            auto const* info = creature->GetCreatureTemplate();
            FarmSource source{SourceKind::Creature, uint32(creature->GetSpawnId()), info->lootid, info->SkinLootId,
                creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ(), info->GetRequiredLootSkill()};
            LootObject loot(bot, creature->GetGUID());
            if (loot.IsEmpty() || !loot.IsLootPossible(bot, false) || state.rejected.count(source.Key()) || !Safe(creature))
                return false;
            Start(source, creature->GetGUID());
            state.defenseTarget.Clear();
            return true;
        }

        bool SelectWork()
        {
            if (!state.plan.next || !CompanionGoalAllowed(botAI, CompanionGoals::Domain::Crafting) ||
                !CompanionFarm::WorkBudget(state.products, state.actions, state.secondary, state.plan.primary))
                return false;
            auto const* spell = sSpellMgr->GetSpellInfo(state.plan.next);
            CraftRandomItemAction crafting(botAI);
            if (!spell || PlayerbotCooldowns::Has(bot, spell->Id) || !crafting.AcceptSpell(spell))
                return false;
            state.craftSpell = spell->Id;
            if (botAI->CanCastSpell(spell->Id, bot))
                return CastWork();
            if (!spell->RequiresSpellFocus || CollectingMaterials())
                return false;
            FarmSource const* best = nullptr;
            float distance = std::numeric_limits<float>::max();
            for (auto const& station : state.facilities)
                if (station.kind == SourceKind::Workshop && station.required == spell->RequiresSpellFocus &&
                    !state.rejected.count(station.Key()))
                    if (float candidate = bot->GetDistance(station.x, station.y, station.z); candidate < distance)
                    {
                        best = &station;
                        distance = candidate;
                    }
            if (!best)
                return false;
            Start(*best);
            return true;
        }

        bool CastWork()
        {
            auto const* spell = sSpellMgr->GetSpellInfo(state.craftSpell);
            CraftRandomItemAction crafting(botAI);
            if (!spell || !CompanionGoalAllowed(botAI, CompanionGoals::Domain::Crafting) ||
                !CompanionFarm::WorkBudget(state.products, state.actions, state.secondary, state.plan.primary) ||
                !crafting.AcceptSpell(spell) || !botAI->CanCastSpell(spell->Id, bot))
                return Reject("workshop_recipe_not_ready");
            if (bot->isMoving())
            {
                bot->StopMoving();
                return true;
            }
            if (bot->IsMounted())
            {
                bot->RemoveAurasByType(SPELL_AURA_MOUNTED);
                return true;
            }
            auto const* skill = PlayerbotSpellRepository::Instance().GetSkillLine(spell->Id);
            state.craftOutput = spell->Effects[EFFECT_0].ItemType;
            state.craftBefore = bot->GetItemCount(state.craftOutput, false);
            state.craftSkill = skill ? skill->SkillLine : state.plan.skill;
            state.skillBefore = bot->GetPureSkillValue(state.craftSkill);
            state.craftPrimary = state.plan.primary;
            state.craftIntermediate = spell->Id != state.plan.root;
            ClearFarmTarget(botAI, state);
            state.awaitingCraft = botAI->CastSpell(spell->Id, bot);
            if (!state.awaitingCraft)
            {
                state.rejectedCrafts.insert(spell->Id);
                state.planDue = true;
            }
            ObserveCompanionFarming(botAI, state.revision, state.awaitingCraft ? "craft_requested" : "craft_refused");
            return true;
        }

        bool FinishCraft()
        {
            bool completed = bot->GetItemCount(state.craftOutput, false) > state.craftBefore;
            state.awaitingCraft = false;
            if (completed)
            {
                if (!state.actions)
                    state.events.RescheduleEvent(WorkReset, Milliseconds(300000));
                ++state.actions;
                if (!state.craftIntermediate)
                {
                    ++state.products;
                    if (state.batchRemaining)
                        --state.batchRemaining;
                    if (!state.batchRemaining)
                    {
                        ++state.completedBatches;
                        state.project = 0;
                    }
                }
                if (!state.craftPrimary && !state.craftIntermediate)
                    ++state.secondary;
                state.lastRecipe = state.craftSpell;
                state.lastSkill = state.craftSkill;
                state.lastSkillBefore = state.skillBefore;
                state.lastSkillAfter = bot->GetPureSkillValue(state.craftSkill);
                if (CompanionGoalPermitted(botAI, CompanionGoals::Domain::Equipment))
                    botAI->DoSpecificAction("equip upgrade", Event(), true);
            }
            else
                state.rejectedCrafts.insert(state.craftSpell);
            LOG_INFO("playerbots.companion", "[FarmCraft] {} spell={} item={} created={} skill={} before={} after={}",
                bot->GetName(), state.craftSpell, state.craftOutput, completed, state.craftSkill,
                state.skillBefore, bot->GetPureSkillValue(state.craftSkill));
            ObserveCompanionFarming(botAI, state.revision, completed ? "craft_confirmed" : "craft_not_created");
            state.craftSpell = 0;
            state.planDue = true;
            return true;
        }

        struct SupplyPurchase
        {
            uint32 item = 0, slot = 0, batches = 0, shortfall = 0;
        };

        SupplyPurchase ChooseSupply(VendorItemData const* goods, Creature* vendor = nullptr,
            FactionTemplateEntry const* faction = nullptr)
        {
            SupplyPurchase blocked;
            if (!goods || !CompanionGoalAllowed(botAI, CompanionGoals::Domain::Supplies))
                return {};
            for (uint32 slot = 0; slot < goods->GetItemCount(); ++slot)
            {
                auto const* offer = goods->GetItem(slot);
                auto const* item = offer ? sObjectMgr->GetItemTemplate(offer->item) : nullptr;
                if (!item || offer->ExtendedCost || item->BuyPrice < 0 || !item->BuyCount ||
                    bot->CanUseItem(item) != EQUIP_ERR_OK || SourceCost(item->ItemId) < 30.0)
                    continue;
                auto found = state.materialTargets.find(item->ItemId);
                if (found == state.materialTargets.end())
                    continue;
                uint32 held = bot->GetItemCount(item->ItemId, false);
                uint32 needed = CompanionFarm::MissingMaterial(found->second, held);
                if (!needed)
                    continue;
                float discount = vendor ? bot->GetReputationPriceDiscount(vendor) :
                    faction ? bot->GetReputationPriceDiscount(faction) : 1.0f;
                uint32 price = uint32(std::ceil(item->BuyPrice * discount));
                uint32 available = offer->maxcount ? (vendor ? vendor->GetVendorItemCurrentCount(offer) :
                    offer->maxcount) : std::numeric_limits<uint32>::max();
                uint32 batches = CompanionFarm::SupplyBatches(held, found->second,
                    item->BuyCount, price, bot->GetMoney(), state.reserve, available);
                ItemPosCountVec destination;
                uint32 noSpace = 0;
                if (batches && bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, destination, item->ItemId,
                    batches * item->BuyCount, &noSpace) != EQUIP_ERR_OK)
                {
                    batches = (batches * item->BuyCount - std::min(noSpace, batches * item->BuyCount)) / item->BuyCount;
                    destination.clear();
                }
                if (batches && bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, destination, item->ItemId,
                    batches * item->BuyCount) == EQUIP_ERR_OK)
                    return {item->ItemId, slot, batches};
                uint32 possible = CompanionFarm::SupplyBatches(held, found->second, item->BuyCount, 0,
                    state.reserve, state.reserve, available);
                uint64 required = uint64(price) + state.reserve;
                if (possible && required > bot->GetMoney() && required - bot->GetMoney() <= UINT32_MAX &&
                    (!blocked.item || required - bot->GetMoney() < blocked.shortfall))
                    blocked = {item->ItemId, slot, 0, uint32(required - bot->GetMoney())};
            }
            return blocked;
        }

        bool SelectInventoryService()
        {
            FarmSource best;
            float distance = std::numeric_limits<float>::max();
            for (auto vendor : state.facilities)
            {
                if (vendor.kind != SourceKind::Vendor)
                    continue;
                vendor.kind = SourceKind::InventoryVendor;
                if (state.rejected.count(vendor.Key()) ||
                    !CompanionInventoryVendorUseful(botAI, vendor.entry, state.reserve))
                    continue;
                if (float candidate = bot->GetDistance(vendor.x, vendor.y, vendor.z); candidate < distance)
                {
                    best = vendor;
                    distance = candidate;
                }
            }
            if (distance == std::numeric_limits<float>::max())
                return false;
            Start(best);
            return true;
        }

        bool SelectSupply()
        {
            state.supplyShortfall = state.supplyItem = 0;
            FarmSource const* best = nullptr;
            float distance = std::numeric_limits<float>::max();
            for (auto const& vendor : state.facilities)
                if (vendor.kind == SourceKind::Vendor && !state.rejected.count(vendor.Key()))
                {
                    auto const* info = sObjectMgr->GetCreatureTemplate(vendor.entry);
                    auto const* faction = info ? sFactionTemplateStore.LookupEntry(info->faction) : nullptr;
                    auto purchase = ChooseSupply(sObjectMgr->GetNpcVendorItemList(vendor.entry), nullptr, faction);
                    if (purchase.shortfall && (!state.supplyShortfall || purchase.shortfall < state.supplyShortfall))
                    {
                        state.supplyShortfall = purchase.shortfall;
                        state.supplyItem = purchase.item;
                    }
                    if (float candidate = bot->GetDistance(vendor.x, vendor.y, vendor.z);
                        purchase.batches && candidate < distance)
                    {
                        best = &vendor;
                        distance = candidate;
                    }
                }
            if (!best)
                return false;
            state.supplyShortfall = state.supplyItem = 0;
            Start(*best);
            return true;
        }

        bool BuyMaterials(Creature* vendor)
        {
            if (!vendor || !bot->GetNPCIfCanInteractWith(vendor->GetGUID(), UNIT_NPC_FLAG_VENDOR))
                return Reject("profession_supplier_unavailable");
            if (ServiceCompanionInventoryAt(botAI, vendor, state.reserve))
            {
                state.planDue = true;
                return true;
            }
            auto purchase = ChooseSupply(vendor->GetVendorItems(), vendor);
            if (!purchase.item || !purchase.batches)
                return Reject("profession_supply_not_available_or_affordable");
            uint32 before = bot->GetItemCount(purchase.item, false);
            uint32 previousVendor = bot->GetSession()->GetCurrentVendor();
            bot->GetSession()->SetCurrentVendor(0);
            bot->BuyItemFromVendorSlot(vendor->GetGUID(), purchase.slot, purchase.item,
                uint8(purchase.batches), NULL_BAG, NULL_SLOT);
            bot->GetSession()->SetCurrentVendor(previousVendor);
            if (bot->GetItemCount(purchase.item, false) <= before)
                return Reject("native_profession_purchase_not_confirmed");
            ClearFarmTarget(botAI, state);
            state.planDue = true;
            ObserveCompanionFarming(botAI, state.revision, "profession_material_purchase_confirmed");
            return true;
        }

        bool SelectBank()
        {
            Player* master = botAI->GetMaster();
            if (!CompanionGuildBankEnabled() || !bot->GetGuildId() || bot->GetGuildId() != master->GetGuildId() ||
                !CompanionGoalAllowed(botAI, CompanionGoals::Domain::Guild) ||
                (HasRoom(bot) && !CompanionGuildBankVisitDue(bot->GetGUID())) ||
                (!HasRoom(bot) && !CompanionInventoryStorageNeeded(botAI)) || !HasCompanionGuildDeposit(botAI))
                return false;
            FarmSource const* best = nullptr;
            float distance = std::numeric_limits<float>::max();
            for (auto const& bank : state.facilities)
                if (bank.kind == SourceKind::Bank && !state.rejected.count(bank.Key()))
                    if (float candidate = bot->GetDistance(bank.x, bank.y, bank.z); candidate < distance)
                    {
                        best = &bank;
                        distance = candidate;
                    }
            if (!best)
                return false;
            state.bankCleanup = !HasRoom(bot);
            Start(*best);
            return true;
        }

        bool Safe(WorldObject* target)
        {
            std::list<Unit*> enemies;
            Acore::AnyUnfriendlyUnitInObjectRangeCheck check(bot, bot, 60.0f);
            Acore::UnitListSearcher<Acore::AnyUnfriendlyUnitInObjectRangeCheck> search(bot, enemies, check);
            Cell::VisitObjects(bot, search, 60.0f);
            for (Unit* enemy : enemies)
                if (enemy != target && enemy->IsAlive() && enemy->IsHostileTo(bot) &&
                    enemy->IsWithinDistInMap(target, 25.0f))
                    return false;
            return true;
        }
    };
}

CompanionProfessionPlan GetCompanionFarmProfessionPlan(PlayerbotAI* ai)
{
    if (!ai || !ai->companionErrands)
        return {};
    auto const& state = CompanionFarmRuntime(ai);
    return state ? state->plan : CompanionProfessionPlan{};
}

CompanionFarmWorkSnapshot GetCompanionFarmWorkSnapshot(PlayerbotAI* ai)
{
    CompanionFarmWorkSnapshot result;
    if (!ai || !ai->companionErrands)
        return result;
    auto const& state = CompanionFarmRuntime(ai);
    if (!state)
        return result;
    result.skill = state->region.skill;
    result.region = state->region.zone;
    result.products = state->products;
    result.actions = state->actions;
    result.lastRecipe = state->lastRecipe;
    result.lastSkill = state->lastSkill;
    result.skillBefore = state->lastSkillBefore;
    result.skillAfter = state->lastSkillAfter;
    result.project = state->project;
    result.batchRemaining = state->batchRemaining;
    result.completedBatches = state->completedBatches;
    result.supplyShortfall = state->supplyShortfall;
    result.supplyItem = state->supplyItem;
    result.recovering = state->recovering;
    result.trackingSpell = state->trackingSpell;
    uint32 spell = state->trackingSpell;
    result.trackingKnown = spell && ai->GetBot()->HasSpell(spell);
    result.trackingActive = spell && ai->GetBot()->HasAura(spell);
    return result;
}

void UpdateCompanionFarming(PlayerbotAI* ai, uint32_t elapsed)
{
    if (!IsCompanionInventoryManaged(ai))
        return;
    auto assignment = GetCompanionFarmAssignment(ai);
    if (assignment.mode == CompanionFarm::Mode::Follow)
    {
        CancelCompanionFarmRuntime(ai);
        return;
    }
    Player* bot = ai->GetBot();
    Player* master = ai->GetMaster();
    auto& stored = CompanionFarmRuntime(ai);
    if (!stored || stored->revision != assignment.revision)
    {
        CancelCompanionFarmRuntime(ai);
        CancelCompanionErrands(ai);
        SetCompanionNarrativeFocus(bot->GetGUID(), "normal");
        ai->ChangeStrategy("+follow,-stay,-passive", BOT_STATE_NON_COMBAT);
        RequestCompanionTraining(ai);
        stored = std::make_shared<CompanionFarmingState>();
        stored->revision = assignment.revision;
        stored->reserve = bot->GetMoney() / 5;
        stored->observedMoney = bot->GetMoney();
    }
    if (!FarmOwner(ai))
    {
        CancelCompanionFarmRuntime(ai);
        assignment.mode = CompanionFarm::Mode::Follow;
        assignment.status = "owner_or_group_unavailable";
        SetCompanionFarmAssignment(ai, assignment);
        return;
    }
    if (assignment.status == "start_requested" || assignment.status == "awaiting_safe_start")
    {
        if (bot->GetMap()->IsDungeon() || bot->InBattleground())
        {
            assignment.mode = CompanionFarm::Mode::Follow;
            assignment.status = "start_requires_outdoor_world";
            SetCompanionFarmAssignment(ai, assignment);
            return;
        }
        if (!FarmSafe(bot))
        {
            ObserveCompanionFarming(ai, assignment.revision, "awaiting_safe_start");
            return;
        }
        assignment.map = bot->GetMapId();
        assignment.zone = bot->GetZoneId();
        assignment.x = bot->GetPositionX();
        assignment.y = bot->GetPositionY();
        assignment.z = bot->GetPositionZ();
        assignment.status = "searching";
        if (!SetCompanionFarmAssignment(ai, assignment))
            return;
        assignment = GetCompanionFarmAssignment(ai);
        if (assignment.mode != CompanionFarm::Mode::Working)
            return;
        stored->revision = assignment.revision;
    }
    if (assignment.mode == CompanionFarm::Mode::Returning)
    {
        if (FarmSafe(bot) && master->IsInWorld() && !master->IsBeingTeleported() && master->IsAlive() &&
            bot->GetMap() == master->GetMap() &&
            (bot->GetPhaseMask() & master->GetPhaseMask()) && bot->GetDistance(master) < 12.0f)
        {
            assignment.mode = CompanionFarm::Mode::Follow;
            assignment.status = "returned";
            SetCompanionFarmAssignment(ai, assignment);
        }
        return;
    }
    if (!stored)
        stored = std::make_shared<CompanionFarmingState>();
    auto& state = *stored;
    bool firstPosition = !state.position.ready;
    bool relocated = state.position.Observe(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), elapsed);
    if (firstPosition || relocated)
    {
        state.originZone = bot->GetZoneId();
        state.originX = bot->GetPositionX();
        state.originY = bot->GetPositionY();
    }
    if (relocated)
    {
        ClearFarmTarget(ai, state);
        state.indexed = false;
        state.planDue = state.sitesDue = true;
        state.region = {};
        state.route = {};
        ObserveCompanionFarming(ai, state.revision, "farm_position_changed");
    }
    uint32 money = bot->GetMoney();
    if (money > state.observedMoney)
    {
        state.supplyShortfall = state.supplyItem = 0;
        std::erase_if(state.rejected, [](uint64 key)
        {
            auto kind = SourceKind(key >> 32);
            return kind == SourceKind::Vendor || kind == SourceKind::InventoryVendor;
        });
        state.sourceCosts.clear();
        state.planDue = state.ready = true;
    }
    state.observedMoney = money;
    state.events.Update(elapsed);
    if (state.wasInCombat && !bot->IsInCombat())
    {
        state.ready = state.planDue = state.trackingDue = true;
        state.route = {};
        state.events.RescheduleEvent(Progress, Milliseconds(CompanionFarm::RouteProgress::Timeout));
    }
    state.wasInCombat = bot->IsInCombat();
    if (bot->IsInCombat())
        if (Unit* victim = bot->GetVictim(); victim && CompanionFarmAttackAllowed(ai, victim))
            state.defenseTarget = victim->GetGUID();
    while (uint32 event = state.events.ExecuteEvent())
        if (event == Decision)
            state.ready = true;
        else if (event == PlanDue)
            state.planDue = true;
        else if (event == TrackingDue)
            state.trackingDue = true;
        else if (event == BankDone)
        {
            state.bankPending = false;
            state.planDue = true;
            state.indexed = false;
        }
        else if (event == WorkReset)
        {
            state.products = state.actions = state.secondary = 0;
            state.planDue = true;
        }
        else if (event == Retry)
        {
            state.indexed = false;
            state.planDue = true;
            state.sources.clear();
            state.rejected.clear();
            state.visited.clear();
            state.rejectedCrafts.clear();
        }
        else if ((event == Progress || event == Expired) && state.selected)
        {
            if (bot->IsInCombat() || state.recovering || !ai->CanMove())
            {
                state.events.RescheduleEvent(event, Milliseconds(30000));
                continue;
            }
            state.rejected.insert(state.source.Key());
            if (state.source.kind == SourceKind::Survey)
                CompanionFarm::BlockSurveyNeighborhood(state.sites, state.visited, state.source.x, state.source.y);
            ClearFarmTarget(ai, state);
            ObserveCompanionFarming(ai, state.revision, "resource_unreachable_or_timed_out");
        }
}

bool ExecuteCompanionFarming(PlayerbotAI* ai)
{
    if (!IsCompanionFarming(ai) || !FarmOwner(ai))
        return false;
    if (!CompanionFarmRuntime(ai))
        UpdateCompanionFarming(ai, 0);
    if (!CompanionFarmRuntime(ai) || !IsCompanionFarming(ai))
        return false;
    return FarmingAction(ai).Execute(Event());
}
