#pragma once
#include <cstdint>
#include <set>
struct ObjectGuid { using LowType = uint32_t; };
inline std::set<uint32_t> events;
inline bool IsGameEventCreatureSpawn(uint32_t spawn) { return events.contains(spawn); }
