/*
 * WoW Compagnon, GNU GPL v2 or later.
 */
#ifndef PLAYERBOT_COOLDOWNS_H
#define PLAYERBOT_COOLDOWNS_H

#if __has_include("SpellHistory.h")
#include "SpellHistory.h"
#endif
#include <algorithm>
#include <chrono>
#include <cstdint>

namespace PlayerbotCooldowns
{
    template<class Owner>
    bool Has(Owner* owner, std::uint32_t spellId)
    {
#if __has_include("SpellHistory.h")
        return owner->GetSpellHistory()->HasCooldown(spellId);
#else
        return owner->HasSpellCooldown(spellId);
#endif
    }

    template<class Owner>
    std::uint32_t Remaining(Owner* owner, std::uint32_t spellId)
    {
#if __has_include("SpellHistory.h")
        return owner->GetSpellHistory()->GetRemainingCooldown(spellId);
#else
        return owner->GetSpellCooldownDelay(spellId);
#endif
    }

    template<class Owner, class Info>
    std::uint32_t RemainingWithCategory(Owner* owner, Info const* info)
    {
#if __has_include("SpellHistory.h")
        // SpellHistory scopes category cooldowns by spell family and item.
        return owner->GetSpellHistory()->GetRemainingCooldown(info);
#else
        auto remaining = Remaining(owner, info->Id);
        for (auto const& pair : owner->GetSpellCooldownMap())
            if (info->GetCategory() && pair.second.category == info->GetCategory())
                remaining = std::max(remaining, Remaining(owner, pair.first));

        return remaining;
#endif
    }

    template<class Owner>
    void Add(Owner* owner, std::uint32_t spellId, std::uint32_t itemId, std::uint32_t milliseconds)
    {
#if __has_include("SpellHistory.h")
        owner->GetSpellHistory()->AddCooldown(spellId, itemId, std::chrono::milliseconds(milliseconds));
#else
        owner->AddSpellCooldown(spellId, itemId, milliseconds);
#endif
    }

    template<class Owner>
    void Reset(Owner* owner, std::uint32_t spellId, bool update = false)
    {
#if __has_include("SpellHistory.h")
        owner->GetSpellHistory()->ResetCooldown(spellId, update);
#else
        owner->RemoveSpellCooldown(spellId, update);
#endif
    }

    template<class Owner>
    void ResetAll(Owner* owner)
    {
#if __has_include("SpellHistory.h")
        owner->GetSpellHistory()->ResetAllCooldowns();
#else
        owner->RemoveAllSpellCooldown();
#endif
    }

    template<class Owner, class Info>
    bool HasGlobal(Owner* owner, Info const* info)
    {
#if __has_include("SpellHistory.h")
        return owner->GetSpellHistory()->HasGlobalCooldown(info);
#else
        return owner->GetGlobalCooldownMgr().HasGlobalCooldown(info);
#endif
    }
}

#endif
