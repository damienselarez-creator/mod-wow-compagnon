#include "CompanionFarmTravelPolicy.h"
#include <cassert>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>

using uint32 = uint32_t;
constexpr uint32 PATHFIND_NORMAL = 1, PATHFIND_INCOMPLETE = 2, PATHFIND_FARFROMPOLY = 4, PATHFIND_NOPATH = 8;
using PathType = uint32;
constexpr uint32 AURA_INTERRUPT_FLAG_TELEPORTED = 1, AURA_INTERRUPT_FLAG_CHANGE_MAP = 2;
namespace G3D
{
    struct Vector3 { float x = 0, y = 0, z = 0; };
}
struct WorldPosition
{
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
    uint32 teleports = 0;
    bool IsInFlight() const { return taxi; }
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
    float GetAngle(WorldPosition const*) const { return 0; }
    void RemoveAurasWithInterruptFlags(uint32) { }
    bool TeleportTo(WorldPosition const&) { ++teleports; return true; }
};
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
struct RpgInfo
{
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
};
std::deque<PathResult> paths;
uint32 calculations = 0, randomSamples = 0;
struct PathGenerator
{
    explicit PathGenerator(Player*) { }
    PathResult result;
    void CalculatePath(float, float, float)
    {
        ++calculations;
        if (!paths.empty())
        {
            result = paths.front();
            paths.pop_front();
        }
    }
    PathType GetPathType() const { return result.type; }
    G3D::Vector3 const& GetActualEndPosition() const { return result.end; }
};
float rand_norm() { ++randomSamples; return 0.5f; }
enum class MovementPriority { MOVEMENT_NORMAL };
#define AI_VALUE(type, name) last
#define LOG_DEBUG(...) ((void)0)
struct NewRpgBaseAction
{
    PlayerbotAI* botAI;
    Player* bot;
    LastMovement last;
    bool waiting = false;
    uint32 moves = 0;
    float pathFinderDis = 300;
    uint32 stuckTime = 30000;
    bool IsWaitingForLastMove(MovementPriority) const { return waiting; }
    bool MoveTo(uint32, float x, float y, float z, bool, bool, bool, bool)
    {
        ++moves;
        last = {bot->GetMapId(), x, y, z};
        return true;
    }
    bool MoveFarTo(WorldPosition dest, bool teleportRecovery);
};
#include "route.inc"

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

    PlayerbotAI ai;
    NewRpgBaseAction route{&ai, ai.GetBot()};
    WorldPosition dest{0, 2000, 0, 0};
    paths.push_back({PATHFIND_NOPATH, {}});
    assert(!route.MoveFarTo(dest, false));
    assert(calculations == 1 && randomSamples == 0 && route.moves == 0 && ai.player.teleports == 0);
    paths.push_back({PATHFIND_INCOMPLETE, {300, 0, 0}});
    assert(route.MoveFarTo(dest, false));
    assert(route.moves == 1 && route.last.lastMoveToX == 300);
    ai.player.moving = true;
    uint32 calculated = calculations;
    assert(route.MoveFarTo(dest, false));
    assert(calculations == calculated && route.moves == 1); // Keep the committed native path.
    ai.player.moving = false;
    ai.player.position.x = 300;
    paths.push_back({PATHFIND_INCOMPLETE, {100, 0, 0}});
    assert(!route.MoveFarTo(dest, false)); // An incomplete route going backwards is rejected.
    assert(route.moves == 1 && randomSamples == 0);
    route.waiting = true;
    calculated = calculations;
    assert(!route.MoveFarTo(dest, false) && calculations == calculated);
    route.waiting = false;
    ai.player.taxi = true;
    assert(route.MoveFarTo(dest, false) && route.moves == 1);
    ai.player.taxi = false;
    assert(!route.MoveFarTo(dest, true)); // Legacy recovery retains its old cone sampling.
    assert(randomSamples == 4 && ai.player.teleports == 0);
    ai.rpgInfo.stuckAttempts = 5;
    now += 31000;
    ai.player.self = true;
    assert(!route.MoveFarTo(dest, true) && ai.player.teleports == 0);
    return 0;
}
