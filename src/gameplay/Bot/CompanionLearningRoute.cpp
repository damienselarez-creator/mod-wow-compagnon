#include "CompanionLearningRoute.h"

#include "AreaDefines.h"
#include "CompanionFarmTravelPolicy.h"
#include "Map.h"
#include "Log.h"
#include "MoveSpline.h"
#include "PathGenerator.h"
#include "Player.h"
#include "Timer.h"
#include "TravelMgr.h"
#include "pbc_json.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace
{
    namespace fs = std::filesystem;

    constexpr uint32 PilotQuest = 861;
    constexpr uint32 MapId = 1;
    constexpr uint32 AdviceLimit = 15000;
    constexpr uint32 IncidentLimit = 60000;
    constexpr uint32 CheckInterval = 250;
    constexpr char TwoRelays[] = "native-two-relays";
    constexpr char WestRelay[] = "native-clearance-relay";
    constexpr char DirectCorridor[] = "native-direct-corridor";

    fs::path const& Exchange()
    {
        static fs::path const path = []
        {
            char const* configured = std::getenv("COMPANION_LEARNING_EXCHANGE");
            fs::path candidate = configured ? fs::path(configured) : fs::path{};
            std::error_code error;
            return candidate.is_absolute() && fs::is_directory(candidate / "requests", error) &&
                fs::is_directory(candidate / "replies", error) && fs::is_directory(candidate / "outcomes", error) ?
                candidate : fs::path{};
        }();
        return path;
    }

    std::string Revision()
    {
        static std::atomic<uint64> serial{0};
        auto const stamp = std::chrono::system_clock::now().time_since_epoch().count();
        return std::to_string(stamp) + "-" + std::to_string(++serial);
    }

    pbc_json Context(uint32 phase)
    {
        return {{"map", MapId}, {"phase", phase}, {"obstacle", "thunder-bluff-upper-ramp-to-melor"},
            {"compatibility", "kalimdor-ground-861-replay-v1"}};
    }

    bool Publish(char const* channel, std::string const& id, pbc_json const& data)
    {
        auto const path = Exchange() / channel / (id + ".json");
        auto temp = path;
        temp += "." + Revision() + ".tmp";
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output)
            return false;
        output << data.dump() << '\n';
        output.close();
        std::error_code error;
        if (output)
        {
            fs::rename(temp, path, error);
            if (!error)
                return true;
        }
        fs::remove(temp, error);
        return false;
    }

    pbc_json ReadReply(std::string const& revision)
    {
        std::ifstream input(Exchange() / "replies" / (revision + ".json"), std::ios::binary);
        if (!input)
            return {};
        char buffer[4097];
        input.read(buffer, sizeof(buffer));
        if (input.gcount() == sizeof(buffer) || input.bad())
            return {};
        auto reply = pbc_json::parse(buffer, buffer + input.gcount(), nullptr, false);
        if (!reply.is_object() || !reply.contains("revision") || reply["revision"] != revision)
            return {};
        return reply;
    }

    bool Grounded(Player* bot)
    {
        return bot->IsAlive() && !bot->IsInCombat() && !bot->IsNonMeleeSpellCast(false) && !bot->IsFlying() &&
            !bot->IsFalling() && !bot->IsBeingTeleported() && !bot->GetTransport() && !bot->GetVehicle();
    }

    bool Near(Player* bot, G3D::Vector3 const& point)
    {
        return bot->GetExactDist2d(point.x, point.y) < 1.15f &&
            std::abs(bot->GetPositionZ() - point.z) < 1.05f;
    }
}

bool CompanionLearningRoute::Enabled()
{
    return !Exchange().empty();
}

bool CompanionLearningRoute::Begin(Player* bot, WorldPosition const& destination)
{
    if (!Enabled() || Started() || !Grounded(bot) || bot->GetMapId() != MapId ||
        bot->GetZoneId() != AREA_THUNDER_BLUFF || bot->GetQuestStatus(PilotQuest) != QUEST_STATUS_COMPLETE ||
        bot->GetExactDist2d(-1380.2076f, -44.0249f) > 5.0f ||
        destination.GetExactDist2d(-1413.0f, -126.0f) > 8.0f)
        return false;

    _revision = Revision();
    _phase = bot->GetPhaseMask();
    _origin = {bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ()};
    _destination = {destination.GetPositionX(), destination.GetPositionY(), destination.GetPositionZ()};
    _startedAt = getMSTime();
    _stage = Stage::Awaiting;
    Record(bot, "native_route_exhausted", DirectCorridor, "native_ground_corridor_and_short_steps_rejected");

    pbc_json const request = {
        {"revision", _revision}, {"trigger", "stalled"}, {"context", Context(_phase)},
        {"attempted", pbc_json::array({DirectCorridor})}, {"options", pbc_json::array({TwoRelays, WestRelay})},
        {"observation", {
            {"immediate", "Le moteur refuse les pas directs et courts au virage de la rampe. "
                "La sortie ouest a une continuité de sol compatible avec la marche."},
            {"quest", "Le chemin du chasseur est complet à 4/4. Rejoindre Melor sans perdre l'objectif courant."},
            {"progression", "Rendre la quête avant de reprendre la formation et la recherche d'un foyer."}}},
        {"option_effects", {
            {TwoRelays, "Atteindre le coude et le haut de la rampe puis tester la marche directe vers Melor. "
                "Le contrôle de collision au-delà du haut reste à vérifier."},
            {WestRelay, "Atteindre le coude et le haut puis rejoindre le sol à l'ouest avant de reprendre vers Melor. "
                "Chaque tronçon sera vérifié par le moteur."}}}
    };
    if (Publish("requests", _revision, request))
        LOG_INFO("playerbots.companion", "[CompanionLearning] request revision={} quest={} phase={}",
            _revision, PilotQuest, _phase);
    else
        Choose(bot, WestRelay, "exchange_unavailable");
    return true;
}

bool CompanionLearningRoute::ControlsQuest(Player* bot, uint32 quest) const
{
    return (_stage == Stage::Awaiting || _stage == Stage::Crossing) && quest == PilotQuest &&
        bot->GetMapId() == MapId && bot->GetPhaseMask() == _phase &&
        bot->GetQuestStatus(PilotQuest) == QUEST_STATUS_COMPLETE;
}

void CompanionLearningRoute::Choose(Player* bot, std::string option, char const* source)
{
    _option = std::move(option);
    _triedTwoRelays |= _option == TwoRelays;
    _triedWest |= _option == WestRelay;
    _stage = Stage::Crossing;
    _step = Near(bot, CompanionRamp::Crest) ? 2 : Near(bot, CompanionRamp::Bend) ? 1 : 0;
    _rejections = 0;
    LOG_INFO("playerbots.companion", "[CompanionLearning] choose revision={} source={} option={}",
        _revision, source, _option);
}

void CompanionLearningRoute::Record(Player* bot, char const* event, std::string const& option,
    char const* evidence) const
{
    auto const episode = _revision + "-" + option;
    bool const written = Publish("outcomes", episode, {{"episode", episode}, {"context", Context(_phase)},
        {"option", option}, {"event", event}, {"evidence", evidence}});
    LOG_INFO("playerbots.companion", "[CompanionLearning] outcome episode={} result={} proof={} persisted={} "
        "position=({},{},{})",
        episode, event, evidence, written, bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
}

bool CompanionLearningRoute::Drive(Player* bot, WorldPosition const& destination, Move const& move)
{
    if (_stage == Stage::Idle || _stage == Stage::Closed)
        return false;
    if (!ControlsQuest(bot, PilotQuest) || bot->GetZoneId() != AREA_THUNDER_BLUFF ||
        destination.GetExactDist2d(_destination.x, _destination.y) > 2.0f ||
        GetMSTimeDiffToNow(_startedAt) > IncidentLimit)
    {
        _stage = Stage::Closed;
        LOG_INFO("playerbots.companion", "[CompanionLearning] cancelled revision={} reason=state_changed_or_expired",
            _revision);
        return false;
    }

    if (!Grounded(bot))
        return true;
    if (_lastCheck && GetMSTimeDiffToNow(_lastCheck) < CheckInterval)
        return true;
    _lastCheck = getMSTime();

    if (_stage == Stage::Awaiting)
    {
        if (bot->GetExactDist(_origin.x, _origin.y, _origin.z) > 2.0f)
        {
            _stage = Stage::Closed;
            LOG_INFO("playerbots.companion", "[CompanionLearning] cancelled revision={} reason=origin_changed",
                _revision);
            return false;
        }
        auto const reply = ReadReply(_revision);
        if (reply.is_object() && reply.contains("option") && reply["option"].is_string() &&
            reply.contains("source") && reply["source"].is_string())
        {
            auto const option = reply["option"].get<std::string>();
            auto const source = reply["source"].get<std::string>();
            if ((option == TwoRelays || option == WestRelay) &&
                (source == "memory" || source == "api" || source == "fallback"))
                Choose(bot, option, source.c_str());
        }
        if (_stage == Stage::Awaiting)
        {
            if (GetMSTimeDiffToNow(_startedAt) < AdviceLimit)
                return true;
            Choose(bot, WestRelay, "local_timeout");
        }
    }

    auto const& point = _step == 0 ? CompanionRamp::Bend : _step == 1 ? CompanionRamp::Crest :
        _option == WestRelay ? CompanionRamp::WestExit : _destination;
    if (_splineId)
    {
        if (*_splineId == bot->movespline->GetId())
        {
            if (!bot->movespline->Finalized() || bot->isMoving())
                return true;
            if (Near(bot, _splineEnd) && Near(bot, point))
            {
                ++_step;
                _rejections = 0;
                _splineId.reset();
                if (_step < 3)
                    return true;

                Record(bot, "native_segment_completed", _option, "ground_spline_finished_at_verified_exit");
                _stage = Stage::Closed;
                return false;
            }
        }
        // Interrupted or replaced movement is not evidence that the route is blocked.
        _splineId.reset();
        return true;
    }
    if (bot->isMoving())
        return true;
    if (move(point))
    {
        _splineId = bot->movespline->GetId();
        _splineEnd = bot->movespline->FinalDestination();
        LOG_INFO("playerbots.companion", "[CompanionLearning] move revision={} option={} step={} spline={}",
            _revision, _option, _step, *_splineId);
        return true;
    }
    if (++_rejections < 3)
        return true;

    Record(bot, "native_route_exhausted", _option, "native_move_rejected_three_times_with_actor_ready");
    if (!_triedWest)
        Choose(bot, WestRelay, "native_recovery");
    else if (!_triedTwoRelays)
        Choose(bot, TwoRelays, "native_recovery");
    else
        _stage = Stage::Closed;
    return _stage != Stage::Closed;
}

namespace
{
    constexpr float DetourRadius = 15.0f;
    constexpr uint32 SamplesPerCheck = 18;

    G3D::Vector3 PositionOf(Player* bot)
    {
        return {bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ()};
    }

    pbc_json Point(G3D::Vector3 const& value)
    {
        return pbc_json::array({value.x, value.y, value.z});
    }

    bool ReadPoint(pbc_json const& value, G3D::Vector3& result)
    {
        if (!value.is_array() || value.size() != 3 ||
            !value[0].is_number() || !value[1].is_number() || !value[2].is_number())
            return false;
        result = {value[0].get<float>(), value[1].get<float>(), value[2].get<float>()};
        return std::isfinite(result.x) && std::isfinite(result.y) && std::isfinite(result.z);
    }

    bool Walkable(Player* bot, G3D::Vector3 const& start, G3D::Vector3 const& goal, G3D::Vector3& reached)
    {
        PathGenerator path(bot);
        if (!path.CalculatePath(start.x, start.y, start.z, goal.x, goal.y, goal.z, false) ||
            path.GetPathType() != PATHFIND_NORMAL || path.GetPath().size() < 2)
            return false;

        auto const& points = path.GetPath();
        reached = points.back();
        if ((reached - goal).length() > 1.15f)
            return false;

        for (std::size_t i = 1; i < points.size(); ++i)
        {
            auto const& from = points[i - 1];
            auto const& to = points[i];
            if (!bot->GetMap()->isInLineOfSight(from.x, from.y, from.z + 0.5f, to.x, to.y, to.z + 0.5f,
                    bot->GetPhaseMask(), LINEOFSIGHT_ALL_CHECKS, VMAP::ModelIgnoreFlags::Nothing))
                return false;
        }
        return true;
    }

    bool ActiveQuest(Player* bot, uint32 quest)
    {
        if (!quest)
            return false;
        QuestStatus const status = bot->GetQuestStatus(quest);
        return status == QUEST_STATUS_INCOMPLETE || status == QUEST_STATUS_COMPLETE;
    }

    pbc_json DetourContext(uint32 map, uint32 phase, std::string const& scene)
    {
        return {{"map", map}, {"phase", phase}, {"obstacle", scene}, {"compatibility", "kalimdor-ground-860-v1"}};
    }

    std::string PlanId(std::vector<G3D::Vector3> const& points)
    {
        std::string positions;
        for (auto const& point : points)
            positions += std::to_string(std::lround(4.0f * point.x)) + "/" +
                std::to_string(std::lround(4.0f * point.y)) + "/" + std::to_string(std::lround(4.0f * point.z)) + "|";
        uint64 hash = 14695981039346656037ULL;
        for (unsigned char ch : positions)
        {
            hash ^= ch;
            hash *= 1099511628211ULL;
        }
        return "native-detour-" + std::to_string(hash);
    }

    bool RestoreDetour(Player* bot, fs::path const& path, G3D::Vector3 const& origin, std::string& option,
        std::vector<G3D::Vector3>& points, float& nearest)
    {
        std::ifstream input(path, std::ios::binary);
        if (!input)
            return false;
        char buffer[4097];
        input.read(buffer, sizeof(buffer));
        if (input.gcount() == sizeof(buffer) || input.bad())
            return false;
        auto const plan = pbc_json::parse(buffer, buffer + input.gcount(), nullptr, false);
        if (!plan.is_object() || !plan.contains("origin") || !plan.contains("points") ||
            !plan["points"].is_array() || plan["points"].size() != 2 || !plan.contains("option") ||
            !plan["option"].is_string())
            return false;
        G3D::Vector3 recordedOrigin, bend, end, reachedBend, reachedEnd;
        if (!ReadPoint(plan["origin"], recordedOrigin) || !ReadPoint(plan["points"][0], bend) ||
            !ReadPoint(plan["points"][1], end))
            return false;

        float const distance = (origin - recordedOrigin).length();
        if (distance > nearest || (bend - origin).length() > 25.0f || (end - bend).length() > 125.0f)
            return false;
        std::vector<G3D::Vector3> candidate{bend, end};
        auto id = PlanId(candidate);
        if ((distance == nearest && !option.empty() && id >= option) || plan["option"] != id ||
            !Walkable(bot, origin, bend, reachedBend) || !Walkable(bot, reachedBend, end, reachedEnd))
            return false;

        nearest = distance;
        points = std::move(candidate);
        option = std::move(id);
        return true;
    }

    bool RestoreNearestDetour(Player* bot, std::string const& scene, G3D::Vector3 const& origin, std::string& option,
        std::vector<G3D::Vector3>& points)
    {
        auto const plans = Exchange() / "plans";
        float nearest = 9.0f;
        RestoreDetour(bot, plans / (scene + ".json"), origin, option, points, nearest);

        std::error_code error;
        fs::directory_iterator entry(plans / scene, error), end;
        for (; !error && entry != end; entry.increment(error))
        {
            std::error_code typeError;
            if (entry->path().extension() == ".json" && entry->is_regular_file(typeError))
                RestoreDetour(bot, entry->path(), origin, option, points, nearest);
        }
        return !option.empty();
    }
}

bool CompanionQuestDetour::SameLeg(Player* bot, WorldPosition const& destination, uint32 quest) const
{
    return quest == _quest && ActiveQuest(bot, quest) && bot->GetMapId() == _map &&
        bot->GetPhaseMask() == _phase && destination.GetMapId() == _map &&
        destination.GetExactDist(_destination.x, _destination.y, _destination.z) < 3.0f;
}

bool CompanionQuestDetour::Begin(Player* bot, WorldPosition const& destination, uint32 quest, bool discover)
{
    if (!CompanionLearningRoute::Enabled() || !Grounded(bot) || bot->isMoving() || !ActiveQuest(bot, quest) ||
        bot->GetMapId() != destination.GetMapId() || bot->GetExactDist(destination) > 350.0f)
        return false;
    if (_stage != Stage::Idle && SameLeg(bot, destination, quest) && (PositionOf(bot) - _origin).length() < 18.0f)
        return false;

    *this = {};
    _origin = PositionOf(bot);
    _destination = {destination.GetPositionX(), destination.GetPositionY(), destination.GetPositionZ()};
    _map = bot->GetMapId();
    _phase = bot->GetPhaseMask();
    _quest = quest;
    _memoryOnly = !discover;
    _startedAt = getMSTime();
    _revision = Revision();
    // Keep the existing key for plans written by the original pilot. The active quest is not part of this key.
    _context = fmt::format("quest860-leg-{}-{}-{}-{}", _map, _phase, std::lround(_destination.x / 2.0f),
        std::lround(_destination.y / 2.0f));

    if (RestoreNearestDetour(bot, _context, _origin, _option, _points))
    {
        pbc_json const request = {
            {"revision", _revision}, {"trigger", "stalled"}, {"context", DetourContext(_map, _phase, _context)},
            {"attempted", pbc_json::array()}, {"options", pbc_json::array({_option})},
            {"memory_only", _memoryOnly}, {"observation", {
                {"immediate", "Le trajet natif est refusé. Un détour antérieur vient de passer les contrôles du moteur."},
                {"quest", fmt::format("Poursuivre la quête {} en cours.", _quest)},
                {"progression", "Reprendre l’objectif du compagnon après le passage."}}},
            {"option_effects", {{_option, "Reprendre le détour piéton local revalidé avant de poursuivre."}}}
        };
        if (Publish("requests", _revision, request))
        {
            _stage = Stage::Awaiting;
            _restoredPlan = true;
            LOG_INFO("playerbots.companion", "[CompanionQuestDetour] request revision={} quest={} option={} bot={}",
                _revision, _quest, _option, bot->GetName());
            return true;
        }
    }

    if (_memoryOnly)
    {
        _stage = Stage::Closed;
        return false;
    }
    return StartSearch(bot);
}

bool CompanionQuestDetour::StartSearch(Player* bot)
{
    PathGenerator guide(bot);
    guide.SetUseStraightPath(true);
    guide.CalculatePath(_destination.x, _destination.y, _destination.z);
    for (float distance : {34.0f, 60.0f, 96.0f})
    {
        G3D::Vector3 target;
        if (!CompanionFarm::NextRouteStep(guide.GetPath(), distance, target) || (target - _origin).length() < 19.0f)
            continue;
        bot->UpdateAllowedPositionZ(target.x, target.y, target.z);
        if (_targets.empty() || (target - _targets.back()).length() > 2.0f)
            _targets.push_back(target);
    }
    if (_targets.empty())
    {
        _stage = Stage::Closed;
        return false;
    }

    for (float x = -DetourRadius; x <= DetourRadius; x += 1.5f)
        for (float y = -DetourRadius; y <= DetourRadius; y += 1.5f)
        {
            float const distance = std::hypot(x, y);
            if (distance < 3.0f || distance > DetourRadius)
                continue;
            G3D::Vector3 sample = _origin + G3D::Vector3(x, y, 0.0f);
            bot->UpdateAllowedPositionZ(sample.x, sample.y, sample.z);
            if (std::abs(sample.z - _origin.z) < 5.0f)
                _samples.push_back(sample);
        }
    std::stable_sort(_samples.begin(), _samples.end(), [this](G3D::Vector3 const& a, G3D::Vector3 const& b)
    {
        return (a - _targets.front()).squaredLength() < (b - _targets.front()).squaredLength();
    });
    _stage = Stage::Searching;
    LOG_INFO("playerbots.companion", "[CompanionQuestDetour] discover revision={} quest={} origin=({},{},{}) "
        "leg=({},{},{}) samples={}", _revision, QuestId, _origin.x, _origin.y, _origin.z,
        _destination.x, _destination.y, _destination.z, _samples.size());
    return true;
}

bool CompanionQuestDetour::Discover(Player* bot)
{
    for (uint32 tries = 0; tries < SamplesPerCheck && _nextSample < _samples.size(); ++tries)
    {
        G3D::Vector3 bend, reached;
        if (!Walkable(bot, _origin, _samples[_nextSample++], bend))
            continue;

        for (auto const& target : _targets)
        {
            if ((target - bend).length() < 8.0f || !Walkable(bot, bend, target, reached))
                continue;
            std::vector<G3D::Vector3> points{bend, reached};
            auto option = PlanId(points);
            if (option == _excludedOption)
                continue;
            _points = std::move(points);
            _option = std::move(option);
            _stage = Stage::Crossing;
            _restoredPlan = false;
            LOG_INFO("playerbots.companion", "[CompanionQuestDetour] choose revision={} source=discovery option={} "
                "tested={} via=({},{},{}) exit=({},{},{}) bot={} quest={}", _revision, _option, _nextSample,
                bend.x, bend.y, bend.z, reached.x, reached.y, reached.z, bot->GetName(), _quest);
            return true;
        }
    }
    if (_nextSample >= _samples.size())
    {
        LOG_INFO("playerbots.companion", "[CompanionQuestDetour] no_route revision={} tested={}", _revision, _nextSample);
        _stage = Stage::Closed;
        return false;
    }
    return true;
}

bool CompanionQuestDetour::Remember() const
{
    std::error_code error;
    auto const channel = "plans/" + _context;
    fs::create_directories(Exchange() / channel, error);
    return !error && Publish(channel.c_str(), _option,
        {{"origin", Point(_origin)}, {"points", pbc_json::array({Point(_points[0]), Point(_points[1])})},
         {"option", _option}});
}

void CompanionQuestDetour::Complete(Player* bot, bool success)
{
    bool const saved = success ? (_restoredPlan || Remember()) : !_memoryOnly;
    auto const episode = _revision + "-" + _option;
    char const* result = success ? "native_segment_completed" : "native_route_exhausted";
    char const* proof = success ? "native_splines_finished_at_detour_exit" : "verified_detour_moves_refused";
    bool const written = saved && Publish("outcomes", episode, {{"episode", episode},
        {"context", DetourContext(_map, _phase, _context)}, {"option", _option}, {"event", result}, {"evidence", proof}});
    LOG_INFO("playerbots.companion", "[CompanionQuestDetour] outcome episode={} quest={} result={} persisted={} "
        "position=({},{},{}) bot={}", episode, _quest, result, written, bot->GetPositionX(), bot->GetPositionY(),
        bot->GetPositionZ(), bot->GetName());
    _stage = Stage::Closed;
}

bool CompanionQuestDetour::ReachedPoint(Player* bot) const
{
    return _splineId && *_splineId == bot->movespline->GetId() && bot->movespline->Finalized() &&
        !bot->isMoving() && Near(bot, _splineEnd) && Near(bot, _points[_point]);
}

void CompanionQuestDetour::FinishLeg(Player* bot, WorldPosition const& destination, uint32 quest)
{
    if (_stage == Stage::Crossing && _point + 1 == _points.size() && SameLeg(bot, destination, quest) && Grounded(bot) &&
        GetMSTimeDiffToNow(_startedAt) <= IncidentLimit && ReachedPoint(bot))
        Complete(bot, true);
}

bool CompanionQuestDetour::Drive(Player* bot, WorldPosition const& destination, uint32 quest, Move const& move)
{
    if (_stage == Stage::Idle || _stage == Stage::Closed)
        return false;

    if (!SameLeg(bot, destination, quest) || GetMSTimeDiffToNow(_startedAt) > IncidentLimit)
    {
        _stage = Stage::Closed;
        return false;
    }
    if (!Grounded(bot))
        return true;
    if (_lastCheck && GetMSTimeDiffToNow(_lastCheck) < CheckInterval)
        return true;
    _lastCheck = getMSTime();

    if (_stage == Stage::Searching || _stage == Stage::Awaiting)
    {
        if ((PositionOf(bot) - _origin).length() > 2.0f)
        {
            _stage = Stage::Closed;
            return false;
        }
        if (_stage == Stage::Searching)
            return Discover(bot);
        auto const reply = ReadReply(_revision);
        if (reply.is_object() && reply.contains("option") && reply["option"] == _option &&
            reply.contains("source") && reply["source"] == "memory")
        {
            _stage = Stage::Crossing;
            LOG_INFO("playerbots.companion", "[CompanionQuestDetour] choose revision={} source=memory option={} "
                "bot={} quest={}", _revision, _option, bot->GetName(), _quest);
        }
        else if (reply.is_object() && reply.contains("option") && reply["option"].is_null())
        {
            _excludedOption = _option;
            LOG_INFO("playerbots.companion", "[CompanionQuestDetour] memory_refusal revision={} option={}",
                _revision, _option);
            if (_memoryOnly)
            {
                _stage = Stage::Closed;
                return false;
            }
            return StartSearch(bot);
        }
        else if (GetMSTimeDiffToNow(_startedAt) < AdviceLimit)
            return true;
        else
        {
            if (_memoryOnly)
            {
                _stage = Stage::Closed;
                return false;
            }
            _stage = Stage::Crossing;
            LOG_INFO("playerbots.companion", "[CompanionQuestDetour] choose revision={} source=validated_local option={}",
                _revision, _option);
        }
    }

    if (_splineId)
    {
        if (*_splineId == bot->movespline->GetId() && (!bot->movespline->Finalized() || bot->isMoving()))
            return true;
        if (ReachedPoint(bot))
        {
            ++_point;
            _rejections = 0;
            _splineId.reset();
            if (_point < _points.size())
                return true;

            Complete(bot, true);
            return false;
        }
        // An interrupted move is not a route failure.
        _splineId.reset();
        return true;
    }
    if (bot->isMoving())
        return true;
    if (move(_points[_point]))
    {
        _splineId = bot->movespline->GetId();
        _splineEnd = bot->movespline->FinalDestination();
        LOG_INFO("playerbots.companion", "[CompanionQuestDetour] move revision={} option={} point={} spline={}",
            _revision, _option, _point, *_splineId);
        return true;
    }
    if (++_rejections < 3)
        return true;
    Complete(bot, false);
    return false;
}
