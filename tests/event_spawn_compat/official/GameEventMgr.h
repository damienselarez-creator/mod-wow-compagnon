#pragma once
#include <cstdint>
#include <vector>
struct ObjectGuid { using LowType = uint32_t; };
struct EventManager { std::vector<std::vector<uint32_t>> GameEventCreatureGuids; };
inline EventManager manager;
inline EventManager* sGameEventMgr = &manager;
