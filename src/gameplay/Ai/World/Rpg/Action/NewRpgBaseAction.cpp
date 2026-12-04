/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "NewRpgBaseAction.h"
#include "AreaDefines.h"
#include "CompanionFarmTravelPolicy.h"
#include "CompanionElevatorRoute.h"
#include "CompanionLearningRoute.h"
#include "BroadcastHelper.h"
#include "ChatHelper.h"
#include "Creature.h"
#include "DetourNavMeshQuery.h"
#include "GameObject.h"
#include "GameObjectModel.h"
#include "GossipDef.h"
#include "GridTerrainData.h"
#include "IVMapMgr.h"
#include "Map.h"
#include "MapCollisionData.h"
#include "MapDefines.h"
#include "MotionMaster.h"
#include "MoveSplineInit.h"
#include "NewRpgInfo.h"
#include "NewRpgStrategy.h"
#include "Object.h"
#include "ObjectAccessor.h"
#include "ObjectDefines.h"
#include "ObjectGuid.h"
#include "ObjectMgr.h"
#include "OutdoorPvPMgr.h"
#include "PathGenerator.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotTextMgr.h"
#include "Playerbots.h"
#include "Position.h"
#include "QuestDef.h"
#include "QuestPackets.h"
#include "Random.h"
#include "RandomPlayerbotMgr.h"
#include "SharedDefines.h"
#include "SelfbotQuestSurvey.h"
#include "StatsWeightCalculator.h"
#include "Timer.h"
#include "TravelMgr.h"
#include "Transport.h"
#include "World.h"
#include "G3D/Ray.h"
#include "G3D/Vector2.h"
#include <array>

namespace
{
    using ElevatorRoute = CompanionElevatorRoute;
    using ElevatorStage = ElevatorRoute::Stage;

    constexpr uint32 LiftMap = 1;
    constexpr uint32 LiftEntry = 4171;
    constexpr uint32 LiftSpawn = 18435;
    constexpr uint32 LiftPeriod = 30000;
    constexpr uint32 LiftRest = 5000;
    constexpr uint32 LiftHighStart = 15000;
    constexpr uint32 LiftMargin = 650;
    constexpr uint32 LiftUpdate = 100;
    constexpr uint32 LiftWaitLimit = LiftPeriod + LiftRest;
    constexpr uint32 LiftLegLimit = 90000;
    constexpr float LiftHeightLow = 68.59f;
    constexpr float LiftHeightHigh = 130.0881f;
    constexpr float ApproachRadius = 300.0f;
    constexpr float LiftConnectionRadius = 1500.0f;
    constexpr float DockRadius = 1.0f;
    constexpr float DockAlignment = 0.30f;
    constexpr float HeightTolerance = 0.75f;
    constexpr float SurfaceStep = 0.30f;
    constexpr float MaxSurfaceStep = 0.60f;

    G3D::Vector3 const LowerApproach(-1340.331f, 154.072f, 60.278f);
    G3D::Vector3 const UpperApproach(-1277.60f, 59.733f, 128.937f);
    G3D::Vector3 const LowerDock(-1315.90f, 184.30f, 68.83f);
    // The upper pier is reached on its raised side before approaching the edge.
    G3D::Vector3 const UpperPierApproach(-1298.072f, 153.084f, 130.330f);
    G3D::Vector3 const UpperDock(-1308.38f, 179.29f, 130.31f);
    G3D::Vector3 const LowerLanding(-1318.44f, 182.14f, 68.55f);
    G3D::Vector3 const UpperLanding(-1308.38f, 175.29f, 130.42f);
    G3D::Vector3 const BoardingPoint(-1311.17f, 184.05f, 0.04f);

    bool IsQuest860Delivery(PlayerbotAI& ai, Player& bot)
    {
        auto const* quest = std::get_if<NewRpgInfo::DoQuest>(&ai.rpgInfo.data);
        return quest && quest->questId == CompanionQuestDetour::QuestId && quest->objectiveIdx == -1 &&
            ai.selfbotCycle.activeQuest == CompanionQuestDetour::QuestId &&
            bot.GetQuestStatus(CompanionQuestDetour::QuestId) == QUEST_STATUS_COMPLETE &&
            CompanionLearningRoute::Enabled();
    }

    bool HasNativeDescent()
    {
        auto const* spawn = sObjectMgr->GetGameObjectData(LiftSpawn);
        return spawn && spawn->id == LiftEntry && spawn->mapid == LiftMap;
    }

    struct RegionalThreat
    {
        G3D::Vector3 position;
        float radius;
        float weight;
    };

    std::vector<RegionalThreat> NearbyRegionalThreats(Player* bot)
    {
        std::vector<RegionalThreat> threats;
        for (auto const& [spawn, creature] : bot->GetMap()->GetCreatureBySpawnIdStore())
        {
            if (!creature->IsInWorld() || !creature->IsAlive() || !creature->InSamePhase(bot) ||
                !creature->HasReactState(REACT_AGGRESSIVE) || !creature->IsHostileTo(bot) ||
                creature->GetLevel() + 4 < bot->GetLevel() || creature->GetExactDist2d(bot) > 115.0f)
                continue;
            float const range = creature->GetAggroRange(bot);
            if (range > 0.0f)
                threats.push_back({{creature->GetPositionX(), creature->GetPositionY(), creature->GetPositionZ()},
                    range + 10.0f, 65.0f});
        }
        return threats;
    }

    bool RegionalLegHasThreat(Player* bot, WorldPosition const& destination, std::vector<RegionalThreat> const& threats)
    {
        if (threats.empty())
            return false;

        PathGenerator path(bot);
        path.CalculatePath(destination.GetPositionX(), destination.GetPositionY(), destination.GetPositionZ());
        auto const& points = path.GetPath();
        auto const& first = points.empty() ? G3D::Vector3(bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ()) :
            points.front();
        for (auto const& threat : threats)
        {
            auto const goal = G3D::Vector2(destination.GetPositionX(), destination.GetPositionY());
            auto const position = G3D::Vector2(threat.position.x, threat.position.y);
            // Starting near a creature does not forbid moving farther away from it.
            if ((G3D::Vector2(first.x, first.y) - position).length() < threat.radius &&
                (goal - position).length() > threat.radius + 3.0f)
            {
                auto const direction = goal - G3D::Vector2(first.x, first.y);
                if (direction.dot(position - G3D::Vector2(first.x, first.y)) <= 0.0f)
                    continue;
            }

            for (std::size_t i = 1; i < points.size(); ++i)
            {
                auto const& a = points[i - 1];
                auto const& b = points[i];
                auto const delta = G3D::Vector2(b.x - a.x, b.y - a.y);
                auto const offset = position - G3D::Vector2(a.x, a.y);
                float const lengthSq = delta.squaredLength();
                float const fraction = lengthSq > 0.0f ?
                    std::clamp(offset.dot(delta) / lengthSq, 0.0f, 1.0f) : 0.0f;
                float const z = a.z + (b.z - a.z) * fraction;
                if ((offset - delta * fraction).length() < threat.radius && std::abs(threat.position.z - z) < 12.0f &&
                    bot->GetMap()->isInLineOfSight(threat.position.x, threat.position.y, threat.position.z + 1.0f,
                        a.x + delta.x * fraction, a.y + delta.y * fraction, z + 1.0f, bot->GetPhaseMask(),
                        LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing))
                    return true;
            }
        }
        return false;
    }

    class RegionalWalkFilter final : public dtQueryFilter
    {
    public:
        RegionalWalkFilter(Player const& bot, WorldPosition const& destination,
            std::vector<RegionalThreat> const& nearbyThreats) : _nearbyThreats(nearbyThreats)
        {
            setIncludeFlags(NAV_GROUND);
            float const aggroRate = sWorld->getRate(RATE_CREATURE_AGGRO);
            if (aggroRate <= 0.0f)
                return;

            float const minX = std::min(bot.GetPositionX(), destination.GetPositionX()) - 420.0f;
            float const maxX = std::max(bot.GetPositionX(), destination.GetPositionX()) + 420.0f;
            float const minY = std::min(bot.GetPositionY(), destination.GetPositionY()) - 420.0f;
            float const maxY = std::max(bot.GetPositionY(), destination.GetPositionY()) + 420.0f;
            auto const* faction = bot.GetFactionTemplateEntry();
            if (!faction)
                return;

            for (auto const& [guid, spawn] : sObjectMgr->GetAllCreatureData())
            {
                if (spawn.mapid != bot.GetMapId() || !(spawn.phaseMask & bot.GetPhaseMask()) ||
                    spawn.posX < minX || spawn.posX > maxX || spawn.posY < minY || spawn.posY > maxY)
                    continue;
                auto const* creature = sObjectMgr->GetCreatureTemplate(spawn.id);
                if (!creature || creature->detection_range < 1.0f || creature->maxlevel + 4 < bot.GetLevel())
                    continue;
                auto const* other = sFactionTemplateStore.LookupEntry(creature->faction);
                if (!other || !other->IsHostileTo(*faction))
                    continue;

                // The runtime creature may wander away from its spawn before its grid is loaded.
                float const levelDiff = float(creature->maxlevel) - float(bot.GetLevel());
                float const aggro = std::clamp(creature->detection_range + levelDiff, 5.0f, 45.0f) * aggroRate;
                float const radius = aggro + std::clamp(spawn.wander_distance, 0.0f, 32.0f) + 12.0f;
                float const weight = 10.0f + std::max(0.0f, levelDiff) * 2.0f +
                    (creature->rank == CREATURE_ELITE_NORMAL ? 0.0f : 8.0f);
                AddThreat({{spawn.posX, spawn.posY, spawn.posZ}, radius, weight});
            }

            for (auto const& threat : nearbyThreats)
                AddThreat(threat);
        }

        unsigned ThreatCount() const { return _count; }

        void ExcludeThreatenedPolygons(dtPolyRef start, dtPolyRef finish)
        {
            _start = start;
            _finish = finish;
        }

        bool passFilter(dtPolyRef ref, dtMeshTile const* tile, dtPoly const* poly) const override
        {
            if (!dtQueryFilter::passFilter(ref, tile, poly))
                return false;
            if (!_start || ref == _start || ref == _finish || !poly->vertCount)
                return true;

            G3D::Vector3 center(0.0f, 0.0f, 0.0f);
            for (unsigned i = 0; i < poly->vertCount; ++i)
            {
                auto const* vertex = &tile->verts[3 * poly->verts[i]];
                center += G3D::Vector3(vertex[2], vertex[0], vertex[1]);
            }
            center /= float(poly->vertCount);

            for (auto const& threat : _nearbyThreats)
                if (std::abs(center.z - threat.position.z) < 11.0f &&
                    std::hypot(center.x - threat.position.x, center.y - threat.position.y) < threat.radius - 3.0f)
                    return false;
            return true;
        }

        float getCost(float const* a, float const* b, dtPolyRef, dtMeshTile const*, dtPoly const*,
            dtPolyRef, dtMeshTile const*, dtPoly const*, dtPolyRef, dtMeshTile const*, dtPoly const*) const override
        {
            float const dx = b[2] - a[2], dy = b[0] - a[0], dz = b[1] - a[1];
            float const horizontalSq = dx * dx + dy * dy;
            float const length = std::sqrt(horizontalSq + dz * dz);
            if (length < 0.01f)
                return length;

            float exposure = 0.0f;
            int const maxX = Cell(std::max(a[2], b[2]) + _radius);
            int const maxY = Cell(std::max(a[0], b[0]) + _radius);
            for (int x = Cell(std::min(a[2], b[2]) - _radius); x <= maxX; ++x)
                for (int y = Cell(std::min(a[0], b[0]) - _radius); y <= maxY; ++y)
                {
                    auto const cell = _cells.find(CellKey(x, y));
                    if (cell == _cells.end())
                        continue;
                    for (auto const& threat : cell->second)
                    {
                        float const offsetX = threat.position.x - a[2], offsetY = threat.position.y - a[0];
                        float const fraction = horizontalSq > 0.0f ?
                            std::clamp((offsetX * dx + offsetY * dy) / horizontalSq, 0.0f, 1.0f) : 0.0f;
                        float const z = threat.position.z - (a[1] + fraction * dz);
                        if (std::abs(z) > 18.0f)
                            continue;
                        float const distance = std::hypot(offsetX - fraction * dx, offsetY - fraction * dy);
                        if (distance < threat.radius)
                            exposure += threat.weight * (1.0f - distance / threat.radius);
                    }
                }
            return length * (1.0f + exposure) + std::max(0.0f, std::abs(dz) - 0.55f * std::sqrt(horizontalSq));
        }

    private:
        void AddThreat(RegionalThreat const& threat)
        {
            _cells[CellKey(Cell(threat.position.x), Cell(threat.position.y))].push_back(threat);
            _radius = std::max(_radius, threat.radius);
            ++_count;
        }

        static int Cell(float coordinate) { return static_cast<int>(std::floor(coordinate / 64.0f)); }

        static uint64 CellKey(int x, int y)
        {
            return (uint64(static_cast<uint32>(x)) << 32) | static_cast<uint32>(y);
        }

        std::vector<RegionalThreat> const& _nearbyThreats;
        std::unordered_map<uint64, std::vector<RegionalThreat>> _cells;
        dtPolyRef _start = 0;
        dtPolyRef _finish = 0;
        float _radius = 0.0f;
        unsigned _count = 0;
    };

    std::vector<WorldPosition> SearchRegionalFootpath(Player* bot, WorldPosition destination,
        std::vector<RegionalThreat> const& nearbyThreats, bool avoidThreatened = false)
    {
        destination.loadMapAndVMaps(WorldPosition(bot));
        auto const* mesh = bot->GetMap()->GetMapCollisionData().GetMMapData().GetNavMesh();
        if (!mesh)
            return {};

        std::unique_ptr<dtNavMeshQuery, decltype(&dtFreeNavMeshQuery)> query(dtAllocNavMeshQuery(), dtFreeNavMeshQuery);
        if (!query || dtStatusFailed(query->init(mesh, 32768)))
            return {};
        RegionalWalkFilter filter(*bot, destination, nearbyThreats);

        float const from[3]{bot->GetPositionY(), bot->GetPositionZ(), bot->GetPositionX()};
        float const to[3]{destination.GetPositionY(), destination.GetPositionZ(), destination.GetPositionX()};
        float const extents[3]{4.0f, 6.0f, 4.0f};
        float snappedFrom[3], snappedTo[3];
        dtPolyRef start = 0, end = 0;
        if (dtStatusFailed(query->findNearestPoly(from, extents, &filter, &start, snappedFrom)) || !start ||
            dtStatusFailed(query->findNearestPoly(to, extents, &filter, &end, snappedTo)) || !end)
            return {};
        if (avoidThreatened)
            filter.ExcludeThreatenedPolygons(start, end);

        std::array<dtPolyRef, 1024> corridor;
        int polygonCount = 0;
        auto const status = query->findPath(start, end, snappedFrom, snappedTo, &filter, corridor.data(),
            &polygonCount, corridor.size());
        if (dtStatusFailed(status) || polygonCount < 1 || corridor[polygonCount - 1] != end)
            return {};

        std::array<float, 3 * 1026> corners;
        int count = 0;
        auto const cornersStatus = query->findStraightPath(snappedFrom, snappedTo, corridor.data(), polygonCount,
            corners.data(), nullptr, nullptr, &count, corners.size() / 3, DT_STRAIGHTPATH_ALL_CROSSINGS);
        if (dtStatusFailed(cornersStatus) || dtStatusDetail(cornersStatus, DT_BUFFER_TOO_SMALL) || count < 2)
            return {};

        std::vector<WorldPosition> points;
        float accumulated = 0.0f;
        float totalLength = 0.0f;
        G3D::Vector3 previous(corners[2], corners[0], corners[1]);
        for (int i = 1; i < count - 1; ++i)
        {
            G3D::Vector3 const point(corners[3 * i + 2], corners[3 * i], corners[3 * i + 1]);
            float const segment = (point - previous).length();
            accumulated += segment;
            totalLength += segment;
            previous = point;
            float const spacing = avoidThreatened && totalLength < 115.0f ? 18.0f : 46.0f;
            if (accumulated < spacing)
                continue;
            points.emplace_back(bot->GetMapId(), point.x, point.y, point.z);
            accumulated = 0.0f;
        }
        points.push_back(destination);
        LOG_INFO("playerbots.companion", "[CompanionQuestDetour] regional_path quest={} polygons={} legs={} "
            "length={} hostile_spawns={}", CompanionQuestDetour::QuestId, polygonCount, points.size(),
            totalLength + (G3D::Vector3(to[2], to[0], to[1]) - previous).length(), filter.ThreatCount());
        return points;
    }

    enum class CrossingDenial : uint8
    {
        Window, Actor, PlatformFloor, FixedFloor, Surface, Clearance, Launch
    };

    char const* StageName(ElevatorStage stage)
    {
        switch (stage)
        {
            case ElevatorStage::Approach: return "walk_to_approach";
            case ElevatorStage::DockApproach: return "walk_to_pier";
            case ElevatorStage::Dock: return "walk_to_dock";
            case ElevatorStage::Wait: return "wait";
            case ElevatorStage::Board: return "board";
            case ElevatorStage::Ride: return "ride";
            case ElevatorStage::Exit: return "exit";
            case ElevatorStage::LeaveDock: return "landing";
            case ElevatorStage::LeaveApproach: return "walk_from_dock";
            case ElevatorStage::Done: return "done";
            case ElevatorStage::Blocked: return "blocked";
            default: return "inactive";
        }
    }

    void SetElevatorStage(ElevatorRoute& route, ElevatorStage stage, Player const* bot, char const* detail)
    {
        route.stage = stage;
        route.stageStart = getMSTime();
        route.bestGroundDistance = std::numeric_limits<float>::max();
        route.groundProgress = {};
        route.reportedDenials = 0;
        LOG_INFO("playerbots.companion", "[CompanionElevator] bot={} spawn={} upward={} stage={} detail={} "
            "x={} y={} z={} transport={}", bot->GetName(), LiftSpawn, route.upward, StageName(stage), detail,
            bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), bot->GetTransGUID().ToString());
    }

    bool DenyCrossing(ElevatorRoute& route, Player const* bot, StaticTransport const& lift, CrossingDenial denial,
        char const* reason, G3D::Vector3 const& sample, uint32 remaining)
    {
        uint16 const flag = 1u << static_cast<uint8>(denial);
        if (!(route.reportedDenials & flag))
        {
            route.reportedDenials |= flag;
            LOG_INFO("playerbots.companion", "[CompanionElevator] bot={} spawn={} stage={} denied={} "
                "sample=({},{},{}) z_lift={} progress={} remaining={} period={} pause={}", bot->GetName(),
                LiftSpawn, StageName(route.stage), reason, sample.x, sample.y, sample.z, lift.GetPositionZ(),
                lift.GetPathProgress(), remaining, lift.GetPeriod(), lift.GetPauseTime());
        }
        return false;
    }

    StaticTransport* FindElevator(Player* bot)
    {
        auto const [first, last] = bot->GetMap()->GetGameObjectBySpawnIdStore().equal_range(LiftSpawn);
        for (auto itr = first; itr != last; ++itr)
        {
            GameObject* object = itr->second;
            if (object && object->GetEntry() == LiftEntry && object->IsInWorld() && object->isSpawned() &&
                object->InSamePhase(bot))
                return object->ToStaticTransport();
        }
        return nullptr;
    }

    float ElevatorFloor(StaticTransport const& lift, uint32 phase, G3D::Vector3 const& position)
    {
        if (!lift.m_model)
            return VMAP_INVALID_HEIGHT_VALUE;

        G3D::Vector3 const rayOrigin(position.x, position.y, position.z + HeightTolerance);
        G3D::Ray const ray(rayOrigin, G3D::Vector3(0.0f, 0.0f, -1.0f));
        float distance = 2.0f * HeightTolerance;
        return lift.m_model->intersectRay(ray, distance, false, phase, VMAP::ModelIgnoreFlags::Nothing) ?
            rayOrigin.z - distance : VMAP_INVALID_HEIGHT_VALUE;
    }

    float FixedFloor(Map const& map, G3D::Vector3 const& position)
    {
        float const height = map.GetHeight(position.x, position.y, position.z + HeightTolerance, true,
            2.0f * HeightTolerance);
        return std::abs(height - position.z) <= HeightTolerance ? height : VMAP_INVALID_HEIGHT_VALUE;
    }

    G3D::Vector3 BotPosition(Player const* bot)
    {
        return {bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ()};
    }

    G3D::Vector3 PlatformBoardingPoint(StaticTransport const& lift)
    {
        float const x = BoardingPoint.x - lift.GetStationaryX();
        float const y = BoardingPoint.y - lift.GetStationaryY();
        float const cos = std::cos(lift.GetStationaryO());
        float const sin = std::sin(lift.GetStationaryO());
        G3D::Vector3 point(x * cos + y * sin, y * cos - x * sin, BoardingPoint.z);
        lift.CalculatePassengerPosition(point.x, point.y, point.z);
        return point;
    }

    uint32 DockTime(StaticTransport const& lift, bool upper)
    {
        if (lift.GetPauseTime() || lift.GetPeriod() != LiftPeriod ||
            std::abs(lift.GetPositionZ() - (upper ? LiftHeightHigh : LiftHeightLow)) > HeightTolerance)
            return 0;

        uint32 const begin = upper ? LiftHighStart : 0;
        uint32 const progress = lift.GetPathProgress();
        return progress >= begin && progress < begin + LiftRest ? begin + LiftRest - progress : 0;
    }

    bool CrossDock(ElevatorRoute& route, PlayerbotAI* ai, StaticTransport const& lift,
        G3D::Vector3 const& destination, bool leaving)
    {
        Player* bot = ai->GetBot();
        uint32 const remaining = DockTime(lift, leaving == route.upward);
        if (!remaining)
            return DenyCrossing(route, bot, lift, CrossingDenial::Window, "outside_window", destination, remaining);

        if (!ai->CanMove() || bot->IsFalling() || bot->isMoving() ||
            (!leaving && (bot->GetTransport() || bot->IsInCombat())))
            return DenyCrossing(route, bot, lift, CrossingDenial::Actor, "actor_not_ready", destination, remaining);

        Map const& map = *bot->GetMap();
        uint32 const phase = bot->GetPhaseMask();
        float const platformFloor = ElevatorFloor(lift, phase, destination);
        if (!leaving && platformFloor == VMAP_INVALID_HEIGHT_VALUE)
            return DenyCrossing(route, bot, lift, CrossingDenial::PlatformFloor, "no_platform_floor",
                destination, remaining);
        if (leaving && (platformFloor != VMAP_INVALID_HEIGHT_VALUE ||
            FixedFloor(map, destination) == VMAP_INVALID_HEIGHT_VALUE))
            return DenyCrossing(route, bot, lift, CrossingDenial::FixedFloor, "no_clear_fixed_landing",
                destination, remaining);

        G3D::Vector3 const start = BotPosition(bot);
        float const distance = (destination - start).length();
        float const speed = bot->GetSpeed(MOVE_RUN);
        if (speed <= 0.0f || remaining <= LiftMargin + static_cast<uint32>(1000.0f * (distance + 0.5f) / speed))
            return DenyCrossing(route, bot, lift, CrossingDenial::Window, "window_too_short", destination, remaining);

        Movement::PointsArray points;
        points.push_back(start);
        uint32 const segments = std::max(1u, static_cast<uint32>(std::ceil(distance / SurfaceStep)));
        for (uint32 i = 1; i <= segments; ++i)
        {
            G3D::Vector3 sample = start + (destination - start) * (float(i) / float(segments));
            float const floor = std::max(FixedFloor(map, sample), ElevatorFloor(lift, phase, sample));
            if (floor == VMAP_INVALID_HEIGHT_VALUE || std::abs(floor - points.back().z) > MaxSurfaceStep)
                return DenyCrossing(route, bot, lift, CrossingDenial::Surface,
                    floor == VMAP_INVALID_HEIGHT_VALUE ? "surface_missing" : "surface_step", sample, remaining);

            sample.z = floor;
            auto const& previous = points.back();
            if (!map.isInLineOfSight(previous.x, previous.y, previous.z + HeightTolerance,
                    sample.x, sample.y, sample.z + HeightTolerance, phase,
                    LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing))
                return DenyCrossing(route, bot, lift, CrossingDenial::Clearance, "surface_obstructed", sample,
                    remaining);

            points.push_back(sample);
        }

        float length = 0.0f;
        for (std::size_t i = 1; i < points.size(); ++i)
            length += (points[i] - points[i - 1]).length();
        if (remaining <= LiftMargin + static_cast<uint32>(1000.0f * length / speed))
            return DenyCrossing(route, bot, lift, CrossingDenial::Window, "measured_window_too_short", destination,
                remaining);

        if (bot->IsSitState())
            bot->SetStandState(UNIT_STAND_STATE_STAND);
        bot->GetMotionMaster()->Clear();
        Movement::MoveSplineInit movement(bot);
        movement.MovebyPath(points);
        movement.SetVelocity(speed);
        return movement.Launch() > 0 ||
            DenyCrossing(route, bot, lift, CrossingDenial::Launch, "spline_rejected", destination, remaining);
    }
}

void UpdateCompanionElevator(PlayerbotAI* ai)
{
    auto* activeRoute = GetCompanionElevatorRoute(ai);
    if (!activeRoute || !activeRoute->OwnsTransport())
        return;

    ElevatorRoute& route = *activeRoute;
    Player* bot = ai->GetBot();
    if (!bot->IsInWorld() || !bot->IsAlive() || bot->GetMapId() != LiftMap ||
        !IsSelfBot(bot) || !ai->selfbotCycle.enabled)
    {
        route = {};
        return;
    }

    uint32 const now = getMSTime();
    if (getMSTimeDiff(route.lastCheck, now) < LiftUpdate)
        return;
    route.lastCheck = now;
    StaticTransport* lift = FindElevator(bot);
    if (!lift)
    {
        if (getMSTimeDiff(route.stageStart, now) > LiftWaitLimit)
            SetElevatorStage(route, ElevatorStage::Blocked, bot, "platform_missing");
        return;
    }

    G3D::Vector3 const position = BotPosition(bot);
    uint32 const phase = bot->GetPhaseMask();
    switch (route.stage)
    {
        case ElevatorStage::Wait:
        {
            G3D::Vector3 const target = PlatformBoardingPoint(*lift);
            if (CrossDock(route, ai, *lift, target, false))
                SetElevatorStage(route, ElevatorStage::Board, bot, "spline");
            else if (getMSTimeDiff(route.stageStart, now) > LiftWaitLimit)
                SetElevatorStage(route, ElevatorStage::Blocked, bot, "boarding_timeout");
            break;
        }
        case ElevatorStage::Board:
        {
            if (bot->isMoving())
                break;

            float const floor = ElevatorFloor(*lift, phase, position);
            if (!bot->IsFalling() && floor != VMAP_INVALID_HEIGHT_VALUE &&
                (position - PlatformBoardingPoint(*lift)).length() < DockRadius &&
                DockTime(*lift, !route.upward))
            {
                lift->AddPassenger(bot, true);
                SetElevatorStage(route, ElevatorStage::Ride, bot, "passenger_attached");

                // Publish the transport frame to the connected client without taking another step.
                Movement::MoveSplineInit movement(bot);
                movement.MoveTo(position.x, position.y, position.z, false);
                movement.Launch();
            }
            else if (!bot->IsFalling() && FixedFloor(*bot->GetMap(), position) != VMAP_INVALID_HEIGHT_VALUE)
                SetElevatorStage(route, ElevatorStage::Wait, bot, "boarding_interrupted_at_dock");
            else
                SetElevatorStage(route, ElevatorStage::Blocked, bot, "boarding_contact_lost");
            break;
        }
        case ElevatorStage::Ride:
        {
            G3D::Vector3 const& edge = route.upward ? UpperDock : LowerDock;
            G3D::Vector3 const& target = ElevatorFloor(*lift, phase, edge) == VMAP_INVALID_HEIGHT_VALUE ?
                edge : (route.upward ? UpperLanding : LowerLanding);
            if (bot->GetTransport() != lift)
                SetElevatorStage(route, ElevatorStage::Blocked, bot, "passenger_lost");
            else if (CrossDock(route, ai, *lift, target, true))
                SetElevatorStage(route, ElevatorStage::Exit, bot, "spline");
            break;
        }
        case ElevatorStage::Exit:
        {
            if (bot->isMoving())
                break;

            G3D::Vector3 const& edge = route.upward ? UpperDock : LowerDock;
            G3D::Vector3 const& landing = route.upward ? UpperLanding : LowerLanding;
            if (bot->GetTransport() == lift &&
                ((position - edge).length() < DockRadius || (position - landing).length() < DockRadius) &&
                FixedFloor(*bot->GetMap(), position) != VMAP_INVALID_HEIGHT_VALUE &&
                ElevatorFloor(*lift, phase, position) == VMAP_INVALID_HEIGHT_VALUE)
            {
                lift->RemovePassenger(bot, true);
                SetElevatorStage(route, ElevatorStage::LeaveDock, bot, "passenger_detached_at_dock");
            }
            else if (bot->GetTransport() == lift)
                SetElevatorStage(route, ElevatorStage::Ride, bot, "exit_contact_not_confirmed");
            else
                SetElevatorStage(route, ElevatorStage::Blocked, bot, "exit_passenger_lost");
            break;
        }
        default:
            break;
    }
}

bool NewRpgBaseAction::MoveFarTo(WorldPosition dest, bool teleportRecovery, char const** routeStatus)
{
    auto* activeRoute = GetCompanionElevatorRoute(botAI);
    if (activeRoute && activeRoute->OwnsTransport())
    {
        if (routeStatus)
            *routeStatus = StageName(activeRoute->stage);
        return true;
    }

    WorldPosition const anchor(LiftMap, LowerDock.x, LowerDock.y, LowerDock.z);
    if (teleportRecovery || !botAI->selfbotCycle.enabled || !IsSelfBot(bot) ||
        bot->GetMapId() != LiftMap || dest.GetMapId() != LiftMap ||
        !bot->IsAlive() || bot->IsFlying() || bot->IsFalling() || bot->GetVehicle() || bot->GetTransport())
        return MoveFarOnGround(dest, teleportRecovery, routeStatus);

    bool const delivery = IsQuest860Delivery(*botAI, *bot);
    ElevatorRoute& route = activeRoute ? *activeRoute : *GetCompanionElevatorRoute(botAI, true);
    if (route.destination != dest)
    {
        route = {};
        route.destination = dest;
        float const botZ = bot->GetPositionZ();
        float const destZ = dest.GetPositionZ();
        bool const fromAbove = botZ > LiftHeightHigh - 12.0f;
        bool const fromBelow = botZ < LiftHeightLow + 20.0f;
        bool const toAbove = destZ > LiftHeightHigh - 12.0f;
        bool const toBelow = destZ < LiftHeightLow + 20.0f;
        bool const longExit = delivery && fromAbove && bot->GetZoneId() == AREA_THUNDER_BLUFF &&
            bot->GetExactDist2d(anchor) < 500.0f && bot->GetExactDist2d(dest) > LiftConnectionRadius &&
            HasNativeDescent();
        if (longExit || (fromBelow && toAbove) || (fromAbove && toBelow))
        {
            float const fromLift = bot->GetExactDist2d(anchor);
            float const toLift = dest.GetExactDist2d(anchor);
            bool const local = fromLift < ApproachRadius && toLift < ApproachRadius;
            // A trip between the city and the plains can start or end beyond the lift's local catchment.
            bool const cityConnection = !local && fromLift < LiftConnectionRadius && toLift < LiftConnectionRadius &&
                (fromAbove ? bot->GetZoneId() == AREA_THUNDER_BLUFF :
                    bot->GetMap()->GetZoneId(bot->GetPhaseMask(), dest.GetPositionX(), dest.GetPositionY(), destZ) ==
                        AREA_THUNDER_BLUFF);
            if (!longExit && !local && !cityConnection)
                return MoveFarOnGround(dest, teleportRecovery, routeStatus);

            route.upward = fromBelow;
            bool onFoot = false;
            if (!longExit)
            {
                dest.loadMapAndVMaps(WorldPosition(bot));
                PathGenerator direct(bot);
                direct.SetUseStraightPath(true);
                onFoot = direct.CalculatePath(dest.GetPositionX(), dest.GetPositionY(), destZ) &&
                    direct.GetPathType() == PATHFIND_NORMAL &&
                    (direct.GetActualEndPosition() - G3D::Vector3(dest.GetPositionX(), dest.GetPositionY(),
                        destZ)).length() < DockRadius;
            }
            if (!onFoot)
            {
                G3D::Vector3 const& dock = route.upward ? LowerDock : UpperDock;
                SetElevatorStage(route, bot->GetExactDist(dock.x, dock.y, dock.z) < 14.0f ?
                    ElevatorStage::Dock : ElevatorStage::Approach, bot, "walk_and_transport");
            }
        }
    }

    bool const groundedRegional = route.stage == ElevatorStage::None &&
        (bot->GetZoneId() != AREA_THUNDER_BLUFF || bot->GetPositionZ() < LiftHeightLow + 20.0f) &&
        bot->GetExactDist2d(dest) > 350.0f;
    if (delivery && ((route.stage == ElevatorStage::Done && !route.upward) || groundedRegional))
    {
        if (!route.regionalPathChecked)
        {
            route.regionalPathChecked = true;
            route.regionalPath = SearchRegionalFootpath(bot, dest, NearbyRegionalThreats(bot));
        }

        if (route.nextRegionalPoint + 1 < route.regionalPath.size())
        {
            auto const& point = route.regionalPath[route.nextRegionalPoint];
            if (!bot->isMoving() && bot->GetExactDist(point) < 6.0f)
            {
                ++route.nextRegionalPoint;
                botAI->selfbotCycle.stalled = 0;
                LOG_INFO("playerbots.companion", "[CompanionQuestDetour] regional_leg quest={} reached={} total={}",
                    CompanionQuestDetour::QuestId, route.nextRegionalPoint, route.regionalPath.size());
            }
            if (!bot->isMoving() && !bot->IsInCombat())
            {
                auto const threats = NearbyRegionalThreats(bot);
                if (RegionalLegHasThreat(bot, route.regionalPath[route.nextRegionalPoint], threats))
                {
                    if (route.lastRegionalAvoid && GetMSTimeDiffToNow(route.lastRegionalAvoid) < 4000)
                        return true;

                    route.lastRegionalAvoid = getMSTime();
                    auto alternative = SearchRegionalFootpath(bot, dest, threats, true);
                    if (alternative.empty())
                        alternative = SearchRegionalFootpath(bot, dest, threats);
                    bool const changed = !alternative.empty() &&
                        !RegionalLegHasThreat(bot, alternative.front(), threats);
                    LOG_INFO("playerbots.companion", "[CompanionQuestDetour] regional_avoid quest={} changed={} "
                        "nearby={} at=({},{},{})", CompanionQuestDetour::QuestId, changed, threats.size(),
                        bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
                    if (!changed)
                        return true;
                    route.regionalPath = std::move(alternative);
                    route.nextRegionalPoint = 0;
                }
            }
            return MoveFarOnGround(route.regionalPath[route.nextRegionalPoint], false, routeStatus);
        }
    }

    if (route.stage == ElevatorStage::None || route.stage == ElevatorStage::Done)
        return MoveFarOnGround(dest, teleportRecovery, routeStatus);

    if (route.stage == ElevatorStage::Blocked)
    {
        if (routeStatus)
            *routeStatus = "elevator_blocked";
        return true;
    }

    G3D::Vector3 const& dock = route.upward ? LowerDock : UpperDock;
    G3D::Vector3 const& approach = route.upward ? LowerApproach : UpperApproach;
    G3D::Vector3 const& exitApproach = route.upward ? UpperApproach : LowerApproach;
    G3D::Vector3 point = approach;
    switch (route.stage)
    {
        case ElevatorStage::DockApproach: point = UpperPierApproach; break;
        case ElevatorStage::Dock: point = dock; break;
        case ElevatorStage::LeaveDock:
        case ElevatorStage::LeaveApproach: point = exitApproach; break;
        default: break;
    }

    float const distance = bot->GetExactDist(point.x, point.y, point.z);
    bool const closing = distance + 5.0f < route.bestGroundDistance;
    if (closing)
        route.bestGroundDistance = distance;
    auto const progress = route.groundProgress.Observe(getMSTime(), closing, LiftLegLimit);

    bool const reached = route.stage == ElevatorStage::Dock ?
        bot->GetExactDist2d(point.x, point.y) <= DockAlignment &&
            std::abs(bot->GetPositionZ() - point.z) <= HeightTolerance :
        distance <= 2.0f;
    if (!bot->isMoving() && reached)
    {
        ElevatorStage next = ElevatorStage::Done;
        if (route.stage == ElevatorStage::Approach)
            next = route.upward ? ElevatorStage::Dock : ElevatorStage::DockApproach;
        else if (route.stage == ElevatorStage::DockApproach)
            next = ElevatorStage::Dock;
        else if (route.stage == ElevatorStage::Dock)
            next = ElevatorStage::Wait;
        SetElevatorStage(route, next, bot, "waypoint_reached");
    }
    else if (progress == SelfbotAudit::ProgressWatch::Event::Stalled)
        SetElevatorStage(route, ElevatorStage::Blocked, bot, "ground_leg_timeout");
    else if (route.stage == ElevatorStage::LeaveDock)
        SetElevatorStage(route, ElevatorStage::LeaveApproach, bot, "ground_route_resumed");
    else if (route.stage == ElevatorStage::Dock && distance < 3.0f)
        MoveTo(LiftMap, point.x, point.y, point.z, false, false, true, true);
    else
        MoveFarOnGround(WorldPosition(LiftMap, point.x, point.y, point.z), false, nullptr);

    if (routeStatus)
        *routeStatus = StageName(route.stage);
    return true;
}

bool NewRpgBaseAction::MoveFarOnGround(WorldPosition dest, bool teleportRecovery, char const** routeStatus)
{
    if (routeStatus)
        *routeStatus = "waiting_for_movement";
    if (dest == WorldPosition())
        return false;

    ObserveSelfbotTravel(botAI, dest);

    // Don't start a ground move while the bot is on a taxi: the MovePoint issued
    // below would fight the active flight spline. Returning true consumes the tick
    // instead of returning false, because the callers of MoveFarTo fall through to
    // MoveRandomNear, which is also a ground move.
    if (bot->IsInFlight())
        return true;

    if (dest != botAI->rpgInfo.moveFarPos)
    {
        // clear stuck information if it's a new dest
        botAI->rpgInfo.SetMoveFarTo(dest);
        if (!teleportRecovery)
            dest.loadMapAndVMaps(WorldPosition(bot));
    }

    bool const autonomousGround = !teleportRecovery && botAI->selfbotCycle.enabled && IsSelfBot(bot) &&
        bot->IsAlive() && !bot->IsFlying() && !bot->isSwimming() && !bot->GetVehicle() && !bot->GetTransport() &&
        !bot->IsFalling();
    bool const mayDetour = autonomousGround && bot->GetName() == "Brumecorne";
    auto const* quest = std::get_if<NewRpgInfo::DoQuest>(&botAI->rpgInfo.data);
    uint32 const detourQuest = quest ? quest->questId : 0;
    bool const mayReuse = autonomousGround && detourQuest && CompanionLearningRoute::Enabled() && botAI->CanMove();
    bool const tryShorter = mayDetour || mayReuse;

    // performance optimization
    if (IsWaitingForLastMove(MovementPriority::MOVEMENT_NORMAL))
    {
        return false;
    }

    // Let previously committed movement finish before recomputing.
    //
    // MoveTo internally caps its stored delay at maxWaitForMove
    // (default 5s), but a long path (200+ yd routed around a
    // mountain) takes 30+ seconds to walk. After 5s
    // IsWaitingForLastMove returns false and MoveFarTo re-enters.
    // Without this gate, DoMovePoint would call mm->Clear() and
    // reissue MovePoint from the new bot position — and from a new
    // position mmap's partial-path endpoint often differs, so the
    // bot gets clobbered mid-walk and ends up oscillating (e.g.
    // cave entrance -> inside cave -> cave entrance -> mountain
    // base -> cave entrance...) around an unreachable destination.
    //
    // If the bot is still actively walking toward its last
    // committed point on the same map, just let the current spline
    // finish. The stuck counter below continues to track real
    // progress toward dest and triggers teleport recovery if the
    // committed paths genuinely aren't closing the gap.
    {
        LastMovement& lastMove = AI_VALUE(LastMovement&, "last movement");
        if (bot->isMoving() && lastMove.lastMoveToMapId == bot->GetMapId())
        {
            float remaining = bot->GetExactDist(lastMove.lastMoveToX, lastMove.lastMoveToY, lastMove.lastMoveToZ);
            if (remaining > (tryShorter ? 1.0f : 10.0f))
                return true;
        }
    }

    if (!teleportRecovery)
    {
        auto moveGroundPoint = [this](G3D::Vector3 const& point)
        {
            return MoveTo(bot->GetMapId(), point.x, point.y, point.z, false, false, true, true);
        };
        auto* learning = mayDetour ? GetCompanionLearningRoute(botAI) : nullptr;
        if (learning && learning->Drive(bot, dest, moveGroundPoint))
        {
            if (routeStatus)
                *routeStatus = "learning_route";
            return true;
        }

        bool const delivery = mayDetour && mayReuse && IsQuest860Delivery(*botAI, *bot);
        auto* detour = mayReuse ? GetCompanionQuestDetour(botAI) : nullptr;
        if (detour && detour->Drive(bot, dest, detourQuest, moveGroundPoint))
        {
            if (routeStatus)
                *routeStatus = "quest_detour";
            return true;
        }

        auto& movement = botAI->rpgInfo;
        float const distance = bot->GetExactDist(dest);
        if (mayDetour && distance + 25.0f < movement.nearestMoveFarDis)
        {
            movement.nearestMoveFarDis = distance;
            movement.stuckAttempts = 0;
            movement.stuckTs = 0;
        }
        if (mayDetour && movement.stuckTs && GetMSTimeDiffToNow(movement.stuckTs) < 1500)
        {
            if (routeStatus)
                *routeStatus = "detour_retry_pending";
            return false;
        }
        bool segmentRejected = false;

        // Smooth paths stop at 74 points (~296 yd) and become shortcuts when capped.
        // Find native corridor corners instead, then commit only a short walking segment.
        PathGenerator path(bot);
        path.SetUseStraightPath(true);
        path.CalculatePath(dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ());
        PathType type = path.GetPathType();
        uint32 valid = PATHFIND_NORMAL | PATHFIND_INCOMPLETE | PATHFIND_FARFROMPOLY;
        G3D::Vector3 next;
        if ((type & (PATHFIND_NORMAL | PATHFIND_INCOMPLETE)) && !(type & ~valid) &&
            CompanionFarm::NextRouteStep(path.GetPath(), pathFinderDis, next) &&
            bot->GetExactDist(next.x, next.y, next.z) > 1.0f)
        {
            bot->UpdateAllowedPositionZ(next.x, next.y, next.z);
            PathGenerator segment(bot);
            segment.CalculatePath(next.x, next.y, next.z);
            PathType segmentType = segment.GetPathType();
            if ((segmentType & (PATHFIND_NORMAL | PATHFIND_INCOMPLETE)) && !(segmentType & ~valid))
            {
                auto const& end = segment.GetActualEndPosition();
                if (bot->GetExactDist(end.x, end.y, end.z) > 1.0f)
                {
                    bool const accepted = MoveTo(bot->GetMapId(), end.x, end.y, end.z, false, false, false, true);
                    if (routeStatus)
                        *routeStatus = accepted ? "en_route" : "ground_segment_rejected";
                    ObserveSelfbotTravel(botAI, dest, accepted ? "en_route" : "ground_segment_rejected");
                    if (accepted || !tryShorter)
                        return accepted;
                    segmentRejected = true;
                }
            }
            type = segmentType;
        }

        if (tryShorter && dest.GetMapId() == bot->GetMapId())
        {
            // Try the beginning of the same corridor before taking a side route.
            for (float length : {32.0f, 12.0f})
            {
                if (!CompanionFarm::NextRouteStep(path.GetPath(), length, next) ||
                    bot->GetExactDist(next.x, next.y, next.z) <= 3.0f)
                    continue;
                if (path.GetPathType() & ~(valid) || !(path.GetPathType() & (PATHFIND_NORMAL | PATHFIND_INCOMPLETE)))
                    break;
                bot->UpdateAllowedPositionZ(next.x, next.y, next.z);
                if (MoveTo(bot->GetMapId(), next.x, next.y, next.z, true, true, true, true))
                {
                    if (routeStatus)
                        *routeStatus = "shorter_ground_segment";
                    return true;
                }
            }

            if (mayReuse)
            {
                detour = GetCompanionQuestDetour(botAI, true);
                if (detour && detour->Begin(bot, dest, detourQuest, delivery))
                    return true;
            }
        }

        if (mayDetour && dest.GetMapId() == bot->GetMapId())
        {
            // The mesh crosses the edge at the crest. Follow the bend, then step onto the ground to the west.
            auto const& bend = CompanionRamp::Bend;
            auto const& crest = CompanionRamp::Crest;
            auto const& exit = CompanionRamp::WestExit;
            if (!delivery && bot->GetZoneId() == AREA_THUNDER_BLUFF && dest.GetPositionY() < exit.y - 5.0f &&
                dest.GetPositionZ() > LiftHeightHigh + 20.0f && bot->GetPositionY() > exit.y + 0.75f &&
                bot->GetExactDist(bend.x, bend.y, bend.z) < 12.0f)
            {
                if (botAI->selfbotCycle.activeQuest == 861 && botAI->CanMove())
                {
                    learning = GetCompanionLearningRoute(botAI, true);
                    if (learning && learning->Begin(bot, dest))
                        return true;
                }

                auto const* relay = &bend;
                if (bot->GetExactDist(crest.x, crest.y, crest.z) < 2.0f)
                    relay = &exit;
                else if (bot->GetPositionY() <= bend.y + 0.75f && bot->GetPositionZ() >= bend.z - 0.8f)
                    relay = &crest;

                if ((!learning || !learning->Started()) && moveGroundPoint(*relay))
                {
                    if (routeStatus)
                        *routeStatus = "ramp_relay";
                    ObserveSelfbotTravel(botAI, dest, "ramp_relay");
                    LOG_INFO("playerbots.companion", "[BrumecorneAudit] route.ramp_relay via=({},{},{})",
                        relay->x, relay->y, relay->z);
                    return true;
                }
            }

            // Persistent order for one destination. Permit a step away from the destination to get around a corner.
            static constexpr std::array<float, 6> Angles{1.15f, -1.15f, 1.75f, -1.75f, 2.45f, -2.45f};
            static constexpr std::array<float, 2> Ranges{18.0f, 34.0f};
            movement.stuckTs = getMSTime();
            while (movement.stuckAttempts < Angles.size() * Ranges.size())
            {
                uint32 const attempt = movement.stuckAttempts++;
                float const angle = bot->GetAngle(&dest) + Angles[attempt % Angles.size()];
                float const range = Ranges[attempt / Angles.size()];
                float const x = bot->GetPositionX() + std::cos(angle) * range;
                float const y = bot->GetPositionY() + std::sin(angle) * range;
                float z = bot->GetPositionZ();
                bot->UpdateAllowedPositionZ(x, y, z);
                if (!MoveTo(bot->GetMapId(), x, y, z, false, false, true, true))
                    break;
                if (routeStatus)
                    *routeStatus = "detour_committed";
                ObserveSelfbotTravel(botAI, dest, "detour_committed");
                LOG_INFO("playerbots.companion",
                    "[BrumecorneAudit] route.detour attempt={} reason={} via=({},{},{}) dest=({},{},{})",
                    attempt + 1, segmentRejected ? "ground_segment_rejected" : "no_usable_ground_path", x, y, z,
                    dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ());
                return true;
            }
            if (movement.stuckAttempts == Angles.size() * Ranges.size())
            {
                ++movement.stuckAttempts;
                ObserveSelfbotTravel(botAI, dest, "detours_exhausted", true);
                LOG_INFO("playerbots.companion",
                    "[BrumecorneAudit] route.blocked x={} y={} z={} dest=({},{},{}) distance={}",
                    bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), dest.GetPositionX(),
                    dest.GetPositionY(), dest.GetPositionZ(), distance);
            }
            if (routeStatus)
                *routeStatus = movement.stuckAttempts > Angles.size() * Ranges.size() ?
                    "detours_exhausted" : "detour_candidate_rejected";
            return false;
        }

        ObserveSelfbotTravel(botAI, dest, "no_usable_ground_path");
        if (routeStatus)
            *routeStatus = "no_usable_ground_path";
        else
            LOG_INFO("playerbots.companion", "[FarmRoute] {} map={} native_type={} points={} distance={}",
                bot->GetName(), bot->GetMapId(), uint32(type), path.GetPath().size(), bot->GetExactDist(dest));
        return false;
    }

    // stuck check
    float disToDest = bot->GetDistance(dest);
    // Require a meaningful improvement (5yd) to reset the stuck counter.
    // The old 1yd threshold was small enough that bots oscillating back
    // and forth around an obstacle would keep "making progress" forever
    // and never trigger the teleport recovery below.
    if (disToDest + 5.0f < botAI->rpgInfo.nearestMoveFarDis)
    {
        botAI->rpgInfo.nearestMoveFarDis = disToDest;
        botAI->rpgInfo.stuckTs = getMSTime();
        botAI->rpgInfo.stuckAttempts = 0;
    }
    else if (++botAI->rpgInfo.stuckAttempts >= 5 && GetMSTimeDiffToNow(botAI->rpgInfo.stuckTs) >= stuckTime)
    {
        if (!teleportRecovery || IsSelfBot(botAI->GetBot()))
            return false;

        // No meaningful progress toward dest for `stuckTime`: fall
        // back to teleporting directly so the bot can get on with
        // its RPG objective instead of oscillating indefinitely.
        botAI->rpgInfo.stuckTs = getMSTime();
        botAI->rpgInfo.stuckAttempts = 0;
        AreaTableEntry const* entry = sAreaTableStore.LookupEntry(bot->GetZoneId());
        std::string zone_name = PlayerbotAI::GetLocalizedAreaName(entry);
        LOG_DEBUG(
            "playerbots",
            "[New RPG] Teleport {} from ({},{},{},{}) to ({},{},{},{}) as it stuck when moving far - Zone: {} ({})",
            bot->GetName(), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), bot->GetMapId(),
            dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ(), dest.GetMapId(), bot->GetZoneId(),
            zone_name);
        bot->RemoveAurasWithInterruptFlags(AURA_INTERRUPT_FLAG_TELEPORTED | AURA_INTERRUPT_FLAG_CHANGE_MAP);
        return bot->TeleportTo(dest);
    }

    float dis = bot->GetExactDist(dest);
    if (dis < pathFinderDis)
    {
        return MoveTo(dest.GetMapId(), dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ(), false, false,
                      false, true);
    }

    const uint32 typeOk = PATHFIND_NORMAL | PATHFIND_INCOMPLETE | PATHFIND_FARFROMPOLY;

    // Primary strategy: ask mmap for a route to the TRUE destination.
    // If mmap can reach it directly (PATHFIND_NORMAL) or partially
    // (PATHFIND_INCOMPLETE — destinations beyond the smooth-path cap
    // of ~296 yards, or where local geometry blocks the final step),
    // walk to the furthest reachable waypoint mmap computed. This
    // lets bots follow the real route around obstacles (mountains,
    // cave walls, cliffs) instead of trying to cut straight through.
    // The spline system walks the whole returned path smoothly, so
    // subsequent ticks early-out via IsWaitingForLastMove and no
    // further PathGenerator calls fire until the bot arrives.
    {
        PathGenerator path(bot);
        path.CalculatePath(dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ());
        PathType type = path.GetPathType();
        bool canReach = !(type & (~typeOk));
        if (canReach)
        {
            G3D::Vector3 const& endPos = path.GetActualEndPosition();
            // Only commit if the mmap endpoint actually makes progress
            // toward the destination. For pathological INCOMPLETE
            // results (e.g. disconnected polys that still report
            // INCOMPLETE) the endpoint can land right under the bot;
            // fall through to cone sampling in that case.
            float endDistToDest = dest.GetExactDist(endPos.x, endPos.y, endPos.z);
            if (endDistToDest + 5.0f < disToDest)
            {
                return MoveTo(bot->GetMapId(), endPos.x, endPos.y, endPos.z, false, false, false, true);
            }
        }
    }

    // Fallback: mmap couldn't route to the destination. Sample the
    // forward cone for a reachable stepping stone so the bot keeps
    // moving and can try again from a new vantage point. Cap at 2
    // samples — we already spent one PathGenerator call above and at
    // 3000 bots every extra CalculatePath matters.
    float minDelta = M_PI;
    const float x = bot->GetPositionX();
    const float y = bot->GetPositionY();
    const float z = bot->GetPositionZ();
    const float baseAngle = bot->GetAngle(&dest);
    float rx, ry, rz;
    bool found = false;
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        float delta = (rand_norm() - 0.5f) * static_cast<float>(M_PI);  // ±π/2, forward cone
        float sampleDis = (0.5f + rand_norm() * 0.5f) * pathFinderDis;
        float angle = baseAngle + delta;
        float dx = x + cos(angle) * sampleDis;
        float dy = y + sin(angle) * sampleDis;
        float dz = z + 0.5f;
        PathGenerator path(bot);
        path.CalculatePath(dx, dy, dz);
        PathType type = path.GetPathType();
        bool canReach = !(type & (~typeOk));

        if (canReach && fabs(delta) <= minDelta)
        {
            found = true;
            G3D::Vector3 const& endPos = path.GetActualEndPosition();
            rx = endPos.x;
            ry = endPos.y;
            rz = endPos.z;
            minDelta = fabs(delta);
        }
    }
    if (found)
    {
        return MoveTo(bot->GetMapId(), rx, ry, rz, false, false, false, true);
    }
    return false;
}

bool NewRpgBaseAction::MoveWorldObjectTo(ObjectGuid guid, float distance)
{
    if (IsWaitingForLastMove(MovementPriority::MOVEMENT_NORMAL))
    {
        return false;
    }

    WorldObject* object = botAI->GetWorldObject(guid);
    if (!object)
        return false;
    float x = object->GetPositionX();
    float y = object->GetPositionY();
    float z = object->GetPositionZ();
    float mapId = object->GetMapId();
    float angle = 0.f;

    if (!object->ToUnit() || !object->ToUnit()->isMoving())
        angle = object->GetAngle(bot) + (M_PI * irand(-25, 25) / 100.0);  // Closest 45 degrees towards the target
    else
        angle = object->GetOrientation() +
                (M_PI * irand(-25, 25) / 100.0);  // 45 degrees infront of target (leading it's movement)

    float rnd = rand_norm();
    x += cos(angle) * distance * rnd;
    y += sin(angle) * distance * rnd;
    if (!object->GetMap()->CheckCollisionAndGetValidCoords(object, object->GetPositionX(), object->GetPositionY(),
                                                           object->GetPositionZ(), x, y, z))
    {
        x = object->GetPositionX();
        y = object->GetPositionY();
        z = object->GetPositionZ();
    }
    bool const moved = MoveTo(mapId, x, y, z, false, false, false, true);
    ObserveSelfbotTravel(botAI, WorldPosition(object),
        moved ? "interaction_approach" : "interaction_approach_rejected");
    return moved;
}

bool NewRpgBaseAction::MoveRandomNear(float moveStep, MovementPriority priority, WorldObject*)
{
    if (IsWaitingForLastMove(priority))
        return false;

    Map* map = bot->GetMap();
    const float x = bot->GetPositionX();
    const float y = bot->GetPositionY();
    const float z = bot->GetPositionZ();
    // Previously: attempts = 1. A single random sample often landed in
    // water / blocked geometry / unreachable poly, the function returned
    // false, and the caller had no fallback — bot stood still. Retry a
    // handful of times with a fresh distance each loop so a bad roll
    // doesn't lock the bot in place.
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        float distance = (0.4f + rand_norm() * 0.6f) * moveStep;
        float angle = (float)rand_norm() * 2 * static_cast<float>(M_PI);
        float dx = x + distance * cos(angle);
        float dy = y + distance * sin(angle);
        float dz = z;

        PathGenerator path(bot);
        path.CalculatePath(dx, dy, dz);
        PathType type = path.GetPathType();
        uint32 typeOk = PATHFIND_NORMAL | PATHFIND_INCOMPLETE | PATHFIND_FARFROMPOLY;
        bool canReach = !(type & (~typeOk));

        if (!canReach)
            continue;

        if (!map->CanReachPositionAndGetValidCoords(bot, dx, dy, dz))
            continue;

        if (map->IsInWater(bot->GetPhaseMask(), dx, dy, dz, bot->GetCollisionHeight()))
            continue;

        bool moved = MoveTo(bot->GetMapId(), dx, dy, dz, false, false, false, true, priority);
        if (moved)
            return true;
    }

    return false;
}

bool NewRpgBaseAction::ForceToWait(uint32 duration, MovementPriority priority)
{
    AI_VALUE(LastMovement&, "last movement")
        .Set(bot->GetMapId(), bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), bot->GetOrientation(),
             duration, priority);
    return true;
}

/// @TODO: Fix redundant code
/// Quest related method refer to TalkToQuestGiverAction.h
bool NewRpgBaseAction::InteractWithNpcOrGameObjectForQuest(ObjectGuid guid)
{
    WorldObject* object = ObjectAccessor::GetWorldObject(*bot, guid);
    if (!object || !bot->CanInteractWithQuestGiver(object))
        return false;

    // Creature* creature = bot->GetNPCIfCanInteractWith(guid, UNIT_NPC_FLAG_NONE);
    // if (creature)
    // {
    //     WorldPacket packet(CMSG_GOSSIP_HELLO);
    //     packet << guid;
    //     bot->GetSession()->HandleGossipHelloOpcode(packet);
    // }

    bot->PrepareQuestMenu(guid);
    QuestMenu const& menu = bot->PlayerTalkClass->GetQuestMenu();
    if (menu.Empty())
        return true;

    bool const focused = botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne";
    uint32 const activeQuest = focused ? botAI->selfbotCycle.activeQuest : 0;
    Quest const* easiest = nullptr;
    if (focused && !activeQuest)
    {
        for (uint8 idx = 0; idx < menu.GetMenuItemCount(); ++idx)
        {
            auto const* quest = sObjectMgr->GetQuestTemplate(menu.GetItem(idx).QuestId);
            if (!quest || bot->GetQuestStatus(quest->GetQuestId()) != QUEST_STATUS_NONE ||
                !bot->CanTakeQuest(quest, false) || !bot->CanAddQuest(quest, false) ||
                quest->IsRepeatable() || quest->IsSeasonal() || !IsQuestCapableDoing(quest))
                continue;
            if (!easiest || bot->GetQuestLevel(quest) < bot->GetQuestLevel(easiest) ||
                (bot->GetQuestLevel(quest) == bot->GetQuestLevel(easiest) &&
                    quest->GetQuestId() < easiest->GetQuestId()))
                easiest = quest;
        }
    }

    for (uint8 idx = 0; idx < menu.GetMenuItemCount(); idx++)
    {
        QuestMenuItem const& item = menu.GetItem(idx);
        Quest const* quest = sObjectMgr->GetQuestTemplate(item.QuestId);
        if (!quest)
            continue;

        QuestStatus const& status = bot->GetQuestStatus(item.QuestId);
        if (status == QUEST_STATUS_NONE && bot->CanTakeQuest(quest, false) && bot->CanAddQuest(quest, false) &&
            (focused ? quest == easiest : IsQuestWorthDoing(quest)) && IsQuestCapableDoing(quest))
        {
            AcceptQuest(quest, guid);
            if (focused && bot->GetQuestStatus(item.QuestId) != QUEST_STATUS_NONE)
            {
                botAI->selfbotCycle.activeQuest = item.QuestId;
                SaveSelfbotCycle(botAI);
                LOG_INFO("playerbots.companion", "[BrumecorneAudit] quest.accept id={} level={}",
                    item.QuestId, bot->GetQuestLevel(quest));
            }
            if (botAI->GetMaster())
                botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
                    "new_rpg_quest_accepted",
                    "Quest accepted %quest",
                    {{"%quest", ChatHelper::FormatQuest(quest)}}));
            BroadcastHelper::BroadcastQuestAccepted(botAI, bot, quest);
            botAI->rpgStatistic.questAccepted++;
            LOG_DEBUG("playerbots", "[New RPG] {} accept quest {}", bot->GetName(), quest->GetQuestId());
        }
        if ((!focused || item.QuestId == activeQuest) && status == QUEST_STATUS_COMPLETE &&
            bot->CanRewardQuest(quest, 0, false))
        {
            TurnInQuest(quest, guid);
            if (botAI->GetMaster())
                botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
                    "new_rpg_quest_rewarded",
                    "Quest rewarded %quest",
                    {{"%quest", ChatHelper::FormatQuest(quest)}}));
            BroadcastHelper::BroadcastQuestTurnedIn(botAI, bot, quest);
            botAI->rpgStatistic.questRewarded++;
            LOG_DEBUG("playerbots", "[New RPG] {} turned in quest {}", bot->GetName(), quest->GetQuestId());
        }
    }
    return true;
}

bool NewRpgBaseAction::CanInteractWithQuestGiver(Object* questGiver)
{
    // This is a variant of Player::CanInteractWithQuestGiver
    // that removes the distance check and keeps all other checks
    switch (questGiver->GetTypeId())
    {
        case TYPEID_UNIT: // Player::GetNPCIfCanInteractWith
        {
            ObjectGuid guid = questGiver->GetGUID();

            // unit checks
            if (!guid)
                return false;

            if (!bot->IsInWorld() || bot->IsDuringRemoveFromWorld())
                return false;

            if (bot->IsInFlight())
                return false;

            // exist (we need look pets also for some interaction (quest/etc)
            Creature* creature = ObjectAccessor::GetCreatureOrPetOrVehicle(*bot, guid);
            if (!creature)
                return false;

            // Deathstate checks
            if (!bot->IsAlive() &&
                !(creature->GetCreatureTemplate()->type_flags & CREATURE_TYPE_FLAG_VISIBLE_TO_GHOSTS))
                return false;

            // alive or spirit healer
            if (!creature->IsAlive() &&
                !(creature->GetCreatureTemplate()->type_flags & CREATURE_TYPE_FLAG_INTERACT_WHILE_DEAD))
                return false;

            // appropriate npc type
            if (!creature->HasNpcFlag(UNIT_NPC_FLAG_QUESTGIVER))
                return false;

            // not allow interaction under control, but allow with own pets
            if (creature->GetCharmerGUID())
                return false;

            // xinef: perform better check
            if (creature->GetReactionTo(bot) <= REP_UNFRIENDLY)
                return false;

            return true;
        }
        case TYPEID_GAMEOBJECT: // Player::GetGameObjectIfCanInteractWith
        {
            ObjectGuid guid = questGiver->GetGUID();

            if (GameObject* go = bot->GetMap()->GetGameObject(guid))
            {
                if (go->GetGoType() == GAMEOBJECT_TYPE_QUESTGIVER)
                {
                    // Players cannot interact with gameobjects that use the "Point" icon
                    if (go->GetGOInfo()->IconName == "Point")
                        return false;

                    return true;
                }
            }

            return false;
        }
        // unused for now
        // case TYPEID_PLAYER:
        //     return bot->IsAlive() && questGiver->ToPlayer()->IsAlive();
        // case TYPEID_ITEM:
        //     return bot->IsAlive();
        default:
            break;
    }
    return false;
}

bool NewRpgBaseAction::IsWithinInteractionDist(Object* questGiver)
{
    // This is a variant of Player::CanInteractWithQuestGiver
    // that only keep the distance check
    switch (questGiver->GetTypeId())
    {
        case TYPEID_UNIT:
        {
            ObjectGuid guid = questGiver->GetGUID();
            // unit checks
            if (!guid)
                return false;

            // exist (we need look pets also for some interaction (quest/etc)
            Creature* creature = ObjectAccessor::GetCreatureOrPetOrVehicle(*bot, guid);
            if (!creature)
                return false;

            if (!creature->IsWithinDistInMap(bot, INTERACTION_DISTANCE))
                return false;

            return true;
        }
        case TYPEID_GAMEOBJECT:
        {
            ObjectGuid guid = questGiver->GetGUID();
            if (GameObject* go = bot->GetMap()->GetGameObject(guid))
            {
                if (go->IsWithinDistInMap(bot))
                {
                    return true;
                }
            }
            return false;
        }
        // case TYPEID_PLAYER:
        //     return bot->IsAlive() && questGiver->ToPlayer()->IsAlive();
        // case TYPEID_ITEM:
        //     return bot->IsAlive();
        default:
            break;
    }
    return false;
}

bool NewRpgBaseAction::AcceptQuest(Quest const* quest, ObjectGuid guid)
{
    WorldPacket p(CMSG_QUESTGIVER_ACCEPT_QUEST);
    uint32 unk1 = 0;
    p << guid << quest->GetQuestId() << unk1;
    p.rpos(0);
    bot->GetSession()->HandleQuestgiverAcceptQuestOpcode(p);

    return true;
}

bool NewRpgBaseAction::TurnInQuest(Quest const* quest, ObjectGuid guid)
{
    uint32 questID = quest->GetQuestId();

    if (bot->GetQuestRewardStatus(questID))
    {
        return false;
    }

    if (!bot->CanRewardQuest(quest, false))
    {
        return false;
    }

    bot->PlayDistanceSound(621);

    WorldPacket p(CMSG_QUESTGIVER_CHOOSE_REWARD);
    p << guid << quest->GetQuestId();
    if (quest->GetRewChoiceItemsCount() <= 1)
    {
        p << 0;
        bot->GetSession()->HandleQuestgiverChooseRewardOpcode(p);
    }
    else
    {
        uint32 bestId = BestRewardIndex(quest);
        p << bestId;
        bot->GetSession()->HandleQuestgiverChooseRewardOpcode(p);
    }

    return true;
}

uint32 NewRpgBaseAction::BestRewardIndex(Quest const* quest)
{
    ItemIds returnIds;
    ItemUsage bestUsage = ITEM_USAGE_NONE;
    if (quest->GetRewChoiceItemsCount() <= 1)
        return 0;
    else
    {
        for (uint8 i = 0; i < quest->GetRewChoiceItemsCount(); ++i)
        {
            ItemUsage usage = AI_VALUE2(ItemUsage, "item usage", quest->RewardChoiceItemId[i]);
            if (usage == ITEM_USAGE_EQUIP || usage == ITEM_USAGE_REPLACE)
                bestUsage = ITEM_USAGE_EQUIP;
            else if (usage == ITEM_USAGE_BAD_EQUIP && bestUsage != ITEM_USAGE_EQUIP)
                bestUsage = usage;
            else if (usage != ITEM_USAGE_NONE && bestUsage == ITEM_USAGE_NONE)
                bestUsage = usage;
        }
        StatsWeightCalculator calc(bot);
        uint32 best = 0;
        float bestScore = 0;
        for (uint8 i = 0; i < quest->GetRewChoiceItemsCount(); ++i)
        {
            ItemUsage usage = AI_VALUE2(ItemUsage, "item usage", quest->RewardChoiceItemId[i]);
            if (usage == bestUsage || usage == ITEM_USAGE_REPLACE)
            {
                float score = calc.CalculateItem(quest->RewardChoiceItemId[i]);
                if (score > bestScore)
                {
                    bestScore = score;
                    best = i;
                }
            }
        }
        return best;
    }
}

bool NewRpgBaseAction::IsQuestWorthDoing(Quest const* quest)
{
    bool isLowLevelQuest =
        bot->GetLevel() > (bot->GetQuestLevel(quest) + sWorld->getIntConfig(CONFIG_QUEST_LOW_LEVEL_HIDE_DIFF));

    if (isLowLevelQuest)
        return false;

    if (quest->IsRepeatable())
        return false;

    if (quest->IsSeasonal())
        return false;

    return true;
}

bool NewRpgBaseAction::IsQuestCapableDoing(Quest const* quest)
{
    bool highLevelQuest = bot->GetLevel() + 3 < bot->GetQuestLevel(quest);
    if (highLevelQuest)
        return false;

    // Elite quest and dungeon quest etc
    if (quest->GetType() != 0)
        return false;

    // now we only capable of doing solo quests
    if (quest->GetSuggestedPlayers() >= 2)
        return false;

    return true;
}

bool NewRpgBaseAction::OrganizeQuestLog()
{
    if (botAI->selfbotCycle.enabled && IsSelfBot(botAI->GetBot()))
        return false;

    int32 freeSlotNum = 0;

    for (uint16 i = 0; i < MAX_QUEST_LOG_SIZE; ++i)
    {
        uint32 questId = bot->GetQuestSlotQuestId(i);
        if (!questId)
            freeSlotNum++;
    }

    // it's ok if we have two more free slots
    if (freeSlotNum >= 2)
        return false;

    int32 dropped = 0;
    // remove quests that not worth doing or not capable of doing
    for (uint16 i = 0; i < MAX_QUEST_LOG_SIZE; ++i)
    {
        uint32 questId = bot->GetQuestSlotQuestId(i);
        if (!questId)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        if (!IsQuestWorthDoing(quest) || !IsQuestCapableDoing(quest) ||
            bot->GetQuestStatus(questId) == QUEST_STATUS_FAILED)
        {
            LOG_DEBUG("playerbots", "[New RPG] {} drop quest {}", bot->GetName(), questId);
            WorldPacket packet(CMSG_QUESTLOG_REMOVE_QUEST);
            packet << (uint8)i;
            WorldPackets::Quest::QuestLogRemoveQuest removeQuest(std::move(packet));
            removeQuest.Read();
            bot->GetSession()->HandleQuestLogRemoveQuest(removeQuest);
            if (botAI->GetMaster())
                botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
                    "new_rpg_quest_dropped",
                    "Quest dropped %quest",
                    {{"%quest", ChatHelper::FormatQuest(quest)}}));
            botAI->rpgStatistic.questDropped++;
            dropped++;
        }
    }

    // drop more than 8 quests at once to avoid repeated accept and drop
    if (dropped >= 8)
        return true;

    // remove festival/class quests and quests in different zone
    for (uint16 i = 0; i < MAX_QUEST_LOG_SIZE; ++i)
    {
        uint32 questId = bot->GetQuestSlotQuestId(i);
        if (!questId)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        const int64_t botZoneId = this->bot->GetZoneId();

        if (quest->GetZoneOrSort() < 0 || (quest->GetZoneOrSort() > 0 && quest->GetZoneOrSort() != botZoneId))
        {
            LOG_DEBUG("playerbots", "[New RPG] {} drop quest {}", bot->GetName(), questId);
            WorldPacket packet(CMSG_QUESTLOG_REMOVE_QUEST);
            packet << (uint8)i;
            WorldPackets::Quest::QuestLogRemoveQuest removeQuest(std::move(packet));
            removeQuest.Read();
            bot->GetSession()->HandleQuestLogRemoveQuest(removeQuest);
            if (botAI->GetMaster())
                botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
                    "new_rpg_quest_dropped",
                    "Quest dropped %quest",
                    {{"%quest", ChatHelper::FormatQuest(quest)}}));
            botAI->rpgStatistic.questDropped++;
            dropped++;
        }
    }

    if (dropped >= 8)
        return true;

    // clear quests log
    for (uint16 i = 0; i < MAX_QUEST_LOG_SIZE; ++i)
    {
        uint32 questId = bot->GetQuestSlotQuestId(i);
        if (!questId)
            continue;

        Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
        LOG_DEBUG("playerbots", "[New RPG] {} drop quest {}", bot->GetName(), questId);
        WorldPacket packet(CMSG_QUESTLOG_REMOVE_QUEST);
        packet << (uint8)i;
        WorldPackets::Quest::QuestLogRemoveQuest removeQuest(std::move(packet));
        removeQuest.Read();
        bot->GetSession()->HandleQuestLogRemoveQuest(removeQuest);
        if (botAI->GetMaster())
            botAI->TellMasterNoFacing(PlayerbotTextMgr::instance().GetBotTextOrDefault(
                "new_rpg_quest_dropped",
                "Quest dropped %quest",
                {{"%quest", ChatHelper::FormatQuest(quest)}}));
        botAI->rpgStatistic.questDropped++;
    }

    return true;
}

bool NewRpgBaseAction::SearchQuestGiverAndAcceptOrReward()
{
    if (botAI->selfbotCycle.enabled && IsSelfBot(botAI->GetBot()) && botAI->selfbotCycle.phase == 1)
        return false;

    OrganizeQuestLog();
    if (ObjectGuid npcOrGo = ChooseNpcOrGameObjectToInteract(true, 80.0f))
    {
        WorldObject* object = ObjectAccessor::GetWorldObject(*bot, npcOrGo);
        if (bot->CanInteractWithQuestGiver(object))
        {
            InteractWithNpcOrGameObjectForQuest(npcOrGo);
            ForceToWait(5000);
            return true;
        }
        return MoveWorldObjectTo(npcOrGo);
    }
    return false;
}

ObjectGuid NewRpgBaseAction::ChooseNpcOrGameObjectToInteract(bool questgiverOnly, float distanceLimit)
{
    GuidVector possibleTargets = AI_VALUE(GuidVector, "possible new rpg targets");
    GuidVector possibleGameObjects = AI_VALUE(GuidVector, "possible new rpg game objects");

    if (possibleTargets.empty() && possibleGameObjects.empty())
        return ObjectGuid();

    WorldObject* nearestObject = nullptr;
    for (ObjectGuid& guid : possibleTargets)
    {
        WorldObject* object = ObjectAccessor::GetWorldObject(*bot, guid);

        if (!object || !object->IsInWorld())
            continue;

        if (distanceLimit && bot->GetDistance(object) > distanceLimit)
            continue;

        if (CanInteractWithQuestGiver(object) && HasQuestToAcceptOrReward(object))
        {
            if (!nearestObject || bot->GetExactDist(nearestObject) > bot->GetExactDist(object))
                nearestObject = object;
            break;
        }
    }

    for (ObjectGuid& guid : possibleGameObjects)
    {
        WorldObject* object = ObjectAccessor::GetWorldObject(*bot, guid);

        if (!object || !object->IsInWorld())
            continue;

        if (distanceLimit && bot->GetDistance(object) > distanceLimit)
            continue;

        if (CanInteractWithQuestGiver(object) && HasQuestToAcceptOrReward(object))
        {
            if (!nearestObject || bot->GetExactDist(nearestObject) > bot->GetExactDist(object))
                nearestObject = object;
            break;
        }
    }

    if (nearestObject)
        return nearestObject->GetGUID();

    // No questgiver to accept or reward
    if (questgiverOnly)
        return ObjectGuid();

    if (possibleTargets.empty())
        return ObjectGuid();

    int idx = urand(0, possibleTargets.size() - 1);
    ObjectGuid guid = possibleTargets[idx];
    WorldObject* object = ObjectAccessor::GetCreatureOrPetOrVehicle(*bot, guid);
    if (!object)
        object = ObjectAccessor::GetGameObject(*bot, guid);

    if (object && object->IsInWorld())
    {
        return object->GetGUID();
    }
    return ObjectGuid();
}

bool NewRpgBaseAction::HasQuestToAcceptOrReward(WorldObject* object)
{
    bool const focused = botAI->selfbotCycle.enabled && IsSelfBot(bot) && bot->GetName() == "Brumecorne";
    uint32 const activeQuest = focused ? botAI->selfbotCycle.activeQuest : 0;
    ObjectGuid guid = object->GetGUID();
    bot->PrepareQuestMenu(guid);
    QuestMenu const& menu = bot->PlayerTalkClass->GetQuestMenu();
    if (menu.Empty())
        return false;

    for (uint8 idx = 0; idx < menu.GetMenuItemCount(); idx++)
    {
        QuestMenuItem const& item = menu.GetItem(idx);
        Quest const* quest = sObjectMgr->GetQuestTemplate(item.QuestId);
        if (!quest)
            continue;
        QuestStatus const& status = bot->GetQuestStatus(item.QuestId);
        if ((!focused || item.QuestId == activeQuest) && status == QUEST_STATUS_COMPLETE &&
            bot->CanRewardQuest(quest, 0, false))
        {
            return true;
        }
    }
    for (uint8 idx = 0; idx < menu.GetMenuItemCount(); idx++)
    {
        QuestMenuItem const& item = menu.GetItem(idx);
        Quest const* quest = sObjectMgr->GetQuestTemplate(item.QuestId);
        if (!quest)
            continue;

        QuestStatus const& status = bot->GetQuestStatus(item.QuestId);
        if (!activeQuest && status == QUEST_STATUS_NONE && bot->CanTakeQuest(quest, false) &&
            bot->CanAddQuest(quest, false) && IsQuestCapableDoing(quest) &&
            (focused ? !quest->IsRepeatable() && !quest->IsSeasonal() : IsQuestWorthDoing(quest)))
        {
            return true;
        }
    }
    return false;
}

static std::vector<float> GenerateRandomWeights(int n)
{
    std::vector<float> weights(n);
    float sum = 0.0;

    for (int i = 0; i < n; ++i)
    {
        weights[i] = rand_norm();
        sum += weights[i];
    }
    for (int i = 0; i < n; ++i)
    {
        weights[i] /= sum;
    }
    return weights;
}

bool NewRpgBaseAction::GetQuestPOIPosAndObjectiveIdx(uint32 questId, std::vector<POIInfo>& poiInfo, bool toComplete)
{
    Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
    if (!quest)
        return false;

    QuestPOIVector const* poiVector = sObjectMgr->GetQuestPOIVector(questId);
    if (!poiVector)
    {
        return false;
    }

    QuestStatusData const& q_status = bot->getQuestStatusMap().at(questId);
    bool const continueAcrossZones = botAI->selfbotCycle.enabled && IsSelfBot(bot);
    bool const focused = continueAcrossZones && bot->GetName() == "Brumecorne";

    if (toComplete && q_status.Status == QUEST_STATUS_COMPLETE)
    {
        for (QuestPOI const& qPoi : *poiVector)
        {
            if (qPoi.MapId != bot->GetMapId())
                continue;

            // not the poi pos to reward quest
            if (qPoi.ObjectiveIndex != -1)
                continue;

            if (qPoi.points.size() == 0)
                continue;

            float dx = 0, dy = 0;
            auto const weights = focused ? std::vector<float>(qPoi.points.size(), 1.0f / qPoi.points.size()) :
                GenerateRandomWeights(qPoi.points.size());
            for (size_t i = 0; i < qPoi.points.size(); i++)
            {
                QuestPOIPoint const& point = qPoi.points[i];
                dx += point.x * weights[i];
                dy += point.y * weights[i];
            }

            float const maxDistance = continueAcrossZones && questId == CompanionQuestDetour::QuestId ?
                3500.0f : 1500.0f;
            if (bot->GetDistance2d(dx, dy) >= maxDistance)
                continue;

            float dz = std::max(bot->GetMap()->GetHeight(dx, dy, MAX_HEIGHT), bot->GetMap()->GetWaterLevel(dx, dy));

            if (dz == INVALID_HEIGHT || dz == VMAP_INVALID_HEIGHT_VALUE)
                continue;

            if (!continueAcrossZones &&
                bot->GetZoneId() != bot->GetMap()->GetZoneId(bot->GetPhaseMask(), dx, dy, dz))
                continue;

            poiInfo.push_back({{dx, dy}, qPoi.ObjectiveIndex});
        }

        if (poiInfo.empty())
            return false;

        return true;
    }

    if (q_status.Status != QUEST_STATUS_INCOMPLETE)
        return false;

    // Get incomplete quest objective index
    std::vector<int32> incompleteObjectiveIdx;
    for (int i = 0; i < QUEST_OBJECTIVES_COUNT; i++)
    {
        int32 npcOrGo = quest->RequiredNpcOrGo[i];
        if (!npcOrGo)
            continue;

        if (q_status.CreatureOrGOCount[i] < quest->RequiredNpcOrGoCount[i])
            incompleteObjectiveIdx.push_back(i);
    }
    for (int i = 0; i < QUEST_ITEM_OBJECTIVES_COUNT; i++)
    {
        uint32 itemId = quest->RequiredItemId[i];
        if (!itemId)
            continue;

        if (q_status.ItemCount[i] < quest->RequiredItemCount[i])
            incompleteObjectiveIdx.push_back(QUEST_OBJECTIVES_COUNT + i);
    }

    // Get POIs to go
    for (QuestPOI const& qPoi : *poiVector)
    {
        if (qPoi.MapId != bot->GetMapId())
            continue;

        bool inComplete = false;
        for (uint32 objective : incompleteObjectiveIdx)
        {
            if (qPoi.ObjectiveIndex == static_cast<int32>(objective))
            {
                inComplete = true;
                break;
            }
        }
        if (!inComplete)
            continue;
        if (qPoi.points.size() == 0)
            continue;
        float dx = 0, dy = 0;
        auto const weights = focused ? std::vector<float>(qPoi.points.size(), 1.0f / qPoi.points.size()) :
                GenerateRandomWeights(qPoi.points.size());
        for (size_t i = 0; i < qPoi.points.size(); i++)
        {
            QuestPOIPoint const& point = qPoi.points[i];
            dx += point.x * weights[i];
            dy += point.y * weights[i];
        }

        if (bot->GetDistance2d(dx, dy) >= 1500.0f)
            continue;

        float dz = std::max(bot->GetMap()->GetHeight(dx, dy, MAX_HEIGHT), bot->GetMap()->GetWaterLevel(dx, dy));

        if (dz == INVALID_HEIGHT || dz == VMAP_INVALID_HEIGHT_VALUE)
            continue;

        if (!continueAcrossZones &&
            bot->GetZoneId() != bot->GetMap()->GetZoneId(bot->GetPhaseMask(), dx, dy, dz))
            continue;

        poiInfo.push_back({{dx, dy}, qPoi.ObjectiveIndex});
    }

    if (poiInfo.size() == 0)
    {
        // LOG_DEBUG("playerbots", "[New rpg] {}: No available poi can be found for quest {}", bot->GetName(), questId);
        return false;
    }

    return true;
}

WorldPosition NewRpgBaseAction::SelectRandomGrindPos(Player* bot)
{
    std::vector<WorldLocation> const& locs = sTravelMgr.GetLocsPerLevelCache(bot->GetLevel());
    float hiRange = 500.0f;
    float loRange = 2500.0f;
    if (bot->GetLevel() < 5)
    {
        hiRange /= 3;
        loRange /= 3;
    }
    std::vector<WorldLocation> lo_prepared_locs, hi_prepared_locs;

    bool inCity = false;
    if (AreaTableEntry const* zone = sAreaTableStore.LookupEntry(bot->GetZoneId()))
    {
        if (zone->flags & AREA_FLAG_CAPITAL)
            inCity = true;
    }

    for (auto& loc : locs)
    {
        if (bot->GetMapId() != loc.GetMapId())
            continue;

        if (bot->GetExactDist(loc) > 2500.0f)
            continue;

        if (!inCity && bot->GetMap()->GetZoneId(bot->GetPhaseMask(), loc.GetPositionX(), loc.GetPositionY(),
                                                loc.GetPositionZ()) != bot->GetZoneId())
            continue;

        if (bot->GetExactDist(loc) < hiRange)
        {
            hi_prepared_locs.push_back(loc);
        }

        if (bot->GetExactDist(loc) < loRange)
        {
            lo_prepared_locs.push_back(loc);
        }
    }
    WorldPosition dest{};
    if (urand(1, 100) <= 50 && !hi_prepared_locs.empty())
    {
        uint32 idx = urand(0, hi_prepared_locs.size() - 1);
        dest = hi_prepared_locs[idx];
    }
    else if (!lo_prepared_locs.empty())
    {
        uint32 idx = urand(0, lo_prepared_locs.size() - 1);
        dest = lo_prepared_locs[idx];
    }
    LOG_DEBUG("playerbots", "[New RPG] Bot {} select random grind pos Map:{} X:{} Y:{} Z:{} ({}+{} available in {})",
              bot->GetName(), dest.GetMapId(), dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ(),
              hi_prepared_locs.size(), lo_prepared_locs.size() - hi_prepared_locs.size(), locs.size());
    return dest;
}

WorldPosition NewRpgBaseAction::SelectRandomCampPos(Player* bot)
{
    const std::vector<WorldLocation> locs = sTravelMgr.GetTravelHubs(bot);

    bool inCity = false;

    if (AreaTableEntry const* zone = sAreaTableStore.LookupEntry(bot->GetZoneId()))
    {
        if (zone->flags & AREA_FLAG_CAPITAL)
            inCity = true;
    }

    std::vector<WorldLocation> prepared_locs;
    for (auto& loc : locs)
    {
        if (bot->GetMapId() != loc.GetMapId())
            continue;

        float range = bot->GetLevel() <= 5 ? 500.0f : 2500.0f;
        if (bot->GetExactDist(loc) > range)
            continue;

        if (bot->GetExactDist(loc) < 50.0f)
            continue;

        if (!inCity && bot->GetMap()->GetZoneId(bot->GetPhaseMask(), loc.GetPositionX(), loc.GetPositionY(),
                                                loc.GetPositionZ()) != bot->GetZoneId())
            continue;

        prepared_locs.push_back(loc);
    }
    WorldPosition dest{};
    if (!prepared_locs.empty())
    {
        uint32 idx = urand(0, prepared_locs.size() - 1);
        dest = prepared_locs[idx];
    }
    LOG_DEBUG("playerbots", "[New RPG] Bot {} select random inn keeper pos Map:{} X:{} Y:{} Z:{} ({} available in {})",
              bot->GetName(), dest.GetMapId(), dest.GetPositionX(), dest.GetPositionY(), dest.GetPositionZ(),
              prepared_locs.size(), locs.size());
    return dest;
}

bool NewRpgBaseAction::SelectRandomFlightTaxiNode(uint32& flightMasterEntry, WorldPosition& flightMasterPos, std::vector<uint32>& path)
{
    TravelMgr::FlightMasterInfo const* info = sTravelMgr.GetNearestFlightMasterInfo(bot);
    if (!info)
        return false;

    std::vector<std::vector<uint32>> availablePaths = sTravelMgr.GetOptimalFlightDestinations(bot);
    if (availablePaths.empty())
        return false;

    flightMasterEntry = info->templateEntry;
    flightMasterPos = info->pos;
    path = availablePaths[urand(0, availablePaths.size() - 1)];
    LOG_DEBUG("playerbots", "[New RPG] Bot {} select random flight taxi node from:{} (node {}) to:{} ({} available)",
              bot->GetName(), flightMasterEntry, path[0], path[path.size() - 1], availablePaths.size());
    return true;
}

bool NewRpgBaseAction::RandomChangeStatus(std::vector<NewRpgStatus> candidateStatus)
{
    std::vector<NewRpgStatus> availableStatus;
    uint32 probSum = 0;
    for (NewRpgStatus status : candidateStatus)
    {
        if (sPlayerbotAIConfig.RpgStatusProbWeight[status] == 0)
            continue;

        if (CheckRpgStatusAvailable(status))
        {
            availableStatus.push_back(status);
            probSum += sPlayerbotAIConfig.RpgStatusProbWeight[status];
        }
    }
    // Safety check. Default to "rest" if all RPG weights = 0
    if (availableStatus.empty() || probSum == 0)
    {
        botAI->rpgInfo.ChangeToRest();
        bot->SetStandState(UNIT_STAND_STATE_SIT);
        return true;
    }
    uint32 rand = urand(1, probSum);
    uint32 accumulate = 0;
    NewRpgStatus chosenStatus = RPG_STATUS_END;
    for (NewRpgStatus status : availableStatus)
    {
        accumulate += sPlayerbotAIConfig.RpgStatusProbWeight[status];
        if (accumulate >= rand)
        {
            chosenStatus = status;
            break;
        }
    }

    switch (chosenStatus)
    {
        case RPG_WANDER_RANDOM:
        {
            botAI->rpgInfo.ChangeToWanderRandom();
            return true;
        }
        case RPG_WANDER_NPC:
        {
            botAI->rpgInfo.ChangeToWanderNpc();
            return true;
        }
        case RPG_GO_GRIND:
        {
            WorldPosition pos = SelectRandomGrindPos(bot);
            if (pos != WorldPosition())
            {
                botAI->rpgInfo.ChangeToGoGrind(pos);
                return true;
            }
            return false;
        }
        case RPG_GO_CAMP:
        {
            WorldPosition pos = SelectRandomCampPos(bot);
            if (pos != WorldPosition())
            {
                botAI->rpgInfo.ChangeToGoCamp(pos);
                return true;
            }
            return false;
        }
        case RPG_DO_QUEST:
        {
            std::vector<uint32> availableQuests;
            for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
            {
                uint32 questId = bot->GetQuestSlotQuestId(slot);
                if (botAI->lowPriorityQuest.find(questId) != botAI->lowPriorityQuest.end())
                    continue;

                std::vector<POIInfo> poiInfo;
                if (GetQuestPOIPosAndObjectiveIdx(questId, poiInfo, true))
                {
                    availableQuests.push_back(questId);
                }
            }
            if (availableQuests.size())
            {
                uint32 questId = availableQuests[urand(0, availableQuests.size() - 1)];
                Quest const* quest = sObjectMgr->GetQuestTemplate(questId);
                if (quest)
                {
                    botAI->rpgInfo.ChangeToDoQuest(questId, quest);
                    return true;
                }
            }
            return false;
        }
        case RPG_TRAVEL_FLIGHT:
        {
            uint32 flightMasterEntry = 0;
            WorldPosition flightMasterPos;
            std::vector<uint32> path;
            if (SelectRandomFlightTaxiNode(flightMasterEntry, flightMasterPos, path))
            {
                botAI->rpgInfo.ChangeToTravelFlight(flightMasterEntry, flightMasterPos, path);
                return true;
            }
            return false;
        }
        case RPG_IDLE:
        {
            botAI->rpgInfo.ChangeToIdle();
            return true;
        }
        case RPG_REST:
        {
            botAI->rpgInfo.ChangeToRest();
            bot->SetStandState(UNIT_STAND_STATE_SIT);
            return true;
        }
        case RPG_OUTDOOR_PVP:
        {
            botAI->rpgInfo.ChangeToOutdoorPvp();
            return true;
        }
        default:
        {
            botAI->rpgInfo.ChangeToRest();
            bot->SetStandState(UNIT_STAND_STATE_SIT);
            return true;
        }
    }
    return false;
}

bool NewRpgBaseAction::CheckRpgStatusAvailable(NewRpgStatus status)
{
    switch (status)
    {
        case RPG_IDLE:
        case RPG_REST:
            return true;
        case RPG_WANDER_RANDOM:
        {
            Unit* target = AI_VALUE(Unit*, "grind target");
            return target != nullptr;
        }
        case RPG_GO_GRIND:
        {
            WorldPosition pos = SelectRandomGrindPos(bot);
            return pos != WorldPosition();
        }
        case RPG_GO_CAMP:
        {
            WorldPosition pos = SelectRandomCampPos(bot);
            return pos != WorldPosition();
        }
        case RPG_WANDER_NPC:
        {
            GuidVector possibleTargets = AI_VALUE(GuidVector, "possible new rpg targets");
            return possibleTargets.size() >= 3;
        }
        case RPG_DO_QUEST:
        {
            std::vector<uint32> availableQuests;
            for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
            {
                uint32 questId = bot->GetQuestSlotQuestId(slot);
                if (botAI->lowPriorityQuest.find(questId) != botAI->lowPriorityQuest.end())
                    continue;

                std::vector<POIInfo> poiInfo;
                if (GetQuestPOIPosAndObjectiveIdx(questId, poiInfo, true))
                {
                    return true;
                }
            }
            return false;
        }
        case RPG_TRAVEL_FLIGHT:
        {
            uint32 flightMasterEntry = 0;
            WorldPosition flightMasterPos;
            std::vector<uint32> path;
            return SelectRandomFlightTaxiNode(flightMasterEntry, flightMasterPos, path);
        }
        case RPG_OUTDOOR_PVP:
        {
            if (!bot->IsPvP())
                return false;
            uint32 zoneId = bot->GetZoneId();
            if (zoneId == AREA_NAGRAND)
                return false;

            OutdoorPvP* outdoorPvP = sOutdoorPvPMgr->GetOutdoorPvPToZoneId(zoneId);
            return outdoorPvP != nullptr;
        }
        default:
            return false;
    }
    return false;
}
