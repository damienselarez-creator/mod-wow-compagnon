#include "CompanionFarmTravelPolicy.h"
#include <cassert>
#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>
#include <chrono>
#include <map>
#include <string>
#include <array>
#include <variant>

using uint32 = uint32_t;
constexpr uint32 PATHFIND_NORMAL = 1, PATHFIND_SHORTCUT = 2, PATHFIND_INCOMPLETE = 4, PATHFIND_NOPATH = 8;
constexpr uint32 PATHFIND_NOT_USING_PATH = 16, PATHFIND_SHORT = 32, PATHFIND_FARFROMPOLY = 192;
using PathType = uint32;
constexpr uint32 AURA_INTERRUPT_FLAG_TELEPORTED = 1, AURA_INTERRUPT_FLAG_CHANGE_MAP = 2;
namespace G3D
{
    struct Vector3 { float x = 0, y = 0, z = 0; };
}
struct Player;
uint32 tileLoads = 0;
struct WorldPosition
{
    WorldPosition() = default;
    WorldPosition(uint32 m, float px, float py, float pz) : map(m), x(px), y(py), z(pz) { }
    explicit WorldPosition(Player* player);
    void loadMapAndVMaps(WorldPosition const&) { ++tileLoads; }
    uint32 map = 0;
    float x = 0, y = 0, z = 0;
    bool operator==(WorldPosition const&) const = default;
    uint32 GetMapId() const { return map; }
    float GetPositionX() const { return x; }
    float GetPositionY() const { return y; }
    float GetPositionZ() const { return z; }
    float GetExactDist(float px, float py, float pz) const
    { return std::hypot(std::hypot(x - px, y - py), z - pz); }
};
struct Player
{
    WorldPosition position{0, 1, 0, 0};
    bool moving = false, taxi = false, self = false;
    uint32 teleports = 0, heights = 0;
    void UpdateAllowedPositionZ(float, float, float&) { ++heights; }
    bool IsInFlight() const { return taxi; }
    bool IsAlive() const { return true; }
    bool IsFlying() const { return false; }
    bool isSwimming() const { return false; }
    bool IsFalling() const { return false; }
    void* GetVehicle() const { return nullptr; }
    void* GetTransport() const { return nullptr; }
    bool isMoving() const { return moving; }
    uint32 GetMapId() const { return position.map; }
    uint32 GetZoneId() const { return 130; }
    std::string GetName() const { return "any-companion"; }
    float GetPositionX() const { return position.x; }
    float GetPositionY() const { return position.y; }
    float GetPositionZ() const { return position.z; }
    float GetExactDist(float x, float y, float z) const { return position.GetExactDist(x, y, z); }
    float GetExactDist(WorldPosition const& dest) const { return GetExactDist(dest.x, dest.y, dest.z); }
    float GetDistance(WorldPosition const& dest) const { return GetExactDist(dest); }
    float GetDistance(float x, float y, float z) const { return GetExactDist(x, y, z); }
    float GetAngle(WorldPosition const*) const { return 0; }
    void RemoveAurasWithInterruptFlags(uint32) { }
    bool TeleportTo(WorldPosition const&) { ++teleports; return true; }
};
WorldPosition::WorldPosition(Player* player) : WorldPosition(player->position) { }
bool IsSelfBot(Player* bot) { return bot->self; }
uint32 now = 1000;
uint32 getMSTime() { return now; }
uint32 GetMSTimeDiffToNow(uint32 start) { return now - start; }
struct AreaTableEntry { };
struct Areas
{
    AreaTableEntry entry;
    AreaTableEntry const* LookupEntry(uint32) const { return &entry; }
} sAreaTableStore;
struct NewRpgInfo { struct DoQuest { uint32 questId = 0; }; };
struct RpgInfo
{
    std::variant<std::monostate, NewRpgInfo::DoQuest> data;
    WorldPosition moveFarPos;
    float nearestMoveFarDis = 100000;
    uint32 stuckTs = now, stuckAttempts = 0;
    void SetMoveFarTo(WorldPosition dest)
    {
        moveFarPos = dest;
        nearestMoveFarDis = 100000;
        stuckTs = now;
        stuckAttempts = 0;
    }
};
struct PlayerbotAI
{
    Player player;
    RpgInfo rpgInfo;
    struct Cycle { bool enabled = false; uint32 activeQuest = 0; } selfbotCycle;
    bool movementAllowed = true;
    bool CanMove() const { return movementAllowed; }
    Player* GetBot() { return &player; }
    static std::string GetLocalizedAreaName(AreaTableEntry const*) { return "test region"; }
};
struct LastMovement
{
    uint32 lastMoveToMapId = 0;
    float lastMoveToX = 0, lastMoveToY = 0, lastMoveToZ = 0;
};
struct PathResult
{
    PathType type = PATHFIND_NOPATH;
    G3D::Vector3 end;
    std::vector<G3D::Vector3> points;
};
std::deque<PathResult> paths;
uint32 calculations = 0, randomSamples = 0, straightCalculations = 0;
struct PathGenerator
{
    explicit PathGenerator(Player*) { }
    PathResult result;
    bool straight = false;
    void SetUseStraightPath(bool value) { straight = value; }
    void CalculatePath(float, float, float)
    {
        ++calculations;
        if (straight)
            ++straightCalculations;
        if (!paths.empty())
        {
            result = paths.front();
            paths.pop_front();
        }
    }
    auto const& GetPath() const { return result.points; }
    PathType GetPathType() const { return result.type; }
    G3D::Vector3 const& GetActualEndPosition() const { return result.end; }
};
float rand_norm() { ++randomSamples; return 0.5f; }
enum class MovementPriority { MOVEMENT_NORMAL };
// This fixture covers ground routing. Elevator and learned-route execution have separate tests.
constexpr uint32 AREA_THUNDER_BLUFF = 1638;
constexpr float LiftHeightHigh = 130;
namespace CompanionRamp
{
    constexpr G3D::Vector3 Bend{}, Crest{}, WestExit{};
}
struct CompanionLearningRoute
{
    static bool Enabled() { return false; }
    template<class Move> bool Drive(Player*, WorldPosition, Move) { return false; }
    bool Begin(Player*, WorldPosition) { return false; }
    bool Started() const { return false; }
};
struct QuestDetour
{
    template<class Move> bool Drive(Player*, WorldPosition, uint32, Move) { return false; }
    bool Begin(Player*, WorldPosition, uint32, bool) { return false; }
};
CompanionLearningRoute* GetCompanionLearningRoute(PlayerbotAI*, bool = false) { return nullptr; }
QuestDetour* GetCompanionQuestDetour(PlayerbotAI*, bool = false) { return nullptr; }
bool IsQuest860Delivery(PlayerbotAI&, Player&) { return false; }
void ObserveSelfbotTravel(PlayerbotAI*, WorldPosition, char const* = "", bool = false) { }
#define AI_VALUE(type, name) last
#define LOG_DEBUG(...) ((void)0)
#define LOG_INFO(...) ((void)0)
struct NewRpgBaseAction
{
    PlayerbotAI* botAI;
    Player* bot;
    LastMovement last;
    bool waiting = false;
    uint32 moves = 0;
    float pathFinderDis = 70;
    uint32 stuckTime = 30000;
    bool IsWaitingForLastMove(MovementPriority) const { return waiting; }
    bool MoveTo(uint32, float x, float y, float z, bool, bool, bool, bool)
    {
        ++moves;
        last = {bot->GetMapId(), x, y, z};
        return true;
    }
    bool MoveFarOnGround(WorldPosition dest, bool teleportRecovery, char const** routeStatus = nullptr);
    bool MoveFarTo(WorldPosition dest, bool teleportRecovery)
    {
        return MoveFarOnGround(dest, teleportRecovery);
    }
};
#include "route.inc"

using Milliseconds = std::chrono::milliseconds;
enum FarmEvent { Decision = 1, Progress = 2 };
std::string observed;
void ObserveCompanionFarming(PlayerbotAI*, uint64_t, std::string const& status) { observed = status; }
struct FarmMoveFixture : NewRpgBaseAction
{
    explicit FarmMoveFixture(PlayerbotAI* ai) : NewRpgBaseAction{ai, ai->GetBot()} { }
    struct Events
    {
        std::map<uint32, uint32> due;
        void RescheduleEvent(uint32 event, Milliseconds delay) { due[event] = uint32(delay.count()); }
    };
    struct State
    {
        Events events;
        CompanionFarm::RouteProgress route;
        WorldPosition source{0, 2000, 0, 0};
        uint64_t revision = 1;
    } state;
    WorldPosition assignment;
    uint32 rejections = 0;
    bool Reject(char const*) { ++rejections; return true; }
#include "farm_travel.inc"
};

void QueueNativeRoute(std::vector<G3D::Vector3> const& points, PathType type = PATHFIND_NORMAL)
{
    G3D::Vector3 next;
    assert(CompanionFarm::NextRouteStep(points, 70, next));
    paths.push_back({type, points.back(), points});
    paths.push_back({PATHFIND_NORMAL, next, {points.front(), next}});
}

int main()
{
    using namespace CompanionFarm;
    PositionSample position;
    assert(!position.Observe(0, 0, 0, 0));
    assert(!position.Observe(20, 0, 0, 1000));
    assert(position.Observe(2000, 0, 0, 1000));
    assert(!position.Observe(2010, 0, 0, 1000));
    assert(!position.Observe(3000, 0, 0, 60000)); // A long update interval can contain legitimate travel.
    RouteProgress progress;
    assert(progress.Observe(0, 0, 0, 500));
    assert(progress.Observe(32, 0, 0, 520)); // A genuine detour is allowed.
    assert(progress.Observe(64, 0, 0, 540));
    for (uint32 index = 0; index < 20; ++index)
    {
        assert(!progress.Observe(0, 0, 0, 500));
        assert(!progress.Observe(32, 0, 0, 520)); // Circling between two hollows never renews the watchdog.
        assert(!progress.Observe(64, 0, 0, 540));
    }
    assert(progress.Observe(0, 0, 0, 490)); // Closing the distance remains valid inside a known cell.
    assert(progress.Observe(0, 0, 32, 510)); // A real vertical route can use a separate floor.
    assert(!progress.Observe(0, 0, 0, std::numeric_limits<float>::infinity()));
    for (uint32 index = 1; index < 50000; ++index)
        progress.Observe(float(index), 100, 0, 50000);
    assert(progress.cells.size() == 2048);

    std::vector<G3D::Vector3> corner = {{0, 0, 0}, {5, 0, 0}, {5, 10, 0}};
    G3D::Vector3 step;
    assert(NextRouteStep(corner, 10, step) && step.x == 5 && step.y == 5);
    assert(!NextRouteStep(std::vector<G3D::Vector3>{}, 70, step));

    PlayerbotAI ai;
    NewRpgBaseAction route{&ai, ai.GetBot()};
    WorldPosition dest{0, 2000, 0, 0};
    for (uint32 type : {PATHFIND_NOPATH, PATHFIND_NORMAL | PATHFIND_SHORT,
        PATHFIND_NORMAL | PATHFIND_NOT_USING_PATH, PATHFIND_SHORTCUT})
    {
        paths.push_back({type, {2000, 0, 0}, {{1, 0, 0}, {2000, 0, 0}}});
        assert(!route.MoveFarTo(dest, false));
        assert(route.moves == 0 && randomSamples == 0 && ai.player.teleports == 0);
    }
    assert(tileLoads == 1); // The distant map tiles are prepared once for this destination.
    QueueNativeRoute({{1, 0, 0}, {2000, 0, 0}});
    assert(route.MoveFarTo(dest, false));
    assert(route.moves == 1 && route.last.lastMoveToX == 71 && ai.player.heights == 1);
    assert(straightCalculations == 5); // Every long-corridor calculation uses native corner paths.
    ai.player.moving = true;
    uint32 calculated = calculations;
    assert(route.MoveFarTo(dest, false));
    assert(calculations == calculated && route.moves == 1);
    ai.player.moving = false;
    ai.player.position.x = 71;
    QueueNativeRoute({{71, 0, 0}, {-100, 0, 0}, {-100, 200, 0}, {2000, 0, 0}});
    assert(route.MoveFarTo(dest, false)); // A native detour may initially move away from the final destination.
    assert(route.last.lastMoveToX == 1 && randomSamples == 0);
    route.waiting = true;
    calculated = calculations;
    assert(!route.MoveFarTo(dest, false) && calculations == calculated);
    route.waiting = false;
    ai.player.taxi = true;
    assert(route.MoveFarTo(dest, false) && route.moves == 2);
    ai.player.taxi = false;
    paths.push_back({PATHFIND_NOPATH, {}, {}});
    assert(!route.MoveFarTo(dest, true)); // Legacy mode keeps its existing fallback.
    assert(randomSamples == 4 && ai.player.teleports == 0);
    ai.rpgInfo.stuckAttempts = 5;
    now += 31000;
    ai.player.self = true;
    assert(!route.MoveFarTo(dest, true) && ai.player.teleports == 0);

    PlayerbotAI blocked;
    FarmMoveFixture farm(&blocked);
    blocked.movementAllowed = false;
    calculated = calculations;
    assert(farm.Travel("scouting_profession_region"));
    assert(observed == "movement_temporarily_blocked" && farm.rejections == 0 && calculations == calculated);
    blocked.movementAllowed = true;
    paths.push_back({PATHFIND_NOPATH, {}, {}});
    assert(farm.Travel("scouting_profession_region"));
    assert(observed == "route_retry_pending" && farm.rejections == 0 && farm.state.events.due[Decision] == 3000);
    return 0;
}
