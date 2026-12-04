#include "pbc_selfbot_policy.h"
#include "SelfbotQuestRetry.h"
#include <cstdlib>

void Check(bool condition)
{
    if (!condition)
        std::abort();
}

int main()
{
    // A manually connected character is not enough: only its own active AI can speak.
    for (unsigned mask = 0; mask < 16; ++mask)
    {
        bool bot = mask & 1;
        bool socket = mask & 2;
        bool logout = mask & 4;
        bool selfAI = mask & 8;
        Check(PBC_SelfbotEligible(bot, socket, logout, selfAI) == (mask == 10));
    }
    Check(PBC_QuestActorEligible(true, false, false, true));  // solo selfbot
    Check(PBC_QuestActorEligible(true, true, false, true));   // non-leader selfbot
    Check(!PBC_QuestActorEligible(false, false, false, true));
    Check(!PBC_QuestActorEligible(false, true, false, true));
    Check(PBC_QuestActorEligible(false, true, true, true));   // existing companion path
    Check(!PBC_QuestActorEligible(false, true, true, false));
    Check(PBC_SelfbotReplyAllowed(true, true));
    Check(!PBC_SelfbotReplyAllowed(true, false));             // manual handoff / disconnect
    Check(PBC_SelfbotReplyAllowed(false, false));            // explicit non-selfbot actions preserved

    SelfbotAudit::QuestRetry first;
    SelfbotAudit::QuestRetry second;
    Check(!first.Observe(123)); // Initial observation is a baseline.
    Check(!second.Observe(456));
    Check(first.Defer(123, 1000) == 300);
    Check(first.IsDeferred(300999));
    Check(!first.IsDeferred(301000));
    Check(!first.Observe(123)); // A return to this quest did not advance it.
    Check(!first.Reconsider(123));
    Check(first.Defer(123, 301000) == 900);
    Check(first.IsDeferred(1200999));
    Check(!first.IsDeferred(1201000));
    Check(first.Defer(123, 1201000) == 0);
    Check(first.IsWaitingForChange());
    Check(!first.Reconsider(123));
    Check(first.IsDeferred(8 * 60 * 60 * 1000));
    Check(!second.IsDeferred(1201000));
    Check(first.Reconsider(124));
    Check(!first.IsDeferred(1201000));
    Check(first.Observe(124));
    Check(!first.Observe(124));
    Check(first.Defer(124, 1201000) == 300);
}
