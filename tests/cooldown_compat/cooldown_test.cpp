#include "PlayerbotCooldowns.h"
#include <cassert>
#include <map>

struct Info
{
    std::uint32_t Id = 1;
    std::uint32_t GetCategory() const { return 7; }
};

struct Owner
{
    std::uint32_t Duration = 0;
    bool Update = false;
    bool ResetDone = false;
#if __has_include("SpellHistory.h")
    Owner* GetSpellHistory() { return this; }
    bool HasCooldown(std::uint32_t id) const { return id == 1; }
    std::uint32_t GetRemainingCooldown(std::uint32_t) const { return Duration; }
    std::uint32_t GetRemainingCooldown(Info const*) const { return 900; }
    void AddCooldown(std::uint32_t id, std::uint32_t item, std::chrono::milliseconds duration)
    {
        assert(id == 1 && item == 4);
        Duration = duration.count();
    }
    void ResetCooldown(std::uint32_t id, bool update)
    {
        assert(id == 1);
        Update = update;
        Duration = 0;
    }
    void ResetAllCooldowns() { ResetDone = true; }
    bool HasGlobalCooldown(Info const*) const { return true; }
#else
    struct Cooldown { std::uint32_t category; };
    std::map<std::uint32_t, Cooldown> Cooldowns = {{2, {7}}, {3, {8}}};
    bool HasSpellCooldown(std::uint32_t id) const { return id == 1; }
    std::uint32_t GetSpellCooldownDelay(std::uint32_t id) const { return id == 1 ? Duration : 900; }
    auto const& GetSpellCooldownMap() const { return Cooldowns; }
    void AddSpellCooldown(std::uint32_t id, std::uint32_t item, std::uint32_t duration)
    {
        assert(id == 1 && item == 4);
        Duration = duration;
    }
    void RemoveSpellCooldown(std::uint32_t id, bool update)
    {
        assert(id == 1);
        Update = update;
        Duration = 0;
    }
    void RemoveAllSpellCooldown() { ResetDone = true; }
    Owner& GetGlobalCooldownMgr() { return *this; }
    bool HasGlobalCooldown(Info const*) const { return true; }
#endif
};

int main()
{
    Owner owner;
    Info info;
    assert(PlayerbotCooldowns::Has(&owner, 1));
    assert(!PlayerbotCooldowns::Has(&owner, 2));
    PlayerbotCooldowns::Add(&owner, 1, 4, 15000);
    assert(PlayerbotCooldowns::Remaining(&owner, 1) == 15000);
    PlayerbotCooldowns::Reset(&owner, 1, true);
    assert(owner.Update && PlayerbotCooldowns::Remaining(&owner, 1) == 0);
    assert(PlayerbotCooldowns::RemainingWithCategory(&owner, &info) == 900);
    assert(PlayerbotCooldowns::HasGlobal(&owner, &info));
    PlayerbotCooldowns::ResetAll(&owner);
    assert(owner.ResetDone);
}
