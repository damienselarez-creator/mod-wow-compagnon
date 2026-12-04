#include "SelfbotInventory.h"
#include "CompanionElevatorRoute.h"
#include "PlayerbotCooldowns.h"

#include "Bag.h"
#include "Chat.h"
#include "CompanionEventCreatureSpawn.h"
#include "EventMap.h"
#include "InventoryPolicy.h"
#include "ItemPackets.h"
#include "ItemUsageValue.h"
#include "LastMovementValue.h"
#include "LootAction.h"
#include "LootObjectStack.h"
#include "MotionMaster.h"
#include "MovementActions.h"
#include "NewRpgBaseAction.h"
#include "Playerbots.h"
#include "QuestCorpseLoot.h"
#include "SelfbotProfessions.h"
#include "Timer.h"
#include "UseItemAction.h"

#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace
{
    enum InventoryEvent : uint32 { CheckBags = 1, MoveVendor, TripDeadline };
    struct InnQuestLootExpectation
    {
        ObjectGuid corpse;
        uint32 item = 0;
        uint32 inn = 0;
        uint32 started = 0;
        uint32 observed = 0;
        bool delayLogged = false;
    };

    constexpr uint32 InnQuestLootDelay = 3000;

    struct ProducedStack
    {
        uint32 item = 0;
        uint32 original = 0;
        uint32 produced = 0;
        uint32 expected = 0;
    };

    void Message(PlayerbotAI* ai, std::string const& message)
    {
        ai->selfbotCycle.objective = message;
        ChatHandler(ai->GetBot()->GetSession()).SendSysMessage(("[Sacs] " + message).c_str());
        LOG_INFO("playerbots", "[SelfbotInventory] {}: {}", ai->GetBot()->GetName(), message);
    }

    struct BagSpace { uint32 free = 0; uint32 total = 0; };

    BagSpace Space(Player* player)
    {
        BagSpace result;
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        {
            ++result.total;
            if (!player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
                ++result.free;
        }
        for (uint8 slot = INVENTORY_SLOT_BAG_START; slot < INVENTORY_SLOT_BAG_END; ++slot)
        {
            Bag* bag = player->GetBagByPos(slot);
            // Specialized bags cannot guarantee space for the next quest reward or recipe.
            if (!bag || bag->GetTemplate()->BagFamily)
                continue;
            result.total += bag->GetBagSize();
            for (uint32 i = 0; i < bag->GetBagSize(); ++i)
                if (!bag->GetItemByPos(i))
                    ++result.free;
        }
        return result;
    }

    bool NeedsRepair(Player* player)
    {
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            if (Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            {
                uint32 maximum = item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY);
                uint32 current = item->GetUInt32Value(ITEM_FIELD_DURABILITY);
                if (SelfbotInventoryPolicy::NeedsRepair(maximum, current))
                    return true;
            }
        return false;
    }
}

struct SelfbotInventoryState
{
    EventMap events;
    bool busy = false;
    bool pause = false;
    bool ready = true;
    bool selling = true;
    uint32 reserve = 0;
    uint32 vendor = 0;
    uint32 innZoneChecked = 0;
    uint32 hearthStarted = 0;
    bool binding = false;
    bool triedHearth = false;
    float bestDistance = 0.0f;
    uint32 lastAuditMove = 0;
    ObjectGuid corpseBeforeInn;
    uint32 corpseBeforeInnStarted = 0;
    uint32 corpseLootScan = 0;
    uint32 corpseLootAttempt = 0;
    bool corpseLootQueued = false;
    InnQuestLootExpectation innQuestLoot;
    uint32 map = 0;
    WorldPosition destination;
    std::unordered_set<uint32> rejected;
    std::unordered_set<uint64> failedSales;
    std::unordered_map<uint64, uint32> beforeCraft;
    std::unordered_map<uint64, ProducedStack> produced;

    explicit SelfbotInventoryState(Player* player) : reserve(player->GetMoney() / 5), map(player->GetMapId())
    {
        events.ScheduleEvent(CheckBags, Milliseconds(0));
    }
};

namespace
{
    SelfbotInventoryState& State(PlayerbotAI* ai)
    {
        auto& state = ai->selfbotCycle.inventory;
        if (!state)
            state = std::make_shared<SelfbotInventoryState>(ai->GetBot());
        return *state;
    }

    void ObserveInnQuestLoot(Player* bot, SelfbotInventoryState& state, Creature const* corpse, uint32 item)
    {
        if (!state.busy || !corpse->HasDynamicFlag(UNIT_DYNFLAG_LOOTABLE) || !bot->isAllowedToLoot(corpse))
            return;

        auto& expected = state.innQuestLoot;
        ObjectGuid const guid = corpse->GetGUID();
        if (expected.corpse == guid && expected.item == item && expected.inn == state.vendor)
        {
            expected.observed = state.corpseLootScan;
            return;
        }

        expected = {guid, item, state.vendor, state.corpseLootScan, state.corpseLootScan, false};
        LOG_INFO("playerbots.companion",
            "[QuestCorpseLoot] inn.expected bot={} corpse={} item={} distance={} budget_ms={} inn={}",
            bot->GetName(), guid.ToString(), item, bot->GetDistance(corpse), InnQuestLootDelay, expected.inn);
    }

    void ReportInnQuestLootDelay(Player* bot, SelfbotInventoryState& state)
    {
        auto& expected = state.innQuestLoot;
        if (!state.binding || !state.busy || !expected.corpse || expected.inn != state.vendor || expected.delayLogged ||
            expected.corpse == state.corpseBeforeInn || expected.observed != state.corpseLootScan ||
            GetMSTimeDiffToNow(expected.observed) >= 250)
            return;

        uint32 const delay = GetMSTimeDiffToNow(expected.started);
        if (delay < InnQuestLootDelay)
            return;

        expected.delayLogged = true;
        LOG_INFO("playerbots.companion",
            "[QuestCorpseLoot] inn.delayed bot={} corpse={} item={} delay_ms={} cause=inn_travel inn={}",
            bot->GetName(), expected.corpse.ToString(), expected.item, delay, expected.inn);
    }

    bool CollectCorpseBeforeInn(PlayerbotAI* ai, SelfbotInventoryState& state, Creature* corpse)
    {
        Player* bot = ai->GetBot();
        // Allow a queued operation to run or expire before submitting another one.
        uint32 const retryDelay = state.corpseLootQueued ? 3000 : 1000;
        if (bot->isMoving() || (state.corpseLootAttempt && GetMSTimeDiffToNow(state.corpseLootAttempt) < retryDelay))
            return true;

        LootObject loot(bot, corpse->GetGUID());
        if (!loot.IsLootPossible(bot, false))
            return false;

        state.corpseLootAttempt = getMSTime();
        state.corpseLootQueued = false;
        ai->GetAiObjectContext()->GetValue<LootObject>("loot target")->Set(loot);
        if (bot->GetDistance(corpse) <= INTERACTION_DISTANCE - 2.0f && loot.IsLootPossible(bot))
            state.corpseLootQueued = OpenLootAction(ai).Execute(Event());
        else
            MoveToLootAction(ai).Execute(Event());
        return true;
    }

    bool DeferInnForQuestCorpse(PlayerbotAI* ai, SelfbotInventoryState& state)
    {
        Player* bot = ai->GetBot();
        auto const* elevator = GetCompanionElevatorRoute(ai);
        if (bot->GetTransport() || bot->GetVehicle() || bot->IsFalling() || !ai->CanMove() ||
            (elevator && elevator->InProgress()) || !ai->HasStrategy("loot", BOT_STATE_NON_COMBAT) ||
            ai->HasStrategy("stay", BOT_STATE_NON_COMBAT))
            return false;

        // The native open operation leaves the loot stack before it runs on the world thread.
        // Keep the visit on hold while that corpse still has a needed item, with a bound for failed approaches.
        constexpr uint32 maxLootTime = 15000;
        if (state.corpseBeforeInn && GetMSTimeDiffToNow(state.corpseBeforeInnStarted) < maxLootTime)
            if (Creature* corpse = ai->GetCreature(state.corpseBeforeInn);
                corpse && (corpse->GetPhaseMask() & bot->GetPhaseMask()) &&
                corpse->HasDynamicFlag(UNIT_DYNFLAG_LOOTABLE) && bot->isAllowedToLoot(corpse) &&
                FindNeededQuestCorpseItem(bot, corpse))
                return CollectCorpseBeforeInn(ai, state, corpse);

        if (state.corpseLootScan && GetMSTimeDiffToNow(state.corpseLootScan) < 250)
            return false;

        state.corpseLootScan = getMSTime();
        auto* context = ai->GetAiObjectContext();
        LootObject const loot = context->GetValue<LootObjectStack*>("available loot")->Get()->GetLoot(
            sPlayerbotAIConfig.lootDistance);
        if (!loot.guid.IsCreature() || loot.guid == state.corpseBeforeInn)
            return false;

        Creature* corpse = ai->GetCreature(loot.guid);
        uint32 const item = FindNeededQuestCorpseItem(bot, corpse);
        if (!item || !(corpse->GetPhaseMask() & bot->GetPhaseMask()))
            return false;

        ItemPosCountVec destinations;
        if (bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, destinations, item, 1) != EQUIP_ERR_OK)
            return false;

        ObserveInnQuestLoot(bot, state, corpse, item);
        bot->GetMotionMaster()->Clear();
        bot->StopMoving();
        context->GetValue<LastMovement&>("last movement")->Get().clear();
        state.lastAuditMove = 0;
        state.corpseBeforeInn = loot.guid;
        state.corpseBeforeInnStarted = getMSTime();
        state.corpseLootAttempt = 0;
        state.corpseLootQueued = false;
        LOG_INFO("playerbots.companion", "[QuestCorpseLoot] inn.yield bot={} corpse={} item={} inn={}",
            bot->GetName(), loot.guid.ToString(), item, state.vendor);
        return CollectCorpseBeforeInn(ai, state, corpse);
    }

    bool Protected(PlayerbotAI* ai, Item* item)
    {
        Player* player = ai->GetBot();
        auto const* proto = item->GetTemplate();
        if (!Player::IsInventoryPos(item->GetBagSlot(), item->GetSlot()) || item->IsBag() ||
            !proto->SellPrice || proto->StartQuest || proto->Class == ITEM_CLASS_QUEST ||
            proto->Class == ITEM_CLASS_CONSUMABLE || proto->Class == ITEM_CLASS_PROJECTILE ||
            proto->Class == ITEM_CLASS_KEY || proto->TotemCategory || item->IsInTrade() ||
            item->IsWrapped())
            return true;
        for (uint8 slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
        {
            Quest const* quest = sObjectMgr->GetQuestTemplate(player->GetQuestSlotQuestId(slot));
            if (!quest)
                continue;
            for (uint32 id : quest->RequiredItemId)
                if (id == proto->ItemId)
                    return true;
            if (quest->GetSrcItemId() == proto->ItemId)
                return true;
        }
        if (player->GetName() == "Brumecorne" && ai->selfbotCycle.profession2 == SKILL_LEATHERWORKING &&
            proto->Class == ITEM_CLASS_TRADE_GOODS && proto->SubClass == ITEM_SUBCLASS_LEATHER)
            return true;
        // Keep reagents and tools for every known spell, including later profession plans.
        for (auto const& pair : player->GetSpellMap())
        {
            if (pair.second->State == PLAYERSPELL_REMOVED)
                continue;
            SpellInfo const* spell = sSpellMgr->GetSpellInfo(pair.first);
            if (!spell)
                continue;
            for (int32 reagent : spell->Reagent)
                if (reagent > 0 && uint32(reagent) == proto->ItemId)
                    return true;
            for (uint32 tool : spell->Totem)
                if (tool == proto->ItemId)
                    return true;
        }
        for (uint32 slot = 0; slot < MAX_ENCHANTMENT_SLOT; ++slot)
            if (item->GetEnchantmentId(EnchantmentSlot(slot)))
                return true;
        return false;
    }

    uint32 SaleQuantity(PlayerbotAI* ai, Item* item, SelfbotInventoryState& state)
    {
        auto const* proto = item->GetTemplate();
        if (proto->Quality > ITEM_QUALITY_NORMAL || state.failedSales.count(item->GetGUID().GetRawValue()))
            return 0;
        auto found = state.produced.find(item->GetGUID().GetRawValue());
        ProducedStack made;
        if (found != state.produced.end() && found->second.item == item->GetEntry() &&
            found->second.expected == item->GetCount())
            made = found->second;
        ItemUsage usage = ai->GetAiObjectContext()->GetValue<ItemUsage>("item usage", item->GetEntry())->Get();
        bool useful = usage == ITEM_USAGE_EQUIP || usage == ITEM_USAGE_REPLACE || usage == ITEM_USAGE_KEEP ||
                      usage == ITEM_USAGE_USE || usage == ITEM_USAGE_SKILL || usage == ITEM_USAGE_QUEST ||
                      usage == ITEM_USAGE_AMMO || usage == ITEM_USAGE_GUILD_TASK || usage == ITEM_USAGE_BROKEN_EQUIP;
        uint32 keep = 1;
        for (Item* other : ai->GetInventoryItems())
            if (other->GetEntry() == item->GetEntry() && other->GetGUID() < item->GetGUID())
                keep = 0;
        return SelfbotInventoryPolicy::SaleQuantity(Protected(ai, item) || useful, proto->Quality,
            item->GetCount(), made.produced, made.original,
            usage == ITEM_USAGE_VENDOR || usage == ITEM_USAGE_AH, keep);
    }

    class SelfbotInventoryAction : public NewRpgBaseAction
    {
    public:
        explicit SelfbotInventoryAction(PlayerbotAI* ai) : NewRpgBaseAction(ai, "selfbot inventory"), state(State(ai)) { }

        bool Execute(Event) override
        {
            BagSpace space = Space(bot);
            if (!state.busy)
            {
                state.selling = SelfbotInventoryPolicy::NeedsSpace(space.free, space.total);
                bool const errands = state.selling || NeedsRepair(bot);
                if (!errands)
                    return StartInnVisit();
                state.busy = true;
                state.triedHearth = false;
                state.rejected.clear();
                state.failedSales.clear();
                bot->GetMotionMaster()->Clear();
                bot->StopMoving();
                botAI->rpgInfo.ChangeToRest();
                if (state.selling && !HasSale())
                    return Pause("Sacs presque pleins, aucun objet vendable sans toucher aux objets proteges.");
                Message(botAI, state.selling ? "Sacs presque pleins : recherche d'un marchand." :
                    "Equipement a 20% de durabilite ou moins : recherche d'un reparateur.");
                if (!SelectVendor())
                    return Pause("Aucun marchand ou reparateur accessible a proximite.");
                if (state.hearthStarted)
                    return true;
            }
            if (state.hearthStarted)
            {
                if (HomeDistance() < 25.0f)
                {
                    Audit("vendor.hearth_arrived", "at_home");
                    state.hearthStarted = 0;
                    if (!SelectVendor())
                        return Pause("Aucun marchand apres retour a l'auberge.");
                }
                else if (GetMSTimeDiffToNow(state.hearthStarted) < 16000)
                    return true;
                else
                {
                    state.hearthStarted = 0;
                    Audit("vendor.hearth_failed", "home_not_reached");
                }
            }

            if (bot->GetMapId() != state.map)
                return Pause("Carte changee pendant la gestion des sacs; controle manuel retabli.");
            Creature* npc = ObjectAccessor::GetSpawnedCreatureByDBGUID(state.map, state.vendor);
            NPCFlags flag = state.binding ? UNIT_NPC_FLAG_INNKEEPER :
                state.selling ? UNIT_NPC_FLAG_VENDOR : UNIT_NPC_FLAG_REPAIR;
            if (!npc || !bot->GetNPCIfCanInteractWith(npc->GetGUID(), flag))
            {
                float const distance = bot->GetDistance(state.destination);
                if (distance + 4.0f < state.bestDistance)
                {
                    state.bestDistance = distance;
                    state.events.RescheduleEvent(TripDeadline, Milliseconds(60000));
                }

                bool const loaded = npc && npc->IsAlive() && (npc->GetPhaseMask() & bot->GetPhaseMask());
                char const* route = loaded ? "interaction_approach" : "pending";
                bool started = loaded && distance < 30.0f &&
                    MoveWorldObjectTo(npc->GetGUID(), INTERACTION_DISTANCE - 1);
                if (!started && !bot->isMoving())
                    started = MoveFarTo(state.destination, false, &route);
                if (bot->GetName() == "Brumecorne" &&
                    (!state.lastAuditMove || GetMSTimeDiffToNow(state.lastAuditMove) >= 10000))
                {
                    state.lastAuditMove = getMSTime();
                    LOG_INFO("playerbots.companion", "[BrumecorneAudit] vendor.move guid={} loaded={} accepted={} "
                        "distance={} moving={} free={} route={} inn={} x={} y={} z={}",
                        state.vendor, loaded, started, distance, bot->isMoving(), space.free, route, state.binding,
                        bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ());
                }
                return true;
            }
            if (state.binding)
            {
                BindAtInn(npc);
                Finish();
                return true;
            }

            if (npc->HasNpcFlag(UNIT_NPC_FLAG_INNKEEPER))
                BindAtInn(npc);
            bot->StopMoving();
            // Sell at most one stack per decision and re-evaluate its protections at the merchant.
            for (Item* item : botAI->GetInventoryItems())
            {
                if (!state.selling)
                    break;
                uint32 quantity = SaleQuantity(botAI, item, state);
                if (!quantity)
                    continue;
                ObjectGuid guid = item->GetGUID();
                uint32 before = item->GetCount();
                uint32 entry = item->GetEntry();
                WorldPacket packet(CMSG_SELL_ITEM);
                packet << npc->GetGUID() << guid << quantity;
                WorldPackets::Item::SellItem request(std::move(packet));
                request.Read();
                bot->GetSession()->HandleSellItemOpcode(request);
                Item* remaining = bot->GetItemByGuid(guid);
                uint32 after = remaining ? remaining->GetCount() : 0;
                if (after >= before)
                    state.failedSales.insert(guid.GetRawValue());
                else
                {
                    auto found = state.produced.find(guid.GetRawValue());
                    if (found != state.produced.end())
                    {
                        found->second.produced -= std::min(found->second.produced, before - after);
                        found->second.expected = after;
                    }
                    Message(botAI, "Vendu : objet " + std::to_string(entry) + " x" + std::to_string(before - after));
                }
                return true;
            }
            Repair(npc);
            space = Space(bot);
            if (SelfbotInventoryPolicy::NeedsSpace(space.free, space.total))
                return Pause("Vente terminee mais place insuffisante; objets proteges conserves. Controle manuel.");
            if (!state.selling && NeedsRepair(bot))
                return Pause("Reparation insuffisante : budget ou service indisponible. Controle manuel.");
            if (bot->GetName() == "Brumecorne")
                LOG_INFO("playerbots.companion", "[BrumecorneAudit] vendor.finish guid={} free={}", state.vendor, space.free);
            Finish();
            Message(botAI, "Sacs liberes : " + std::to_string(space.free) + " places. Reprise du cycle.");
            return true;
        }

        bool NextVendor()
        {
            Audit(state.binding ? "inn.defer" : "vendor.defer", "no_progress");
            if (state.binding)
            {
                Finish();
                return false;
            }
            state.rejected.insert(state.vendor);
            if (state.rejected.size() >= 3 || !SelectVendor())
                return Pause("Marchands inaccessibles; controle manuel pour liberer les sacs.");
            Message(botAI, "Marchand inaccessible; essai d'un autre marchand.");
            return true;
        }

    private:
        SelfbotInventoryState& state;

        void Audit(char const* event, char const* reason)
        {
            if (bot->GetName() == "Brumecorne")
                LOG_INFO("playerbots.companion", "[BrumecorneAudit] {} guid={} zone={} reason={} distance={}",
                    event, state.vendor, bot->GetZoneId(), reason, bot->GetDistance(state.destination));
        }

        uint32 HomeZone() const
        {
            if (bot->m_homebindMapId != bot->GetMapId())
                return 0;
            return bot->GetMap()->GetZoneId(bot->GetPhaseMask(),
                bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ);
        }

        float HomeDistance() const
        {
            if (bot->m_homebindMapId != bot->GetMapId())
                return std::numeric_limits<float>::max();
            return bot->GetExactDist(bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ);
        }

        void BindAtInn(Creature* npc)
        {
            if (bot->GetName() != "Brumecorne" || HomeDistance() < 30.0f ||
                !bot->GetNPCIfCanInteractWith(npc->GetGUID(), UNIT_NPC_FLAG_INNKEEPER))
                return;
            bot->StopMoving();
            bot->GetSession()->SendBindPoint(npc);
            Audit("inn.bind", HomeDistance() < 10.0f ? "confirmed" : "bind_not_confirmed");
        }

        bool StartInnVisit()
        {
            if (bot->GetName() != "Brumecorne" || bot->GetMap()->Instanceable())
                return false;
            // Crossing a zone boundary during a quest must not interrupt its travel, combat or turn-in.
            if (botAI->selfbotCycle.activeQuest || botAI->rpgInfo.GetStatus() == RPG_DO_QUEST)
                return false;

            uint32 const zone = bot->GetZoneId();
            if (!zone || state.innZoneChecked == zone)
                return false;
            state.innZoneChecked = zone;
            state.rejected.clear();
            state.binding = true;
            if (!SelectVendor())
            {
                state.binding = false;
                return false;
            }
            if (HomeZone() == zone &&
                state.destination.GetExactDist(bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ) < 40.0f)
            {
                Finish();
                return false;
            }
            state.busy = true;
            botAI->rpgInfo.ChangeToRest();
            Audit("inn.select", "new_quest_zone");
            return true;
        }

        void TryHearth(float walkDistance, float fromHome)
        {
            if (bot->GetName() != "Brumecorne" || state.binding || state.triedHearth)
                return;
            state.triedHearth = true;
            bool const useful = HomeZone() == bot->GetZoneId() && fromHome + 120.0f < walkDistance;
            Item* hearthstone = bot->GetItemByEntry(6948);
            if (useful && hearthstone && !PlayerbotCooldowns::Has(bot, 8690) && !bot->InBattleground())
            {
                if (UseHearthStone(botAI).Execute(Event("hearthstone", chat->FormatItem(hearthstone->GetTemplate()))))
                {
                    state.hearthStarted = getMSTime();
                    Audit("vendor.hearth_requested", "shorter_from_inn");
                    return;
                }
                Audit("vendor.walk", "hearth_cast_refused");
                return;
            }
            Audit("vendor.walk", useful ? "hearth_unavailable" : "no_useful_local_homebind");
        }

        bool HasSale()
        {
            for (Item* item : botAI->GetInventoryItems())
                if (SaleQuantity(botAI, item, state))
                    return true;
            return false;
        }

        bool Pause(std::string const& reason)
        {
            if (bot->GetName() == "Brumecorne")
                LOG_INFO("playerbots.companion", "[BrumecorneAudit] vendor.pause guid={} reason={}", state.vendor, reason);
            state.pause = true;
            bot->StopMoving();
            Message(botAI, reason + " Reprise : .playerbots bot self");
            SaveSelfbotCycle(botAI);
            return true;
        }

        void Finish()
        {
            state.busy = false;
            state.binding = false;
            state.hearthStarted = 0;
            state.vendor = 0;
            state.innQuestLoot = {};
            state.events.CancelEvent(TripDeadline);
            bot->GetMotionMaster()->Clear();
            bot->StopMoving();
            botAI->selfbotCycle.professions.reset();
            botAI->selfbotCycle.configured = false;
            botAI->selfbotCycle.decisionElapsed = 15000;
        }

        bool SelectVendor()
        {
            float best = 6000;
            float bestFromHome = 6000;
            bool const localHome = bot->GetName() == "Brumecorne" && !state.binding &&
                !state.triedHearth && HomeZone() == bot->GetZoneId();
            uint32 chosen = 0;
            for (auto const& pair : sObjectMgr->GetAllCreatureData())
            {
                auto const& data = pair.second;
                if (data.mapid != bot->GetMapId() || !(data.phaseMask & bot->GetPhaseMask()) ||
                    data.poolId || state.rejected.count(uint32(pair.first)))
                    continue;
                auto const* proto = sObjectMgr->GetCreatureTemplate(data.id);
                NPCFlags flag = state.binding ? UNIT_NPC_FLAG_INNKEEPER :
                    state.selling ? UNIT_NPC_FLAG_VENDOR : UNIT_NPC_FLAG_REPAIR;
                if (!proto || !((data.npcflag ? data.npcflag : proto->npcflag) & flag))
                    continue;
                if (IsCompanionEventCreatureSpawn(pair.first))
                    continue;
                auto const* faction = sFactionTemplateStore.LookupEntry(proto->faction);
                if (!faction || bot->GetFactionTemplateEntry()->IsHostileTo(*faction))
                    continue;
                if (state.binding && bot->GetMap()->GetZoneId(bot->GetPhaseMask(), data.posX, data.posY, data.posZ) !=
                    bot->GetZoneId())
                    continue;
                if (localHome)
                {
                    Position const home(bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ);
                    bestFromHome = std::min(bestFromHome, home.GetExactDist(data.posX, data.posY, data.posZ));
                }
                float distance = bot->GetDistance(data.posX, data.posY, data.posZ);
                if (distance < best || (distance == best && chosen && pair.first < chosen))
                {
                    best = distance;
                    chosen = uint32(pair.first);
                    state.destination = WorldPosition(data.mapid, data.posX, data.posY, data.posZ);
                }
            }
            if (bot->GetName() == "Brumecorne")
                LOG_INFO("playerbots.companion", "[BrumecorneAudit] vendor.select guid={} distance={} rejected={}",
                    chosen, best, state.rejected.size());
            state.lastAuditMove = 0;
            state.vendor = chosen;
            state.map = bot->GetMapId();
            state.bestDistance = best;
            state.events.RescheduleEvent(TripDeadline, Milliseconds(60000));
            bot->GetMotionMaster()->Clear();
            bot->StopMoving();
            if (chosen)
                TryHearth(best, bestFromHome);
            return chosen != 0;
        }

        void Repair(Creature* vendor)
        {
            Creature* repairer = bot->GetNPCIfCanInteractWith(vendor->GetGUID(), UNIT_NPC_FLAG_REPAIR);
            if (!repairer)
                return;
            float discount = bot->GetReputationPriceDiscount(repairer);
            uint32 spent = 0;
            for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
            {
                Item* item = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
                if (!item)
                    continue;
                uint32 maximum = item->GetUInt32Value(ITEM_FIELD_MAXDURABILITY);
                uint32 current = item->GetUInt32Value(ITEM_FIELD_DURABILITY);
                if (!maximum || current >= maximum)
                    continue;
                auto const* proto = item->GetTemplate();
                auto const* costs = sDurabilityCostsStore.LookupEntry(proto->ItemLevel);
                auto const* quality = sDurabilityQualityStore.LookupEntry((proto->Quality + 1) * 2);
                if (!costs || !quality)
                    continue;
                // Same price calculation as Player::DurabilityRepair in this repository.
                uint32 index = ItemSubClassToDurabilityMultiplierId(proto->Class, proto->SubClass);
                uint32 multiplier = costs->multiplier[index];
                uint32 price = uint32((maximum - current) * multiplier * double(quality->quality_mod));
                price = std::max<uint32>(1, uint32(price * discount * sWorld->getRate(RATE_REPAIRCOST)));
                if (!SelfbotInventoryPolicy::CanRepair(bot->GetMoney(), state.reserve, price))
                    continue;
                uint32 before = bot->GetMoney();
                bot->DurabilityRepair(uint16(INVENTORY_SLOT_BAG_0 << 8) | slot, true, discount, false);
                spent += before - bot->GetMoney();
            }
            if (spent)
                Message(botAI, "Equipement repare : " + std::to_string(spent) + " pieces de cuivre.");
        }
    };
}

bool IsSelfbotInventoryManaged(PlayerbotAI* ai)
{
    return ai && IsSelfBot(ai->GetBot()) && ai->selfbotCycle.enabled;
}

bool SelfbotInventoryPauseRequested(PlayerbotAI* ai)
{
    return IsSelfbotInventoryManaged(ai) && ai->selfbotCycle.inventory && ai->selfbotCycle.inventory->pause;
}

bool UpdateSelfbotInventory(PlayerbotAI* ai, uint32 elapsed)
{
    if (!IsSelfbotInventoryManaged(ai))
        return false;
    Player* bot = ai->GetBot();
    auto& state = State(ai);
    if (state.pause)
        return true;
    // Combat, death recovery, casts and open loot retain priority over housekeeping.
    if (!bot->IsAlive() || bot->IsInCombat() || bot->IsNonMeleeSpellCast(false) ||
        bot->IsInFlight() || bot->GetLootGUID())
        return false;
    if (state.binding && DeferInnForQuestCorpse(ai, state))
        return true;

    state.events.Update(elapsed);
    while (uint32 event = state.events.ExecuteEvent())
    {
        if (event == TripDeadline && state.busy)
        {
            auto const* elevator = GetCompanionElevatorRoute(ai);
            if (elevator && elevator->InProgress() && elevator->destination == state.destination)
                state.events.RescheduleEvent(TripDeadline, Milliseconds(15000));
            else
                SelfbotInventoryAction(ai).NextVendor();
        }
        else if (event == CheckBags || event == MoveVendor)
            state.ready = true;
    }
    if (state.ready && !state.pause)
    {
        state.ready = false;
        SelfbotInventoryAction(ai).Execute(Event());
        state.events.RescheduleEvent(CheckBags, Milliseconds(state.busy ? 1000 : 5000));
    }
    ReportInnQuestLootDelay(bot, state);
    return state.busy || state.pause;
}

void BeginSelfbotCraftOutput(PlayerbotAI* ai, uint32 entry)
{
    auto& state = State(ai);
    state.beforeCraft.clear();
    for (Item* item : ai->GetInventoryItems())
        if (item->GetEntry() == entry)
            state.beforeCraft[item->GetGUID().GetRawValue()] = item->GetCount();
}

void RecordSelfbotCraftOutput(PlayerbotAI* ai, uint32 entry)
{
    auto& state = State(ai);
    for (Item* item : ai->GetInventoryItems())
    {
        if (item->GetEntry() != entry)
            continue;
        uint64 guid = item->GetGUID().GetRawValue();
        uint32 before = state.beforeCraft[guid];
        if (item->GetCount() <= before)
            continue;
        auto [found, added] = state.produced.try_emplace(guid, ProducedStack{entry, before, 0, before});
        if (found->second.expected != before)
            found->second = ProducedStack{entry, before, 0, before};
        found->second.produced += item->GetCount() - before;
        found->second.expected = item->GetCount();
    }
    state.beforeCraft.clear();
}
