/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef COMPANION_ELEVATOR_ROUTE_H
#define COMPANION_ELEVATOR_ROUTE_H

#include "SelfbotProgressWatch.h"
#include "TravelMgr.h"
#include <limits>

class PlayerbotAI;

struct CompanionElevatorRoute
{
    enum class Stage : uint8
    {
        None, Approach, DockApproach, Dock, Wait, Board, Ride, Exit, LeaveDock, LeaveApproach, Done, Blocked
    };

    [[nodiscard]] bool OwnsTransport() const
    {
        return stage >= Stage::Wait && stage <= Stage::Exit;
    }

    [[nodiscard]] bool InProgress() const
    {
        return stage >= Stage::Approach && stage <= Stage::LeaveApproach;
    }

    Stage stage = Stage::None;
    WorldPosition destination;
    uint32 stageStart = 0;
    float bestGroundDistance = std::numeric_limits<float>::max();
    SelfbotAudit::ProgressWatch groundProgress;
    uint32 lastCheck = 0;
    uint16 reportedDenials = 0;
    bool reportedClientMovement = false;
    bool upward = false;
    bool regionalPathChecked = false;
    uint32 lastRegionalAvoid = 0;
    std::size_t nextRegionalPoint = 0;
    std::vector<WorldPosition> regionalPath;
};

CompanionElevatorRoute* GetCompanionElevatorRoute(PlayerbotAI* ai, bool create = false);
void UpdateCompanionElevator(PlayerbotAI* ai);

#endif
