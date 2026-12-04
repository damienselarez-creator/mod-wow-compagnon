#include "CompanionFarmDialogue.h"
#include "CompanionFarmObserver.h"
#include "CompanionGoalStore.h"
#include "CompanionFarmRegionPolicy.h"
#include "CompanionFarmTravelPolicy.h"
#include "CompanionFarmProjectPolicy.h"
#include "CompanionLootSources.h"
#include "CompanionProfessions.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <deque>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <vector>

using uint8 = uint8_t;
using uint32 = uint32_t;
using uint64 = uint64_t;
using Milliseconds = std::chrono::milliseconds;
constexpr int BOT_STATE_NON_COMBAT = 0, SKILL_SKINNING = 393, SKILL_MINING = 186, SKILL_HERBALISM = 182;
constexpr int GAMEOBJECT_TYPE_GUILD_BANK = 34;
struct GameObject { float x = 0; } bankObject;
struct VendorOffer { uint32 item = 0, ExtendedCost = 0, maxcount = 0; };
struct FactionTemplateEntry { };
struct ItemTemplate { uint32 ItemId = 0, BuyCount = 1; int64_t BuyPrice = 10; };
struct VendorItemData
{
    std::vector<VendorOffer> items;
    uint32 GetItemCount() const { return items.size(); }
    VendorOffer const* GetItem(uint32 slot) const { return &items[slot]; }
};
struct ObjectMgr
{
    VendorItemData goods;
    std::map<uint32, ItemTemplate> templates;
    VendorItemData const* GetNpcVendorItemList(uint32) const { return &goods; }
    ItemTemplate const* GetItemTemplate(uint32 item) const
    { auto found = templates.find(item); return found == templates.end() ? nullptr : &found->second; }
} objectMgr;
auto* sObjectMgr = &objectMgr;
struct ObjectGuid
{
    uint32 value = 0;
    bool operator==(ObjectGuid const&) const = default;
    bool IsEmpty() const { return !value; }
    uint32 GetCounter() const { return value; }
    void Clear() { value = 0; }
};
struct Creature
{
    ObjectGuid guid{70};
    VendorItemData goods;
    ObjectGuid GetGUID() const { return guid; }
    VendorItemData const* GetVendorItems() const { return &goods; }
    uint32 GetVendorItemCurrentCount(VendorOffer const* offer) const { return offer->maxcount; }
};
constexpr uint32 UNIT_NPC_FLAG_VENDOR = 128, NULL_BAG = 255, NULL_SLOT = 255;
constexpr int POWER_MANA = 0, SPELL_AURA_MOUNTED = 78, SPELL_AURA_MOD_REGEN = 84;
constexpr int SPELL_AURA_MOD_POWER_REGEN = 85;
constexpr int EQUIP_ERR_OK = 0;
using ItemPosCountVec = std::vector<int>;
struct EventMap
{
    uint64 now = 0;
    std::map<uint32, uint64> events;
    void Update(uint32 elapsed) { now += elapsed; }
    void RescheduleEvent(uint32 event, Milliseconds delay) { events[event] = now + delay.count(); }
    void CancelEvent(uint32 event) { events.erase(event); }
    uint32 ExecuteEvent()
    {
        for (auto const& [id, when] : events)
            if (when <= now) { events.erase(id); return id; }
        return 0;
    }
};
struct Map
{
    bool dungeon = false;
    bool IsDungeon() const { return dungeon; }
    uint32 GetZoneId(uint32, float, float, float) const { return 215; }
} maps[2];
struct Session
{
    bool logout = false;
    uint32 account = 1;
    uint32 vendor = 7;
    uint32 GetCurrentVendor() const { return vendor; }
    void SetCurrentVendor(uint32 value) { vendor = value; }
    bool IsLoggingOut() const { return logout; }
    uint32 GetAccountId() const { return account; }
};
struct Motion { int clears = 0; void Clear() { ++clears; } };
struct Group { };
struct Player;
struct PlayerbotAI;
struct Unit
{
    ObjectGuid guid;
    Unit* victim = nullptr;
    Player* owner = nullptr;
    bool combatWithBot = false;
    bool hostile = true;
    bool alive = true;
    float position = 0;
    bool IsAlive() const { return alive; }
    float GetCombatReach() const { return 1; }
    bool IsWithinDistInMap(Unit const* other, float radius) const
    { return std::abs(position - other->position) <= radius; }
    bool creature = true;
    Unit* ToCreature() { return creature ? this : nullptr; }
    bool IsHostileTo(Player*) const { return hostile; }
    ObjectGuid GetGUID() const { return guid; }
    Unit* GetVictim() { return victim; }
    Player* GetCharmerOrOwnerPlayerOrPlayerItself() { return owner; }
    bool IsInCombatWith(Player*) { return combatWithBot; }
};
std::vector<Unit*> nearbyUnits;
namespace Acore
{
    struct AnyUnfriendlyUnitInObjectRangeCheck
    {
        AnyUnfriendlyUnitInObjectRangeCheck(Unit*, Player*, float) { }
    };
    template<class Check> struct UnitListSearcher
    {
        std::list<Unit*>& targets;
        UnitListSearcher(Unit*, std::list<Unit*>& list, Check&) : targets(list) { }
    };
}
namespace Cell
{
    template<class Search> void VisitObjects(Unit*, Search& search, float)
    { for (Unit* unit : nearbyUnits) search.targets.push_back(unit); }
}
constexpr uint32 PLAYERSPELL_REMOVED = 1;
struct KnownSpell { uint32 State = 0; bool Active = true; };
struct Effect { uint32 ApplyAuraName = 0; int32_t MiscValue = 0; };
struct SpellInfo
{
    std::vector<Effect> effects;
    auto const& GetEffects() const { return effects; }
};
struct SpellMgr
{
    std::map<uint32, SpellInfo> spells;
    SpellMgr()
    {
        spells[2580].effects.push_back({45, 3});
        spells[2383].effects.push_back({45, 2});
        spells[1494].effects.push_back({44, 1});
    }
    SpellInfo const* GetSpellInfo(uint32 id) const
    { auto it = spells.find(id); return it == spells.end() ? nullptr : &it->second; }
} spellMgr;
auto* sSpellMgr = &spellMgr;
CompanionLootSourceIndex lootIndex;
bool CompanionLootSources::Has(CompanionLootSourceIndex::Kind kind, uint32 entry, uint32 item, bool)
{ return lootIndex.Has(kind, entry, item); }
struct Player : Unit
{
    PlayerbotAI* ai = nullptr;
    Session session;
    Group* group = nullptr;
    Motion motion;
    uint32 map = 0, zone = 85, phase = 1;
    uint32 m_homebindMapId = UINT32_MAX;
    float m_homebindX = 0, m_homebindY = 0, m_homebindZ = 0;
    float x = 50, y = 60, z = 10;
    bool world = true, alive = true, combat = false, teleport = false, taxi = false, skin = false;
    bool moving = false, canUseBank = true, canUseVendor = true, purchaseSucceeds = true;
    uint32 purchases = 0;
    uint32 guild = 1;
    std::map<uint32, uint32> skills, itemCounts;
    std::set<uint32> spells, auras;
    std::set<uint32> stackableItems;
    std::map<uint32, uint32> capacities;
    uint32 money = 1000;
    float discount = 1.0f;
    int CanUseItem(ItemTemplate const*) const { return EQUIP_ERR_OK; }
    float GetReputationPriceDiscount(Creature const*) const { return discount; }
    float GetReputationPriceDiscount(FactionTemplateEntry const*) const { return discount; }
    int CanStoreNewItem(uint32, uint32, ItemPosCountVec&, uint32 item, uint32 count,
        uint32* noSpace = nullptr) const
    {
        uint32 capacity = capacities.count(item) ? capacities.at(item) : stackableItems.count(item) ? UINT32_MAX : 0;
        if (noSpace) *noSpace = count > capacity ? count - capacity : 0;
        return capacity >= count ? EQUIP_ERR_OK : 1;
    }
    int stops = 0, interrupts = 0;
    float health = 100, mana = 100;
    int powerType = 1;
    bool mounted = false, foodAura = false, drinkAura = false;
    float GetHealthPct() const { return health; }
    float GetPowerPct(int) const { return mana; }
    int getPowerType() const { return powerType; }
    bool IsMounted() const { return mounted; }
    void RemoveAurasByType(int) { mounted = false; }
    bool HasAuraType(int type) const { return type == SPELL_AURA_MOD_REGEN ? foodAura : drinkAura; }
    bool IsInWorld() const { return world; }
    bool IsAlive() const { return alive; }
    bool IsInCombat() const { return combat; }
    bool IsBeingTeleported() const { return teleport; }
    bool IsInFlight() const { return taxi; }
    bool IsFlying() const { return false; }
    bool IsFalling() const { return false; }
    bool GetTransport() const { return false; }
    bool GetVehicle() const { return false; }
    bool InBattleground() const { return false; }
    Map* GetMap() const { return &maps[map]; }
    uint32 GetMapId() const { return map; }
    uint32 GetZoneId() const { return zone; }
    uint32 GetPhaseMask() const { return phase; }
    float GetPositionX() const { return x; }
    float GetPositionY() const { return y; }
    float GetPositionZ() const { return z; }
    float GetDistance(Player* other) const { return std::abs(x-other->x); }
    float GetDistance(GameObject* other) const { return std::abs(x-other->x); }
    Session* GetSession() { return &session; }
    Group* GetGroup() { return group; }
    std::string GetName() const { return "any-companion"; }
    bool HasSkill(int skill) const { return skill == SKILL_SKINNING && skin; }
    uint32 GetPureSkillValue(uint32 skill) { return skills[skill]; }
    uint32 GetPureMaxSkillValue(uint32) const { return 150; }
    uint32 GetGuildId() const { return guild; }
    uint32 GetMoney() const { return money; }
    uint32 GetSkillValue(uint32 skill) { return skills[skill]; }
    bool IsValidAttackTarget(Unit*) const { return true; }
    bool GetNPCIfCanInteractWith(ObjectGuid, int) const { return canUseVendor; }
    void BuyItemFromVendorSlot(ObjectGuid, uint32, uint32 item, uint8 quantity, uint32, uint32)
    { ++purchases; if (purchaseSucceeds) itemCounts[item] += quantity; }
    uint32 GetItemCount(uint32 item, bool) { return itemCounts[item]; }
    bool HasSpell(uint32 spell) const { return spells.count(spell); }
    bool HasAura(uint32 spell) const { return auras.count(spell); }
    std::map<uint32, KnownSpell*> GetSpellMap() const
    {
        static KnownSpell known;
        std::map<uint32, KnownSpell*> result;
        for (uint32 id : spells) result[id] = &known;
        return result;
    }
    bool isMoving() const { return moving; }
    bool IsNonMeleeSpellCast(bool) const { return false; }
    bool GetTradeData() const { return false; }
    bool GetGameObjectIfCanInteractWith(ObjectGuid, int) const { return canUseBank; }
    void StopMoving() { ++stops; }
    void InterruptNonMeleeSpells(bool) { ++interrupts; }
    Motion* GetMotionMaster() { return &motion; }
};
struct Item { uint32 count = 0; uint32 GetCount() const { return count; } };
struct LootObject { ObjectGuid guid; };
struct LootObjectStack { std::vector<ObjectGuid> removed; void Remove(ObjectGuid guid) { removed.push_back(guid); } };
template<class T> struct Value { T value{}; T Get() { return value; } void Set(T const& next) { value = next; } };
struct Context
{
    Value<LootObject> target;
    LootObjectStack stack;
    Value<LootObjectStack*> available{&stack};
    template<class T> auto GetValue(std::string const&)
    {
        if constexpr (std::is_same_v<T, LootObject>) return &target;
        else return &available;
    }
};
struct CompanionFarmingState;
struct PlayerbotAI
{
    Player bot, master;
    Group group;
    bool managed = true, companionErrands = true, movementAllowed = true;
    CompanionFarmObserverState farmObserver;
    Context context;
    std::vector<Item*> items;
    std::shared_ptr<CompanionFarmingState> runtime;
    int cancelled = 0, changed = 0, training = 0;
    int equips = 0, casts = 0;
    bool castAccepted = true;
    PlayerbotAI() { bot.ai = this; bot.group = master.group = &group; bot.guid.value = 2; bot.owner = &bot; }
    bool CanMove() const { return movementAllowed; }
    Player* GetBot() { return &bot; }
    Player* GetMaster() { return farmObserver.active ? &bot : &master; }
    Context* GetAiObjectContext() { return &context; }
    auto const& GetInventoryItems() { return items; }
    void ChangeStrategy(char const*, int) { ++changed; }
    bool CanCastSpell(uint32, Player*) const { return castAccepted; }
    bool CastSpell(uint32, Player*) { ++casts; return castAccepted; }
    void DoSpecificAction(char const*, auto, bool) { ++equips; }
    GameObject* GetGameObject(ObjectGuid) { return &bankObject; }
};
bool IsCompanionFarmObserver(PlayerbotAI* ai) { return ai && ai->farmObserver.active; }
bool IsCompanionInventoryManaged(PlayerbotAI* ai)
{
    return ai && (ai->managed || IsCompanionFarmObserver(ai));
}
std::shared_ptr<CompanionFarmingState>& CompanionFarmRuntime(PlayerbotAI* ai) { return ai->runtime; }
void CancelCompanionErrands(PlayerbotAI* ai) { ++ai->cancelled; }
void RequestCompanionTraining(PlayerbotAI* ai) { ++ai->training; }
void SetCompanionNarrativeFocus(ObjectGuid, char const*) { }
std::mutex goalsMutex;
CompanionGoalStore history;
uint64 Now() { return 1000; }
CompanionGoals::Book* Find(Player*, bool create = false)
{
    if (!history.Ready) return nullptr;
    auto found = history.Books.find("owner:bot");
    if (found != history.Books.end()) return &found->second;
    return create ? &history.Books["owner:bot"] : nullptr;
}
#define LOG_INFO(...) ((void)0)
void ObserveCompanionFarming(PlayerbotAI*, uint64_t, std::string const&, uint32_t = 0, uint32_t = 0);
#include "assignment.inc"
namespace
{
#include "farm_owner.inc"
#include "tracker_lookup.inc"
#include "carried.inc"
}
#include "state.inc"
#include "farm_helpers.inc"
#include "farm_update.inc"
struct Event { };
struct EatAction
{
    PlayerbotAI* ai;
    explicit EatAction(PlayerbotAI* value) : ai(value) { }
    bool isPossible() const { return ai->bot.itemCounts[1000] > 0; }
    bool isUseful() const { return ai->bot.health < 100; }
    bool Execute(Event) { --ai->bot.itemCounts[1000]; ai->bot.foodAura = true; return true; }
};
struct DrinkAction
{
    PlayerbotAI* ai;
    explicit DrinkAction(PlayerbotAI* value) : ai(value) { }
    bool isPossible() const { return ai->bot.itemCounts[1001] > 0; }
    bool isUseful() const { return ai->bot.mana < 100; }
    bool Execute(Event) { --ai->bot.itemCounts[1001]; ai->bot.drinkAura = true; return true; }
};
bool CompanionGoalPermitted(PlayerbotAI*, CompanionGoals::Domain) { return true; }
bool CompanionGoalAllowed(PlayerbotAI*, CompanionGoals::Domain) { return true; }
bool ServiceCompanionInventoryAt(PlayerbotAI*, Creature*, uint32) { return false; }
std::deque<CompanionProfessionPlan> proposedPlans;
std::vector<std::pair<uint32, uint32>> planRequests;
void RestoreCompanionProfessionDefaults(PlayerbotAI*) { }
CompanionProfessionPlan PlanCompanionProfession(PlayerbotAI*, std::set<uint32_t> const&,
    uint32_t preferred, std::function<double(uint32_t)> const&, uint32_t quantity, bool progression)
{
    assert(progression && !proposedPlans.empty());
    planRequests.emplace_back(preferred, quantity);
    auto next = proposedPlans.front(); proposedPlans.pop_front();
    return next;
}
struct FarmWorkFixture
{
    PlayerbotAI* botAI;
    Player* bot;
    CompanionFarmingState& state;
    bool usefulNode = false, survey = false, room = true;
    bool safe = true;
    bool Safe(Player*) const { return safe; }
    std::vector<std::string> decisions;
    bool HasRoom(Player*) const { return room; }
    bool Needed(FarmSource const& source) const { return source.loot == 99; }
    bool SelectInventoryService() { decisions.push_back("inventory"); return false; }
    bool SelectBank() { decisions.push_back("bank"); return false; }
    bool SelectSupply() { decisions.push_back("supply"); return false; }
    bool SelectDefenceLoot() { decisions.push_back("defence"); return false; }
    bool SelectHunt() { decisions.push_back("hunt"); return false; }
    bool SelectVisible()
    {
        decisions.push_back("visible");
        if (usefulNode)
        {
            state.selected = true;
            state.source.kind = SourceKind::Deposit;
            state.source.loot = 99;
        }
        return usefulNode;
    }
    bool SelectSurvey()
    {
        decisions.push_back("survey");
        if (survey)
        {
            state.selected = true;
            state.source.kind = SourceKind::Survey;
        }
        return survey;
    }
    bool SelectWork()
    {
        decisions.push_back("work");
        if (!state.plan.next)
            return false;
        state.selected = true;
        state.source.kind = SourceKind::Workshop;
        state.craftSpell = state.plan.next;
        return true;
    }
    bool Wait(char const*, char const*, char const*) { decisions.push_back("wait"); return true; }
#include "work_selection.inc"
#include "work_finish.inc"
    bool CanSkin(FarmSource const& source) const { return source.skin != 0; }
#include "source_cost.inc"
#include "recovery.inc"
#include "project_refresh.inc"
    struct Purchase { uint32 item = 0, slot = 0, batches = 0; } purchase;
    uint32 failures = 0;
    Purchase ChooseSupply(VendorItemData const*, Creature*) { return purchase; }
    bool Reject(char const*) { ++failures; return true; }
#include "supply_buy.inc"
#include "tracking.inc"
};
struct FarmSurveyFixture
{
    PlayerbotAI* botAI;
    Player* bot;
    CompanionFarmingState& state;
    CompanionFarm::Assignment assignment;
    void Start(FarmSource const& source)
    {
        state.source = source;
        state.selected = true;
    }
#include "territory_selection.inc"
};
struct FarmSupplyFixture
{
    PlayerbotAI* botAI;
    Player* bot;
    CompanionFarmingState& state;
    double SourceCost(uint32) const { return 30; }
#include "supply_quote.inc"
};
struct Enabled { bool load() const { return true; } } enabled;
int bankBlockedReports = 0;
bool BankAccess(PlayerbotAI* ai, uint64 _farmRevision)
{
    Player* player = ai->GetBot();
    Player* master = ai->GetMaster();
    ObjectGuid _bank{9};
    auto blocked = [](char const*) { ++bankBlockedReports; return false; };
#include "bank_access.inc"
    return true;
}

struct PBC_EventItem { std::vector<uint32> respondingChars, silentCharGuids; };
enum class PBC_LogLevel { PBC_DEBUG };
#define PBC_Log(...) ((void)0)
#define GET_PLAYERBOT_AI(player) ((player)->ai)
std::vector<Player*> groupBots;
std::vector<Player*> PBC_FindGroupBots(Player*) { return groupBots; }
bool PBC_IsActiveSelfbot(Player*) { return false; }
std::mt19937 rng;
auto& PBC_GetRNG() { return rng; }
bool PBC_RollChance(uint32 chance) { return chance == 100; }
uint32 PBC_SnapshotCharacter(Player* player) { return player->GetGUID().GetCounter(); }
void PBC_RollBotsWithPenalty(PBC_EventItem& event, std::vector<Player*> const& bots, uint32 chance, char const*)
{
    for (Player* bot : bots)
        if (PBC_RollChance(chance)) event.respondingChars.push_back(bot->GetGUID().GetCounter());
}
#include "reactions.inc"

int main(int argc, char** argv)
{
    assert(argc == 2);
    using namespace CompanionFarm;
    for (auto text : {"Scrootch, va farmer", "va farmer de ton cote", "peux-tu aller farmer ?",
        "go farm on your own", "tu peux aller récolter seul ?"})
        assert(Parse(text) == Intent::Start);
    for (auto text : {"reviens avec moi", "rejoins-moi", "suis-moi", "on repart à l'aventure", "stop farming"})
        assert(Parse(text) == Intent::Return);
    for (auto text : {"ne va pas farmer", "ne reviens pas", "si tu reviens", "pourquoi farmer ?",
        "comment tu reviens ?", "il dit \"reviens\"", "tu pourrais peut-être aller farmer",
        "quand vas tu farmer ?", "tu vas farmer ?"})
        assert(Parse(text) == Intent::None);

    assert(Parse("how is the farming ?") == Intent::Status);
    assert(ResourceScore(500, false, 75, 75, 0, 15) < ResourceScore(100, false, 75, 1, 0, 15));
    assert(ResourceScore(1000, true, 75, 1, 0, 15) < ResourceScore(100, false, 75, 75, 0, 15));
    assert(ResourceScore(100, false, 0, 0, 15, 15) < ResourceScore(100, false, 0, 0, 5, 15));
    assert(ResourceScore(100, false, 75, 50, 0, 15) < ResourceScore(2000, false, 75, 50, 0, 15));
    assert(SupplyBatches(0, 40, 1, 10, 10000, 100, 100) == 20);
    assert(SupplyBatches(20, 40, 1, 10, 10000, 100, 100) == 20);
    assert(SupplyBatches(21, 40, 1, 10, 10000, 100, 100) == 19);
    assert(SupplyBatches(39, 40, 5, 10, 10000, 100, 100) == 1);
    assert(SupplyBatches(0, 40, 5, 10, 119, 100, 100) == 1);
    assert(SupplyBatches(0, 40, 5, 10, 109, 100, 100) == 0);
    assert(SupplyBatches(0, 40, 5, 10, 10000, 100, 4) == 0);
    assert(SupplyBatches(40, 40, 1, 0, 100, 100, 100) == 0);
    assert(SupplyBatches(0, UINT32_MAX, 1, 0, 100, 100, UINT32_MAX) == 20);
    assert(SupplyBatches(0, 40, 1, UINT32_MAX, UINT32_MAX, 1, 100) == 0);
    assert(SupplyBatches(0, 40, 0, 1, 100, 0, 100) == 0);
    assert(SupplyBatches(0, 40, 21, 1, 100, 0, 100) == 0);

    auto path = std::filesystem::absolute(argv[1]);
    std::filesystem::remove(path);
    assert(history.Load(path));
    // Exercise the same assignment/update/bank code alone without saving the observation order.
    PlayerbotAI observer;
    observer.managed = false;
    observer.bot.group = nullptr;
    observer.farmObserver.active = true;
    observer.farmObserver.assignment.revision = uint64(10) << 32;
    auto observedOrder = GetCompanionFarmAssignment(&observer);
    observedOrder.mode = Mode::Working;
    observedOrder.status = "start_requested";
    assert(SetCompanionFarmAssignment(&observer, observedOrder));
    assert(!SetCompanionFarmAssignment(&observer, observedOrder));
    assert(history.Books.empty() && !history.Dirty);
    UpdateCompanionFarming(&observer, 1000);
    auto firstRevision = GetCompanionFarmAssignment(&observer).revision;
    assert(IsCompanionFarming(&observer) && observer.runtime && FarmOwner(&observer));
    assert(GetCompanionFarmAssignment(&observer).status == "searching");
    ObserveCompanionFarming(&observer, firstRevision, "harvest_confirmed", 7, 85);
    assert(GetCompanionFarmAssignment(&observer).harvested == 7);
    assert(history.Books.empty() && !history.Dirty);
    assert(BankAccess(&observer, firstRevision));
    observer.bot.canUseBank = false;
    assert(!BankAccess(&observer, firstRevision));
    observer.bot.canUseBank = true;
    observer.farmObserver.assignment.revision = uint64(11) << 32;
    int blockedBefore = bankBlockedReports;
    assert(!BankAccess(&observer, firstRevision));
    assert(bankBlockedReports == blockedBefore); // Do not finish or observe a replacement assignment.
    observer.farmObserver.active = false;
    assert(!IsCompanionInventoryManaged(&observer) && !FarmOwner(&observer));
    assert(GetCompanionFarmAssignment(&observer).mode == Mode::Follow);
    assert(history.Books.empty());

    PlayerbotAI ai;
    Find(&ai.bot, true)->Apply(CompanionGoals::Domain::Gathering, CompanionGoals::Directive::Forbid, 900);
    auto order = GetCompanionFarmAssignment(&ai);
    order.mode = Mode::Working;
    order.status = "start_requested";
    assert(SetCompanionFarmAssignment(&ai, order));
    assert(Find(&ai.bot)->Permitted(CompanionGoals::Domain::Gathering, 1000));
    assert(!SetCompanionFarmAssignment(&ai, order)); // A stale order cannot overwrite a new one.
    CompanionGoalStore restart;
    assert(restart.Load(path));
    assert(restart.Books.at("owner:bot").farming.status == "start_requested");
    ai.bot.combat = true;
    UpdateCompanionFarming(&ai, 1000);
    assert(GetCompanionFarmAssignment(&ai).status == "awaiting_safe_start");
    ai.bot.combat = false;
    UpdateCompanionFarming(&ai, 1000);
    auto assigned = GetCompanionFarmAssignment(&ai);
    assert(assigned.map == 0 && assigned.zone == 85 && assigned.x == 50 && assigned.status == "searching");
    ObserveCompanionFarming(&ai, assigned.revision, "destination_selected", 0, 3433);
    assert(GetCompanionFarmAssignment(&ai).destinationZone == 3433);
    ai.master.map = 1;
    ai.master.x = 9000;
    ai.master.combat = true;
    UpdateCompanionFarming(&ai, 1000);
    assert(IsCompanionFarming(&ai)); // Owner distance, map and combat do not cancel the job.
    ai.runtime->observedMoney = 999;
    auto vendorKey = uint64(SourceKind::Vendor) << 32;
    auto resourceKey = uint64(SourceKind::Deposit) << 32 | 1;
    ai.runtime->rejected = {vendorKey, resourceKey};
    UpdateCompanionFarming(&ai, 0);
    assert(!ai.runtime->rejected.count(vendorKey) && ai.runtime->rejected.count(resourceKey));
    assert(BankAccess(&ai, GetCompanionFarmAssignment(&ai).revision));
    ai.bot.canUseBank = false;
    assert(!BankAccess(&ai, GetCompanionFarmAssignment(&ai).revision));
    ai.bot.canUseBank = true;
    groupBots = {&ai.bot};
    PBC_EventItem quest;
    assert(!PBC_RollGroupBotsIntoEvent(quest, &ai.master, 100, "quest", true));
    assert(quest.respondingChars.empty()); // A detached worker does not comment on the owner's quests.
    ai.master.world = false;
    ai.master.teleport = true;
    UpdateCompanionFarming(&ai, 1000);
    assert(IsCompanionFarming(&ai)); // Loading a new map is not owner logout.
    ai.master.world = true;
    ai.master.teleport = false;
    ai.runtime->selected = true;
    ai.runtime->target.value = 21;
    ai.runtime->events.RescheduleEvent(Progress, Milliseconds(1));
    ai.bot.combat = true;
    UpdateCompanionFarming(&ai, 1);
    assert(ai.runtime->selected); // A fight suspends the travel watchdog.
    ai.bot.combat = false;
    UpdateCompanionFarming(&ai, 30000);
    assert(ai.runtime->selected && ai.runtime->ready && ai.runtime->planDue && ai.runtime->trackingDue);
    UpdateCompanionFarming(&ai, 30000);
    assert(!ai.runtime->selected && ai.runtime->target.IsEmpty());
    Unit neutral, attacker;
    neutral.guid.value = 9;
    attacker.guid.value = 10;
    attacker.victim = &ai.bot;
    assert(!CompanionFarmAttackAllowed(&ai, &neutral));
    assert(CompanionFarmAttackAllowed(&ai, &attacker));
    auto& state = *ai.runtime;
    state.target = neutral.guid;
    assert(!CompanionFarmAttackAllowed(&ai, &neutral)); // A selected target never authorizes an attack.
    assert(TrackingMatches(SKILL_MINING, 0, 45, 3));
    assert(!TrackingMatches(SKILL_MINING, 0, 44, 3));
    assert(TrackingMatches(393, 1, 44, 1));
    assert(!TrackingMatches(197, 0, 44, 7)); // No invented cloth tracking spell.
    assert(HuntSafe(21, 20, 0, 90, 90, false, false, false));
    assert(!HuntSafe(21, 22, 0, 90, 90, false, false, false));
    assert(!HuntSafe(21, 20, 1, 90, 90, false, false, false));
    assert(!HuntSafe(21, 20, 0, 50, 90, false, false, false));
    assert(!HuntSafe(21, 20, 0, 90, 20, false, false, false));
    assert(!HuntSafe(21, 20, 0, 90, 90, true, false, false));
    state.project = 502;
    state.source.kind = SourceKind::Creature;
    state.source.hunt = true;
    state.source.loot = 100;
    state.materialTargets[2592] = 2;
    state.selected = true;
    lootIndex.Add(CompanionLootSourceIndex::Kind::Creature, 100, {2592, 0, 100, false, 1, 0, 1});
    assert(CompanionFarmAttackAllowed(&ai, &neutral));
    nearbyUnits = {&neutral};
    assert(CompanionFarmAreaAttackAllowed(&ai, &ai.bot, 5));
    Unit otherNeutral; otherNeutral.guid.value = 11;
    nearbyUnits.push_back(&otherNeutral);
    assert(!CompanionFarmAreaAttackAllowed(&ai, &ai.bot, 5)); // Neutral bystanders are protected too.
    otherNeutral.position = 20;
    assert(CompanionFarmAreaAttackAllowed(&ai, &ai.bot, 5));
    otherNeutral.position = 0; otherNeutral.alive = false;
    assert(CompanionFarmAreaAttackAllowed(&ai, &ai.bot, 5));
    nearbyUnits.clear();
    ai.bot.itemCounts[2592] = 2;
    assert(!CompanionFarmAttackAllowed(&ai, &neutral)); // Stop hunting at the project quantity.
    ai.bot.itemCounts.clear();
    neutral.creature = false;
    assert(!CompanionFarmAttackAllowed(&ai, &neutral)); // A player is never a material target.
    neutral.creature = true;
    state.project = 0;
    state.source.hunt = false;
    state.materialTargets.clear();
    state.source.kind = SourceKind::Deposit;
    state.selected = state.awaitingLoot = true;
    state.before = 3;
    Item materials{5};
    ai.items = {&materials};
    assert(FinishCompanionFarmLoot(&ai, neutral.guid));
    assert(GetCompanionFarmAssignment(&ai).harvested == 1 && !state.selected);
    state.target = neutral.guid;
    state.selected = state.awaitingLoot = true;
    state.before = 5;
    assert(FinishCompanionFarmLoot(&ai, neutral.guid));
    assert(GetCompanionFarmAssignment(&ai).harvested == 1); // A visit is not a successful harvest.
    state.source.kind = SourceKind::Creature;
    state.source.skin = 20;
    state.source.skill = SKILL_SKINNING;
    ai.bot.skin = true;
    state.target = neutral.guid;
    state.selected = state.awaitingLoot = true;
    assert(FinishCompanionFarmLoot(&ai, neutral.guid));
    assert(state.corpseLooted && state.selected && !state.awaitingLoot);
    state.skinning = state.awaitingLoot = true;
    materials.count = 6;
    assert(FinishCompanionFarmLoot(&ai, neutral.guid));
    assert(!state.selected && GetCompanionFarmAssignment(&ai).harvested == 2);

    FarmWorkFixture work{&ai, &ai.bot, state};
    CompanionProfessionPlan project;
    project.root = 502; project.skill = 164; project.quantity = 7; project.missing[2770] = 5;
    state.project = 502; state.batchRemaining = 7; state.planDue = true;
    proposedPlans.push_back(project);
    work.RefreshPlan();
    assert(state.project == 502 && state.batchRemaining == 7 && state.materialTargets[2770] == 5);
    assert(planRequests.back() == std::make_pair(502u, 7u));
    project.root = 600;
    proposedPlans.push_back(project);
    project.quantity = 10;
    proposedPlans.push_back(project);
    state.planDue = true;
    work.RefreshPlan();
    assert(state.project == 600 && state.batchRemaining == 10 && state.plan.quantity == 10);
    assert(planRequests.back() == std::make_pair(0u, 10u)); // A new recipe starts a fresh batch.
    proposedPlans.push_back({}); proposedPlans.push_back({}); state.planDue = true;
    work.RefreshPlan();
    assert(!state.project && !state.batchRemaining);

    ai.bot.spells.insert(2580);
    state.trackingDue = true;
    state.region.skill = state.source.skill = SKILL_MINING;
    assert(work.EnsureTracking() && ai.casts == 1);
    state.trackingDue = true;
    ai.bot.auras.insert(2580);
    assert(!work.EnsureTracking() && ai.casts == 1); // No repeated cast of an active tracking aura.
    assert(FindFarmTracker(&ai.bot, SKILL_MINING, 1) == 0);
    ai.bot.spells.insert(1494);
    assert(FindFarmTracker(&ai.bot, SKILL_MINING, 1) == 1494);
    assert(FindFarmTracker(&ai.bot, 197, 0) == 0);
    state.craftSpell = 2657;
    state.craftSkill = SKILL_MINING;
    state.skillBefore = 7;
    ai.bot.skills[SKILL_MINING] = 8;
    state.craftOutput = 2840;
    state.craftBefore = 0;
    state.craftIntermediate = true;
    state.craftPrimary = true;
    ai.bot.itemCounts[2840] = 1;
    assert(work.FinishCraft());
    assert(state.actions == 1 && state.products == 0 && state.lastSkillAfter == 8 && ai.equips == 1);
    assert(state.lastSkillBefore == 7 && GetCompanionFarmAssignment(&ai).status == "craft_confirmed");
    state.craftBefore = 1;
    state.craftSpell = 2657;
    assert(work.FinishCraft());
    assert(state.actions == 1 && state.rejectedCrafts.count(2657)); // Refused cast creates no success.

    assert(ProgressRecipe(14, 75, 15, 55));
    assert(ProgressRecipe(34, 75, 15, 55));
    assert(!ProgressRecipe(35, 75, 15, 55));
    assert(!ProgressRecipe(55, 75, 15, 55));
    assert(!ProgressRecipe(75, 75, 75, 150));
    state.project = 502;
    state.batchRemaining = 2;
    state.craftIntermediate = false;
    state.craftSpell = 502;
    state.craftBefore = 1;
    ai.bot.itemCounts[2840] = 2;
    assert(work.FinishCraft() && state.batchRemaining == 1 && state.project == 502);
    state.craftBefore = 2;
    ai.bot.itemCounts[2840] = 3;
    assert(work.FinishCraft() && !state.batchRemaining && !state.project && state.completedBatches == 1);

    Creature vendor;
    work.purchase = {2320, 4, 3};
    assert(work.BuyMaterials(&vendor));
    assert(ai.bot.itemCounts[2320] == 3 && ai.bot.purchases == 1 && ai.bot.session.vendor == 7);
    assert(GetCompanionFarmAssignment(&ai).status == "profession_material_purchase_confirmed");
    ai.bot.purchaseSucceeds = false;
    assert(work.BuyMaterials(&vendor));
    assert(work.failures == 1 && ai.bot.itemCounts[2320] == 3 && ai.bot.session.vendor == 7);
    ai.bot.canUseVendor = false;
    assert(work.BuyMaterials(&vendor));
    assert(ai.bot.purchases == 2 && work.failures == 2);
    ai.bot.canUseVendor = true;
    work.purchase = {2320, 4, 0};
    assert(work.BuyMaterials(&vendor));
    assert(ai.bot.purchases == 2 && work.failures == 3); // Never send a zero-quantity native purchase.

    state.target = neutral.guid;
    state.selected = state.awaitingLoot = true;
    ai.context.target.value.guid = neutral.guid;
    auto recall = GetCompanionFarmAssignment(&ai);
    recall.mode = Mode::Returning;
    recall.status = "return_requested";
    assert(SetCompanionFarmAssignment(&ai, recall));
    assert(!BankAccess(&ai, recall.revision)); // A queued independent visit cannot survive the recall.
    assert(restart.Load(path));
    assert(restart.Books.at("owner:bot").farming.mode == Mode::Returning);
    assert(restart.Books.at("owner:bot").farming.destinationZone == 3433);
    ObserveCompanionFarming(&ai, assigned.revision, "stale_gathering", 10);
    assert(GetCompanionFarmAssignment(&ai).status == "return_requested");
    assert(!IsCompanionFarmLoot(&ai, neutral.guid));
    UpdateCompanionFarming(&ai, 1000);
    assert(IsCompanionReturningFromFarm(&ai));
    assert(ai.bot.interrupts == 1 && ai.context.target.value.guid.IsEmpty());
    assert(!ai.runtime->selected && ai.changed == 2);
    ai.master.map = 0;
    ai.master.x = ai.bot.x;
    ai.master.phase = 2;
    UpdateCompanionFarming(&ai, 1000);
    assert(IsCompanionReturningFromFarm(&ai));
    ai.master.phase = 1;
    ai.bot.combat = true;
    UpdateCompanionFarming(&ai, 1000);
    assert(IsCompanionReturningFromFarm(&ai));
    ai.bot.combat = false;
    UpdateCompanionFarming(&ai, 1000);
    assert(GetCompanionFarmAssignment(&ai).mode == Mode::Follow);
    assert(GetCompanionFarmAssignment(&ai).status == "returned");
    assert(PBC_RollGroupBotsIntoEvent(quest, &ai.master, 100, "quest", true));
    assert(quest.respondingChars.size() == 1);
    UpdateCompanionFarming(&ai, 1000);
    assert(!ai.runtime);

    auto oldPath = history.Path;
    history.Path = path / "missing-directory/history.json";
    order = GetCompanionFarmAssignment(&ai);
    order.mode = Mode::Working;
    order.status = "start_requested";
    assert(!SetCompanionFarmAssignment(&ai, order));
    assert(!IsCompanionFarming(&ai)); // Failed persistence never starts an unrecorded job.
    history.Path = oldPath;
    assert(SetCompanionFarmAssignment(&ai, order));
    UpdateCompanionFarming(&ai, 0);
    ai.master.group = nullptr;
    UpdateCompanionFarming(&ai, 0);
    assert(!IsCompanionFarming(&ai) && !ai.runtime);

    assert(history.Save());
    auto json = pbc_json::parse(std::ifstream(path));
    auto legacy = json;
    legacy["characters"]["owner:bot"].erase("farming");
    std::ofstream(path) << legacy.dump();
    assert(restart.Load(path));
    assert(restart.Books.at("owner:bot").farming.mode == Mode::Follow);
    json["characters"]["owner:bot"]["farming"][0] = uint32(1);
    json["characters"]["owner:bot"]["farming"][6] = "gathering";
    std::ofstream(path) << json.dump();
    assert(restart.Load(path));
    assert(restart.Books.at("owner:bot").farming.status == "restart_revalidate");
    json["characters"]["owner:bot"]["farming"][3] = 200000;
    std::ofstream(path) << json.dump();
    assert(!restart.Load(path) && restart.Books.empty());
    json["characters"]["owner:bot"]["farming"][3] = 50;
    json["characters"]["owner:bot"]["farming"][0] = uint32(8);
    std::ofstream(path) << json.dump();
    assert(!restart.Load(path));
    std::filesystem::remove(path);
    PlayerbotAI selectionAI;
    selectionAI.runtime = std::make_shared<CompanionFarmingState>();
    auto& selection = *selectionAI.runtime;
    selection.project = 2662;
    selection.plan.next = selection.craftSpell = 2657;
    selection.materialTargets = {{2770, 40}};
    selectionAI.bot.itemCounts[2770] = 7;
    selection.sources.push_back({SourceKind::Deposit, 1, 99});
    selection.selected = true;
    selection.source.kind = SourceKind::Workshop;
    selectionAI.castAccepted = false;
    FarmWorkFixture choice{&selectionAI, &selectionAI.bot, selection};
    choice.usefulNode = true;
    assert(choice.CollectingMaterials());
    assert(!choice.PrepareDestination());
    assert(selection.selected && selection.source.kind == SourceKind::Deposit);
    assert(std::count(choice.decisions.begin(), choice.decisions.end(), "work") == 0);
    assert(std::count(choice.decisions.begin(), choice.decisions.end(), "visible") == 1);
    assert(!choice.PrepareDestination()); // Existing ore does not interrupt collecting the rest of the batch.
    assert(std::count(choice.decisions.begin(), choice.decisions.end(), "work") == 0);
    selectionAI.bot.itemCounts[2770] = 40;
    assert(!choice.CollectingMaterials());
    assert(choice.PrepareDestination());
    assert(selection.source.kind == SourceKind::Workshop);
    assert(std::count(choice.decisions.begin(), choice.decisions.end(), "work") == 1);
    selectionAI.bot.itemCounts[2770] = 7;
    selectionAI.castAccepted = true;
    choice.decisions.clear();
    assert(!choice.PrepareDestination()); // Transforming at an already accessible focus needs no separate journey.
    assert(selection.selected && selection.source.kind == SourceKind::Workshop && choice.decisions.empty());

    PlayerbotAI relocated;
    relocated.farmObserver.active = true;
    relocated.farmObserver.assignment.mode = Mode::Working;
    relocated.farmObserver.assignment.status = "searching";
    relocated.farmObserver.assignment.revision = uint64(30) << 32;
    relocated.runtime = std::make_shared<CompanionFarmingState>();
    relocated.runtime->revision = relocated.farmObserver.assignment.revision;
    relocated.runtime->position.Observe(0, 0, 0, 0);
    relocated.runtime->selected = relocated.runtime->indexed = true;
    relocated.runtime->region.zone = 130;
    relocated.bot.x = 2000;
    UpdateCompanionFarming(&relocated, 1000);
    assert(!relocated.runtime->selected && !relocated.runtime->indexed && relocated.runtime->region.zone == 0);
    assert(GetCompanionFarmAssignment(&relocated).status == "farm_position_changed");

    PlayerbotAI territorial;
    territorial.runtime = std::make_shared<CompanionFarmingState>();
    auto& territory = *territorial.runtime;
    territorial.bot.zone = 17;
    territorial.bot.m_homebindMapId = 0;
    territory.originZone = 215;
    for (uint32 index = 0; index < 20; ++index)
    {
        FarmSource source{SourceKind::Deposit, index + 1, 99, 0, float(index) * 100, 0, 0, 186, 1};
        source.zone = index < 5 ? 215 : 17;
        territory.sources.push_back(source);
        territory.sites.push_back({source.Key(), source.zone, 186, 3, source.x, source.y, source.z});
    }
    FarmSurveyFixture geography{&territorial, &territorial.bot, territory};
    assert(geography.SelectSurvey());
    assert(territory.region.zone == 215 && territory.source.zone == 215);
    for (auto const& site : territory.sites)
        if (site.zone == 215)
            territory.visited.insert(SurveyCell(site.x, site.y));
    territory.selected = false;
    assert(!geography.SelectSurvey());
    assert(territory.region.zone == 215 && territory.territoryExhausted && !territory.selected);
    for (auto& site : territory.sites)
        if (site.zone == 215)
            site.tier = 0; // A newly required component genuinely absent at home permits migration.
    assert(geography.SelectSurvey());
    assert(territory.region.zone == 17 && territory.source.zone == 17 && territory.awayForResources);

    PlayerbotAI recoveryAI;
    recoveryAI.runtime = std::make_shared<CompanionFarmingState>();
    auto& recovery = *recoveryAI.runtime;
    FarmWorkFixture recoveryWork{&recoveryAI, &recoveryAI.bot, recovery};
    recovery.selected = true;
    recovery.target = {600};
    recovery.project = 502;
    recovery.batchRemaining = 8;
    recoveryAI.bot.health = 50;
    recoveryAI.bot.mounted = true;
    recoveryAI.bot.itemCounts[1000] = 2;
    assert(recoveryWork.Recover() && recovery.recovering && !recoveryAI.bot.mounted);
    assert(recoveryAI.bot.foodAura && recoveryAI.bot.itemCounts[1000] == 1);
    assert(recoveryWork.Recover() && recoveryAI.bot.itemCounts[1000] == 1);
    recoveryAI.bot.health = 75;
    assert(recoveryWork.Recover()); // Hysteresis prevents an early restart after every small regeneration tick.
    recoveryAI.bot.health = 90;
    assert(!recoveryWork.Recover() && !recovery.recovering);
    assert(recovery.project == 502 && recovery.batchRemaining == 8 && recovery.target.value == 600);
    recoveryAI.bot.powerType = POWER_MANA;
    recoveryAI.bot.mana = 20;
    recoveryAI.bot.itemCounts[1001] = 2;
    assert(recoveryWork.Recover() && recoveryAI.bot.itemCounts[1001] == 1);
    assert(recoveryWork.Recover() && recoveryAI.bot.itemCounts[1001] == 1);
    recoveryAI.bot.mana = 69;
    assert(recoveryWork.Recover());
    recoveryAI.bot.mana = 70;
    assert(!recoveryWork.Recover());
    recoveryAI.bot.powerType = 1;
    recoveryAI.bot.mana = 0;
    assert(!recoveryWork.Recover()); // Rage and energy users never wait for mana.
    recoveryAI.bot.health = 30;
    recoveryWork.safe = false;
    assert(!recoveryWork.Recover() && !recovery.recovering); // Do not start eating next to a threat.
    recoveryWork.safe = true;
    recoveryAI.bot.foodAura = false;
    recoveryAI.bot.itemCounts[1000] = 0;
    assert(recoveryWork.Recover() && !recoveryAI.bot.foodAura); // No free food or invented healing.

    recovery.sources.push_back({SourceKind::Deposit, 9, 555});
    lootIndex.Add(CompanionLootSourceIndex::Kind::Gameobject, 555, {2770, 0, 100, false, 1, 0, 1});
    recovery.rejected.insert(recovery.sources.front().Key());
    assert(recoveryWork.SourceCost(2770) == 10); // A temporarily inaccessible node does not invalidate a recipe.
    recovery.facilities.push_back({SourceKind::Vendor, 5});
    recovery.rejected.insert(recovery.facilities.front().Key());
    objectMgr.goods.items.push_back({2320, 0});
    assert(recoveryWork.SourceCost(2320) == 30);
    assert(recoveryWork.SourceCost(9999) < 0); // Unknown components remain impossible.

    recovery.selected = false;
    recovery.plan.next = 0;
    recovery.sources.clear();
    recovery.supplyShortfall = 500;
    recoveryWork.decisions.clear();
    assert(recoveryWork.PrepareDestination());
    assert(recoveryWork.decisions.back() == "wait" && recovery.project == 502 && recovery.batchRemaining == 8);
    recovery.materialTargets = {{2770, 40}};
    recoveryWork.room = false;
    recoveryAI.bot.itemCounts[2770] = 7;
    assert(!recoveryWork.GatheringRoom());
    recoveryAI.bot.stackableItems.insert(2770);
    assert(recoveryWork.GatheringRoom()); // A needed stack can grow without an empty general bag slot.
    recoveryAI.bot.itemCounts[2770] = 40;
    assert(!recoveryWork.GatheringRoom()); // An already complete material stack is not remaining capacity.
    recovery.materialTargets = {{2320, 40}};
    recoveryAI.bot.stackableItems.insert(2320);
    assert(!recoveryWork.GatheringRoom()); // Room in a vendor-only supply stack cannot justify more gathering.

    FarmSupplyFixture supplyWork{&recoveryAI, &recoveryAI.bot, recovery};
    objectMgr.templates[2320] = {2320, 1, 10};
    recovery.materialTargets = {{2320, 40}};
    recovery.reserve = 100;
    recoveryAI.bot.money = 10000;
    recoveryAI.bot.itemCounts[2320] = 20;
    recoveryAI.bot.capacities[2320] = 100;
    auto quote = supplyWork.ChooseSupply(&objectMgr.goods);
    assert(quote.item == 2320 && quote.batches == 20 && !quote.shortfall);
    recoveryAI.bot.capacities[2320] = 3;
    quote = supplyWork.ChooseSupply(&objectMgr.goods);
    assert(quote.batches == 3); // Buy what fits, including a nearly complete existing stack.
    recoveryAI.bot.capacities[2320] = 0;
    assert(!supplyWork.ChooseSupply(&objectMgr.goods).item);
    recoveryAI.bot.capacities[2320] = 100;
    recoveryAI.bot.money = 105;
    quote = supplyWork.ChooseSupply(&objectMgr.goods);
    assert(quote.item == 2320 && !quote.batches && quote.shortfall == 5);
    recoveryAI.bot.money = 110;
    quote = supplyWork.ChooseSupply(&objectMgr.goods);
    assert(quote.batches == 1 && !quote.shortfall);
    recoveryAI.bot.money = 108;
    recoveryAI.bot.discount = 0.8f;
    FactionTemplateEntry faction;
    quote = supplyWork.ChooseSupply(&objectMgr.goods, nullptr, &faction);
    assert(quote.batches == 1); // Forecast uses the same reputation discount as the visit.
    objectMgr.templates[2320].BuyCount = 5;
    recoveryAI.bot.money = 10000;
    recoveryAI.bot.capacities[2320] = 3;
    assert(!supplyWork.ChooseSupply(&objectMgr.goods).batches); // Never split a vendor's native pack.
    objectMgr.goods.items.front().ExtendedCost = 1;
    assert(!supplyWork.ChooseSupply(&objectMgr.goods).item);

    std::cout << "PASS: actual assignment persistence, safe start, independent work, native loot confirmation and recall\n";
}
