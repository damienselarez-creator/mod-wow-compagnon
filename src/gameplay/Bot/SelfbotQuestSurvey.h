#ifndef PLAYERBOT_QUEST_SURVEY_H
#define PLAYERBOT_QUEST_SURVEY_H

#include "Define.h"
#include <string>

class Player;
class PlayerbotAI;
class WorldPosition;
struct SelfbotQuestSurveyState;
void ObserveSelfbotTravel(PlayerbotAI* ai, WorldPosition const& destination, char const* reason = nullptr,
    bool exhausted = false);
uint64 GetSelfbotQuestFingerprint(Player* bot, uint32 questId);
void ObserveSelfbotQuestProgress(PlayerbotAI* ai, uint32 quest, uint64 fingerprint, bool turningIn);
void DeferSelfbotQuest(PlayerbotAI* ai, uint32 questId);
bool IsSelfbotQuestDeferred(PlayerbotAI* ai, uint32 questId);
void CarrySelfbotQuestRetries(PlayerbotAI* ai, SelfbotQuestSurveyState* previous);
void UpdateSelfbotQuestSurvey(PlayerbotAI* ai, uint32 elapsed);
bool ExecuteSelfbotQuestSurvey(PlayerbotAI* ai);
bool ContinueSelfbotQuestSurvey(PlayerbotAI* ai);
std::string SelfbotQuestSurveyStatus(PlayerbotAI* ai);
void ResetSelfbotQuestSurvey(PlayerbotAI* ai);

#endif
