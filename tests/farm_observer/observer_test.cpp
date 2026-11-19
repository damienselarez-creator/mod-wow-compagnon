#include "CompanionFarmObserver.h"
#include <atomic>
#include <cassert>
#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using uint32 = uint32_t;
using BotCheatMask = uint32_t;
constexpr uint32 SEC_GAMEMASTER = 2;
struct Config
{
    int32_t selfBotLevel = 2;
    BotCheatMask botCheatMask = 1;
} sPlayerbotAIConfig;
constexpr int BOT_STATE_NON_COMBAT = 1, BOT_STATE_COMBAT = 0;
inline bool SelfbotManualSessionAllowed(bool headless, bool socketOpen, bool loggingOut)
{
    return !headless && socketOpen && !loggingOut;
}
struct Session
{
    bool headless = false, closed = false, logout = false;
    uint32 security = 0;
    bool IsHeadless() const { return headless; }
    bool IsSocketClosed() const { return closed; }
    bool IsLoggingOut() const { return logout; }
    uint32 GetSecurity() const { return security; }
    uint32 GetSessionDbcLocale() const { return 0; }
};
struct Map
{
    bool dungeon = false;
    bool IsDungeon() const { return dungeon; }
};
struct Motion
{
    uint32 clears = 0;
    void Clear() { ++clears; }
};
class PlayerbotAI;
struct Player
{
    Session session;
    Map map;
    Motion motion;
    PlayerbotAI* ai = nullptr;
    bool world = true, alive = true, combat = false, teleport = false, taxi = false, flying = false;
    bool falling = false, transport = false, vehicle = false, trade = false, casting = false, battleground = false;
    bool taxiCheater = false;
    uint32 interrupts = 0, attackStops = 0, moveStops = 0;
    Session* GetSession() { return &session; }
    Map* GetMap() { return &map; }
    Motion* GetMotionMaster() { return &motion; }
    bool IsInWorld() const { return world; }
    bool IsAlive() const { return alive; }
    bool IsInCombat() const { return combat; }
    bool IsBeingTeleported() const { return teleport; }
    bool IsInFlight() const { return taxi; }
    bool IsFlying() const { return flying; }
    bool IsFalling() const { return falling; }
    bool GetTransport() const { return transport; }
    bool GetVehicle() const { return vehicle; }
    bool GetTradeData() const { return trade; }
    bool IsNonMeleeSpellCast(bool) const { return casting; }
    bool InBattleground() const { return battleground; }
    bool isTaxiCheater() const { return taxiCheater; }
    void SetTaxiCheater(bool value) { taxiCheater = value; }
    void InterruptNonMeleeSpells(bool) { ++interrupts; }
    void AttackStop() { ++attackStops; }
    void StopMoving() { ++moveStops; }
};
uint32 savedPrograms = 0, starts = 0, cancellations = 0;
class PlayerbotAI
{
public:
    explicit PlayerbotAI(Player* player) : bot(player)
    {
        if (HasCheat(1))
            player->SetTaxiCheater(true);
    }
    ~PlayerbotAI()
    {
        if (loadedCycle)
            ++savedPrograms;
        if (farmObserver.active)
            bot->SetTaxiCheater(farmObserver.taxiCheaterBefore);
        bot->ai = nullptr;
    }
    Player* bot;
    Player* master = nullptr;
    bool loadedCycle = false;
    CompanionFarmObserverState farmObserver;
    BotCheatMask cheatMask = 2;
    std::vector<std::string> strategies;
    Player* GetBot() { return bot; }
    Player* GetMaster() { return master; }
    void SetMaster(Player* value) { master = value; }
    void ChangeStrategy(char const* value, int) { strategies.push_back(value); }
#include "cheats.inc"
};
#define GET_PLAYERBOT_AI(player) ((player)->ai)
struct PlayerbotsMgr
{
    static PlayerbotsMgr& instance()
    {
        static PlayerbotsMgr value;
        return value;
    }
    void AddPlayerbotData(Player* player, bool)
    {
        ++starts;
        player->ai = new PlayerbotAI(player);
    }
};
class ChatHandler
{
public:
    explicit ChatHandler(Player* value) : player(value) { }
    Player* player;
    std::vector<std::string> messages;
    Player* GetPlayer() { return player; }
    void SendSysMessage(char const* message) { messages.emplace_back(message); }
};
struct Entry
{
    char const* area_name[1] = {"Test region"};
    char const* SpellName[1] = {"Test recipe"};
    std::string Name1 = "Test material";
};
struct Entries
{
    Entry value;
    Entry const* LookupEntry(uint32 id) { return id ? &value : nullptr; }
    Entry const* GetSpellInfo(uint32 id) { return LookupEntry(id); }
    Entry const* GetItemTemplate(uint32 id) { return LookupEntry(id); }
} sAreaTableStore, spellEntries, itemEntries;
auto* sSpellMgr = &spellEntries;
auto* sObjectMgr = &itemEntries;
struct CompanionFarmWorkSnapshot
{
    uint32 supplyShortfall = 0;
    uint32 region = 0, project = 0, batchRemaining = 0;
    bool trackingActive = false, trackingKnown = false;
};
struct CompanionProfessionPlan
{
    std::map<uint32, uint32> missing;
};
CompanionFarmWorkSnapshot snapshot;
CompanionProfessionPlan plan;
CompanionFarmWorkSnapshot GetCompanionFarmWorkSnapshot(PlayerbotAI*) { return snapshot; }
CompanionProfessionPlan GetCompanionFarmProfessionPlan(PlayerbotAI*) { return plan; }
CompanionFarm::Assignment GetCompanionFarmAssignment(PlayerbotAI* ai)
{
    return ai->farmObserver.assignment;
}
bool SetCompanionFarmAssignment(PlayerbotAI* ai, CompanionFarm::Assignment const& order)
{
    ai->farmObserver.assignment = order;
    ++ai->farmObserver.assignment.revision;
    return true;
}
void CancelCompanionFarmRuntime(PlayerbotAI*) { ++cancellations; }
bool IsCompanionFarming(PlayerbotAI* ai)
{
    return ai->farmObserver.assignment.mode == CompanionFarm::Mode::Working;
}
#include "observer.inc"

int main()
{
    Player player;
    ChatHandler chat(&player);
    auto command = [&](char const* text) { return HandleCompanionFarmObserverCommand(&chat, text); };
    assert(command("status") && !player.ai && starts == 0);
    assert(command("start Scrootch") && !player.ai);
    assert(command("unknown") && !player.ai);
    for (bool* value : {&player.session.headless, &player.session.closed, &player.session.logout})
    {
        *value = true;
        assert(!command("start") && !player.ai);
        *value = false;
    }
    sPlayerbotAIConfig.selfBotLevel = -1;
    assert(command("start") && !player.ai);
    sPlayerbotAIConfig.selfBotLevel = 0;
    assert(command("start") && !player.ai);
    sPlayerbotAIConfig.selfBotLevel = 1;
    assert(command("start") && !player.ai);
    sPlayerbotAIConfig.selfBotLevel = 2;
    for (bool* value : {&player.combat, &player.teleport, &player.taxi, &player.flying, &player.falling,
        &player.transport, &player.vehicle, &player.trade, &player.casting, &player.battleground, &player.map.dungeon})
    {
        *value = true;
        assert(command("start") && !player.ai);
        *value = false;
    }
    player.alive = false;
    assert(command("start") && !player.ai);
    player.alive = true;
    player.world = false;
    assert(command("start") && !player.ai);
    player.world = true;
    assert(command("start") && player.ai && starts == 1);
    auto* ai = player.ai;
    assert(IsCompanionFarmObserver(ai) && ai->GetMaster() == &player && !ai->loadedCycle);
    assert(IsCompanionFarming(ai) && ai->farmObserver.assignment.status == "start_requested");
    assert(!ai->HasCheat(1) && !ai->HasCheat(2) && !player.taxiCheater && savedPrograms == 0);
    uint64_t firstRevision = ai->farmObserver.assignment.revision;
    assert(command("start") && starts == 1 && ai->farmObserver.assignment.revision == firstRevision);
    snapshot = {85, 123, 10, true, true};
    plan.missing = {{2770, 50}};
    assert(command("status") && starts == 1);
    assert(chat.messages[chat.messages.size() - 3].find("50 x Test material") != std::string::npos);
    assert(chat.messages[chat.messages.size() - 2].find("active") != std::string::npos);
    player.session.closed = true;
    assert(!IsCompanionFarmObserver(ai));
    player.session.closed = false;
    Player other;
    ai->SetMaster(&other);
    assert(!IsCompanionFarmObserver(ai));
    ai->SetMaster(&player);
    assert(command("stop") && !player.ai && cancellations == 1);
    assert(player.motion.clears == 1 && player.attackStops == 1 && player.moveStops == 1);
    assert(savedPrograms == 0 && !player.taxiCheater);
    assert(command("stop") && !player.ai && starts == 1);
    player.taxiCheater = true;
    assert(command("start") && starts == 2);
    assert(player.ai->farmObserver.assignment.revision != firstRevision);
    assert(player.ai->farmObserver.taxiCheaterBefore && player.taxiCheater);
    // Native selfbot toggle/logout deletes the AI, without saving an observer program.
    delete player.ai;
    assert(!player.ai && player.taxiCheater && savedPrograms == 0);
    assert(command("status") && !player.ai && starts == 2);
    auto* ordinary = new PlayerbotAI(&player);
    player.ai = ordinary;
    ordinary->SetMaster(&player);
    assert(command("start") && player.ai == ordinary && starts == 2);
    assert(ordinary->HasCheat(1) && ordinary->HasCheat(2));
    assert(command("stop") && player.ai == ordinary);
    delete ordinary;
    sPlayerbotAIConfig.selfBotLevel = 1;
    player.session.security = SEC_GAMEMASTER;
    assert(command("start") && player.ai && starts == 3);
    assert(command("stop") && !player.ai);
    ChatHandler console(nullptr);
    assert(!HandleCompanionFarmObserverCommand(&console, "start"));
    return 0;
}
