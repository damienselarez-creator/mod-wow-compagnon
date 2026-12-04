#ifndef COMPANION_LEARNING_ROUTE_H
#define COMPANION_LEARNING_ROUTE_H

#include "Define.h"
#include "G3D/Vector3.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

class Player;
class PlayerbotAI;
class WorldPosition;

namespace CompanionRamp
{
    inline G3D::Vector3 const Bend(-1384.200f, -47.600f, 160.359f);
    inline G3D::Vector3 const Crest(-1386.667f, -53.467f, 160.735f);
    inline G3D::Vector3 const WestExit(-1396.000f, -55.500f, 159.0585f);
}

class CompanionLearningRoute
{
public:
    using Move = std::function<bool(G3D::Vector3 const&)>;

    static bool Enabled();
    bool Begin(Player* bot, WorldPosition const& destination);
    bool ControlsQuest(Player* bot, uint32 quest) const;
    bool Drive(Player* bot, WorldPosition const& destination, Move const& move);
    bool Started() const { return _stage != Stage::Idle; }

private:
    enum class Stage { Idle, Awaiting, Crossing, Closed };

    void Choose(Player* bot, std::string option, char const* source);
    void Record(Player* bot, char const* event, std::string const& option, char const* evidence) const;

    Stage _stage = Stage::Idle;
    std::string _revision;
    std::string _option;
    G3D::Vector3 _origin;
    G3D::Vector3 _destination;
    G3D::Vector3 _splineEnd;
    uint32 _phase = 0;
    uint32 _startedAt = 0;
    uint32 _lastCheck = 0;
    uint8 _step = 0;
    uint8 _rejections = 0;
    bool _triedTwoRelays = false;
    bool _triedWest = false;
    std::optional<uint32> _splineId;
};

CompanionLearningRoute* GetCompanionLearningRoute(PlayerbotAI* ai, bool create = false);

class CompanionQuestDetour
{
public:
    using Move = CompanionLearningRoute::Move;
    static constexpr uint32 QuestId = 860;

    bool Begin(Player* bot, WorldPosition const& destination, uint32 quest, bool discover);
    bool Drive(Player* bot, WorldPosition const& destination, uint32 quest, Move const& move);
    void FinishLeg(Player* bot, WorldPosition const& destination, uint32 quest);

private:
    enum class Stage { Idle, Searching, Awaiting, Crossing, Closed };

    bool StartSearch(Player* bot);
    bool Discover(Player* bot);
    bool Remember() const;
    void Complete(Player* bot, bool success);
    bool SameLeg(Player* bot, WorldPosition const& destination, uint32 quest) const;
    bool ReachedPoint(Player* bot) const;

    Stage _stage = Stage::Idle;
    G3D::Vector3 _origin;
    G3D::Vector3 _destination;
    G3D::Vector3 _splineEnd;
    uint32 _map = 0;
    uint32 _phase = 0;
    uint32 _quest = 0;
    uint32 _startedAt = 0;
    uint32 _lastCheck = 0;
    uint8 _rejections = 0;
    std::size_t _nextSample = 0;
    std::size_t _point = 0;
    std::optional<uint32> _splineId;
    std::string _context;
    std::string _revision;
    std::string _option;
    std::string _excludedOption;
    bool _memoryOnly = false;
    bool _restoredPlan = false;
    std::vector<G3D::Vector3> _samples;
    std::vector<G3D::Vector3> _targets;
    std::vector<G3D::Vector3> _points;
};

CompanionQuestDetour* GetCompanionQuestDetour(PlayerbotAI* ai, bool create = false);

#endif
