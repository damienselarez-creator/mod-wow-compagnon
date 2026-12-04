/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "LootAction.h"
#include "BroadcastHelper.h"
#include "SelfbotProfessions.h"
#include "CompanionErrands.h"

#include "ChatHelper.h"
#include "Event.h"
#include "GuildMgr.h"
#include "GuildTaskMgr.h"
#include "ItemUsageValue.h"
#include "LootObjectStack.h"
#include "LootStrategyValue.h"
#include "ObjectAccessor.h"
#include "QuestCorpseLoot.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotWorldThreadProcessor.h"
#include "Playerbots.h"
#include "ServerFacade.h"
#include "Timer.h"

#include <algorithm>
#include <optional>

namespace
{
    class QuestCorpseLootExchange;
    thread_local QuestCorpseLootExchange* currentExchange = nullptr;

    class QuestCorpseLootExchange
    {
    public:
        QuestCorpseLootExchange(WorldSession* session, ObjectGuid source) : Session(session), Source(source)
        {
            currentExchange = this;
        }

        ~QuestCorpseLootExchange()
        {
            if (Player* player = Session->GetPlayer(); player && player->GetLootGUID() == Source)
                Session->DoLootRelease(Source);
            currentExchange = nullptr;
        }

        QuestCorpseLootExchange(QuestCorpseLootExchange const&) = delete;
        QuestCorpseLootExchange& operator=(QuestCorpseLootExchange const&) = delete;

        WorldSession* const Session;
        ObjectGuid const Source;
        std::optional<WorldPacket> Response;
    };

    bool IsExchangeSource(WorldPacket const& packet)
    {
        return packet.size() >= sizeof(uint64) && packet.read<uint64>(0) == currentExchange->Source.GetRawValue();
    }

    class LootQuestCorpseOperation final : public PlayerbotOperation
    {
    public:
        LootQuestCorpseOperation(ObjectGuid player, ObjectGuid corpse)
            : _player(player), _corpse(corpse), _queuedAt(getMSTime()) {}

        ObjectGuid GetBotGuid() const override { return _player; }
        std::string GetName() const override { return "quest corpse loot"; }

        bool Execute() override
        {
            Player* player = ObjectAccessor::FindPlayer(_player);
            if (!player || !player->IsInWorld() || !player->IsAlive() || player->IsInCombat() ||
                player->isMoving() || player->GetLootGUID() || GetMSTimeDiffToNow(_queuedAt) > 3000 || currentExchange)
                return false;

            PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
            WorldSession* session = player->GetSession();
            Creature* creature = player->GetMap()->GetCreature(_corpse);
            if (!ai || !ai->HasStrategy("loot", BOT_STATE_NON_COMBAT) || !session || session->IsLoggingOut() ||
                (IsSelfBot(player) && session->IsSocketClosed()) ||
                !creature || !creature->HasDynamicFlag(UNIT_DYNFLAG_LOOTABLE) ||
                player->GetDistance(creature) > INTERACTION_DISTANCE - 2.0f || !player->isAllowedToLoot(creature))
                return false;

            uint32 const item = FindNeededQuestCorpseItem(player, creature);
            if (!item)
                return false;

            QuestCorpseLootExchange exchange(session, _corpse);
            WorldPacket request(CMSG_LOOT, 8);
            request << _corpse;
            LOG_INFO("playerbots.companion", "[QuestCorpseLoot] open.request bot={} corpse={} item={} internal=true",
                player->GetName(), _corpse.ToString(), item);

            // The thread-unsafe client handlers and the add-looter step finish in this world-thread operation.
            // No client packet or map update can replace the source between validation and transferring its slots.
            session->HandleLootOpcode(request);

            return exchange.Response && StoreLootAction(ai).Execute(Event("loot response", *exchange.Response));
        }

    private:
        ObjectGuid _player;
        ObjectGuid _corpse;
        uint32 _queuedAt;
    };
}

bool CaptureQuestCorpseLootResponse(WorldSession* session, WorldPacket const& packet)
{
    if (!currentExchange || currentExchange->Session != session ||
        packet.GetOpcode() != SMSG_LOOT_RESPONSE || !IsExchangeSource(packet))
        return false;

    if (!currentExchange->Response)
        currentExchange->Response = packet;
    return true;
}

bool IsInternalQuestCorpseLootPacket(WorldSession* session, WorldPacket const& packet)
{
    if (!currentExchange || currentExchange->Session != session)
        return false;

    switch (packet.GetOpcode())
    {
        case SMSG_LOOT_RESPONSE:
        case SMSG_LOOT_RELEASE_RESPONSE:
            return IsExchangeSource(packet);
        case SMSG_LOOT_REMOVED:
        case SMSG_LOOT_CLEAR_MONEY:
            return session->GetPlayer()->GetLootGUID() == currentExchange->Source;
        default:
            return false;
    }
}

bool LootAction::Execute(Event /*event*/)
{
    if (!AI_VALUE(bool, "has available loot"))
        return false;

    LootObject prevLoot = AI_VALUE(LootObject, "loot target");
    LootObject const& lootObject =
        AI_VALUE(LootObjectStack*, "available loot")->GetLoot(sPlayerbotAIConfig.lootDistance);

    if (!prevLoot.IsEmpty() && prevLoot.guid != lootObject.guid)
    {
        WorldPacket* packet = new WorldPacket(CMSG_LOOT_RELEASE, 8);
        *packet << prevLoot.guid;
        bot->GetSession()->QueuePacket(packet);
        // bot->GetSession()->HandleLootReleaseOpcode(packet);
    }

    if (lootObject.guid.IsGameObject() &&
        sPlayerbotAIConfig.disallowedGameObjects.contains(lootObject.guid.GetEntry()))
    {
        return false;  // Game object ID is disallowed, so do not proceed
    }
    else
    {
        context->GetValue<LootObject>("loot target")->Set(lootObject);
        return true;
    }
}

bool LootAction::isUseful()
{
    return sPlayerbotAIConfig.freeMethodLoot || !bot->GetGroup() ||
    bot->GetGroup()->GetLootMethod() != FREE_FOR_ALL || IsSelfBot(bot);
}

enum ProfessionSpells
{
    ALCHEMY = 2259,
    BLACKSMITHING = 2018,
    COOKING = 2550,
    ENCHANTING = 7411,
    ENGINEERING = 49383,
    FIRST_AID = 3273,
    FISHING = 7620,
    HERB_GATHERING = 2366,
    INSCRIPTION = 45357,
    JEWELCRAFTING = 25229,
    MINING = 2575,
    SKINNING = 8613,
    TAILORING = 3908
};

bool OpenLootAction::Execute(Event /*event*/)
{
    LootObject lootObject = AI_VALUE(LootObject, "loot target");
    bool result = DoLoot(lootObject);
    if (result)
    {
        AI_VALUE(LootObjectStack*, "available loot")->Remove(lootObject.guid);
        context->GetValue<LootObject>("loot target")->Set(LootObject());
    }
    return result;
}

bool OpenLootAction::DoLoot(LootObject& lootObject)
{
    if (lootObject.IsEmpty())
        return false;

    Creature* creature = botAI->GetCreature(lootObject.guid);
    if (creature && bot->GetDistance(creature) > INTERACTION_DISTANCE - 2.0f)
        return false;

    // Dismount if the bot is mounted
    if (bot->IsMounted())
    {
        bot->Dismount();
        botAI->SetNextCheckDelay(sPlayerbotAIConfig.lootDelay); // Small delay to avoid animation issues
    }

    if (creature && creature->HasDynamicFlag(UNIT_DYNFLAG_LOOTABLE))
    {
        if (FindNeededQuestCorpseItem(bot, creature))
        {
            if (bot->GetLootGUID() || bot->IsInCombat())
                return false;

            botAI->SetNextCheckDelay(sPlayerbotAIConfig.lootDelay);
            if (bot->isMoving())
            {
                bot->StopMoving();
                return false;
            }

            return PlayerbotWorldThreadProcessor::instance().QueueOperation(
                std::make_unique<LootQuestCorpseOperation>(bot->GetGUID(), lootObject.guid));
        }

        WorldPacket* packet = new WorldPacket(CMSG_LOOT, 8);
        *packet << lootObject.guid;
        bot->GetSession()->QueuePacket(packet);
        // bot->GetSession()->HandleLootOpcode(packet);
        botAI->SetNextCheckDelay(sPlayerbotAIConfig.lootDelay);
        return true;
    }

    // Everything below this point casts, and every opening or gathering spell has a cast
    // time -- PlayerbotAI::CastSpell refuses outright while isMoving(). StopMoving() only
    // asks the spline to end, so casting in the same tick burns the attempt and the bot
    // walks off and comes back: measured at seven refused casts in one second, all with
    // isMoving() still true. Stop, then retry on a later tick, standing still.
    if (bot->isMoving())
    {
        bot->StopMoving();
        botAI->SetNextCheckDelay(sPlayerbotAIConfig.lootDelay);
        return false;
    }

    if (creature)
    {
        SkillType skill = creature->GetCreatureTemplate()->GetRequiredLootSkill();
        if (!CanOpenLock(skill, lootObject.reqSkillValue))
            return false;

        switch (skill)
        {
            case SKILL_ENGINEERING:
                return botAI->HasSkill(SKILL_ENGINEERING) ? botAI->CastSpell(ENGINEERING, creature) : false;
            case SKILL_HERBALISM:
                return botAI->HasSkill(SKILL_HERBALISM) ? botAI->CastSpell(32605, creature) : false;
            case SKILL_MINING:
                return botAI->HasSkill(SKILL_MINING) ? botAI->CastSpell(32606, creature) : false;
            default:
                return botAI->HasSkill(SKILL_SKINNING) ? botAI->CastSpell(SKINNING, creature) : false;
        }
    }

    GameObject* go = botAI->GetGameObject(lootObject.guid);
    if (go && bot->GetDistance(go) > INTERACTION_DISTANCE - 2.0f)
        return false;

    if (go && (go->GetGoState() != GO_STATE_READY))
        return false;

    // This prevents dungeon chests like Tribunal Chest (Halls of Stone) from being ninja'd by the bots.
    // Quest objects carry the same flag but are gated on quest state, which ActivateToQuest answers.
    if (go && go->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_INTERACT_COND) && !go->ActivateToQuest(bot))
        return false;

    // This prevents raid chests like Gunship Armory (ICC) from being ninja'd by the bots
    if (go && go->HasFlag(GAMEOBJECT_FLAGS, GO_FLAG_NOT_SELECTABLE))
        return false;

    if (lootObject.skillId == SKILL_MINING)
        return botAI->HasSkill(SKILL_MINING) ? botAI->CastSpell(MINING, bot) : false;

    if (lootObject.skillId == SKILL_HERBALISM)
        return botAI->HasSkill(SKILL_HERBALISM) ? botAI->CastSpell(HERB_GATHERING, bot) : false;

    uint32 spellId = GetOpeningSpell(lootObject);
    if (!spellId)
        return false;

    return botAI->CastSpell(spellId, bot);
}

uint32 OpenLootAction::GetOpeningSpell(LootObject& lootObject)
{
    if (GameObject* go = botAI->GetGameObject(lootObject.guid))
        if (go->isSpawned())
            return GetOpeningSpell(lootObject, go);

    return 0;
}

uint32 OpenLootAction::GetOpeningSpell(LootObject& lootObject, GameObject* go)
{
    for (PlayerSpellMap::iterator itr = bot->GetSpellMap().begin(); itr != bot->GetSpellMap().end(); ++itr)
    {
        uint32 spellId = itr->first;

        if (itr->second->State == PLAYERSPELL_REMOVED || !itr->second->Active)
            continue;

        if (spellId == MINING || spellId == HERB_GATHERING)
            continue;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;

        if (CanOpenLock(lootObject, spellInfo, go))
            return spellId;
    }

    for (uint32 spellId = 0; spellId < sSpellMgr->GetSpellInfoStoreSize(); spellId++)
    {
        if (spellId == MINING || spellId == HERB_GATHERING)
            continue;

        SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
            continue;

        if (CanOpenLock(lootObject, spellInfo, go))
            return spellId;
    }

    return sPlayerbotAIConfig.openGoSpell;
}

bool OpenLootAction::CanOpenLock(LootObject& /*lootObject*/, SpellInfo const* spellInfo, GameObject* go)
{
    for (uint8 effIndex = 0; effIndex <= EFFECT_2; effIndex++)
    {
        if (spellInfo->Effects[effIndex].Effect != SPELL_EFFECT_OPEN_LOCK &&
            spellInfo->Effects[effIndex].Effect != SPELL_EFFECT_SKINNING)
            return false;

        uint32 lockId = go->GetGOInfo()->GetLockId();
        if (!lockId)
            return false;

        LockEntry const* lockInfo = sLockStore.LookupEntry(lockId);
        if (!lockInfo)
            return false;

        for (uint8 j = 0; j < 8; ++j)
        {
            switch (lockInfo->Type[j])
            {
                /*
                case LOCK_KEY_ITEM:
                    return true;
                */
                case LOCK_KEY_SKILL:
                {
                    if (uint32(spellInfo->Effects[effIndex].MiscValue) != lockInfo->Index[j])
                        continue;

                    uint32 skillId = SkillByLockType(LockType(lockInfo->Index[j]));
                    if (skillId == SKILL_NONE)
                        return true;

                    if (CanOpenLock(skillId, lockInfo->Skill[j]))
                        return true;
                }
            }
        }
    }

    return false;
}

bool OpenLootAction::CanOpenLock(uint32 skillId, uint32 reqSkillValue)
{
    uint32 skillValue = bot->GetSkillValue(skillId);
    return skillValue >= reqSkillValue || !reqSkillValue;
}

/*
uint32 StoreLootAction::RoundPrice(double price)
{
    if (price < 100)
    {
        return (uint32)price;
    }

    if (price < 10000)
    {
        return (uint32)(price / 100.0) * 100;
    }

    if (price < 100000)
    {
        return (uint32)(price / 1000.0) * 1000;
    }

    return (uint32)(price / 10000.0) * 10000;
}

bool StoreLootAction::AuctionItem(uint32 itemId)
{
    ItemTemplate const* proto = sItemStorage.LookupEntry<ItemTemplate>(itemId);
    if (!proto)
        return false;

    if (!proto || proto->Bonding == BIND_WHEN_PICKED_UP || proto->Bonding == BIND_QUEST_ITEM)
        return false;

    Item* oldItem = bot->GetItemByEntry(itemId);
    if (!oldItem)
        return false;

    AuctionHouseEntry const* ahEntry = AuctionHouseMgr::GetAuctionHouseEntry(unit->getFaction());
    if (!ahEntry)
        return false;

    AuctionHouseObject* auctionHouse = sAuctionMgr->GetAuctionsMap(ahEntry);

    uint32 price = oldItem->GetCount() * proto->BuyPrice * sRandomPlayerbotMgr.GetBuyMultiplier(bot);

uint32 stackCount = urand(1, proto->GetMaxStackSize());
    if (!price || !stackCount)
        return false;

    if (!stackCount)
        stackCount = 1;

    if (urand(0, 100) <= sAhBotConfig.underPriceProbability * 100)
        price = price * 100 / urand(100, 200);

    uint32 bidPrice = RoundPrice(stackCount * price);
    uint32 buyoutPrice = RoundPrice(stackCount * urand(price, 4 * price / 3));

    Item* item = Item::CreateItem(proto->ItemId, stackCount);
    if (!item)
        return false;

    uint32 auction_time = uint32(urand(8, 24) * HOUR * sWorld->getConfig(CONFIG_FLOAT_RATE_AUCTION_TIME));

    AuctionEntry* auctionEntry = new AuctionEntry;
    auctionEntry->Id = sObjectMgr->GenerateAuctionID();
    auctionEntry->itemGuidLow = item->GetGUID().GetCounter();
    auctionEntry->itemTemplate = item->GetEntry();
    auctionEntry->itemCount = item->GetCount();
    auctionEntry->itemRandomPropertyId = item->GetItemRandomPropertyId();
    auctionEntry->owner = bot->GetGUID().GetCounter();
    auctionEntry->startbid = bidPrice;
    auctionEntry->bidder = 0;
    auctionEntry->bid = 0;
    auctionEntry->buyout = buyoutPrice;
    auctionEntry->expireTime = time(nullptr) + auction_time;
    //auctionEntry->moneyDeliveryTime = 0;
    auctionEntry->deposit = 0;
    auctionEntry->auctionHouseEntry = ahEntry;

    auctionHouse->AddAuction(auctionEntry);

    sAuctionMgr.AddAItem(item);

    item->SaveToDB();
    auctionEntry->SaveToDB();

    LOG_ERROR("playerbots", "AhBot {} added {} of {} to auction {} for {}..{}", bot->GetName().c_str(), stackCount,
proto->Name1.c_str(), 1, bidPrice, buyoutPrice);

    if (oldItem->GetCount() > stackCount)
        oldItem->SetCount(oldItem->GetCount() - stackCount);
    else
        bot->RemoveItem(item->GetBagSlot(), item->GetSlot(), true);

    return true;
}
*/

bool StoreLootAction::Execute(Event event)
{
    WorldPacket p(event.getPacket());  // (8+1+4+1+1+4+4+4+4+4+1)
    ObjectGuid guid;
    uint8 loot_type;
    p.rpos(0);
    p >> guid >> loot_type;

    uint32 const needed = guid.IsCreature() ? FindNeededQuestCorpseItem(bot, botAI->GetCreature(guid)) : 0;
    if (loot_type == LOOT_NONE)
    {
        if (needed)
        {
            uint8 error;
            p >> error;
            LOG_INFO("playerbots.companion",
                "[QuestCorpseLoot] open.denied bot={} corpse={} item={} error={}",
                bot->GetName(), guid.ToString(), needed, error);
        }
        return false;
    }

    if (guid.IsCreature() && loot_type == LOOT_CORPSE && bot->GetLootGUID() != guid)
    {
        if (needed)
            LOG_INFO("playerbots.companion", "[QuestCorpseLoot] open.stale bot={} corpse={} item={}",
                bot->GetName(), guid.ToString(), needed);
        return false;
    }

    WorldSession* session = bot->GetSession();
    bool const internal = currentExchange && currentExchange->Session == session && currentExchange->Source == guid;
    uint32 gold;
    uint8 items;
    p >> gold >> items;
    if (!internal)
        bot->SetLootGUID(guid);

    if (gold > 0)
    {
        WorldPacket packet(CMSG_LOOT_MONEY, 0);
        if (internal)
            session->HandleLootMoneyOpcode(packet);
        else
            session->QueuePacket(new WorldPacket(std::move(packet)));
    }

    struct LootSlot
    {
        uint8 index;
        uint32 itemId;
        uint32 count;
        uint8 type;
        bool needed;
    };
    bool const isCreatureCorpse = guid.IsCreature() && loot_type == LOOT_CORPSE;
    std::vector<LootSlot> slots;
    slots.reserve(items);
    for (uint8 i = 0; i < items; ++i)
    {
        LootSlot slot{};
        p >> slot.index >> slot.itemId >> slot.count;
        p.read_skip<uint32>();  // display id
        p.read_skip<uint32>();  // randomSuffix
        p.read_skip<uint32>();  // randomPropertyId
        p >> slot.type;
        slot.needed = isCreatureCorpse && bot->HasQuestForItem(slot.itemId);
        slots.push_back(slot);
    }

    // Reserve inventory capacity for active quest objectives before taking optional loot.
    std::stable_partition(slots.begin(), slots.end(), [](LootSlot const& slot) { return slot.needed; });

    if (needed && std::none_of(slots.begin(), slots.end(),
        [needed](LootSlot const& slot) { return slot.itemId == needed; }))
        LOG_INFO("playerbots.companion", "[QuestCorpseLoot] open.missing bot={} corpse={} item={} slots={}",
            bot->GetName(), guid.ToString(), needed, items);

    for (LootSlot const& slot : slots)
    {
        uint32 const itemid = slot.itemId;
        uint32 const itemcount = slot.count;
        bool const canTake = slot.type == LOOT_SLOT_TYPE_ALLOW_LOOT || slot.type == LOOT_SLOT_TYPE_OWNER;
        if (slot.needed)
            LOG_INFO("playerbots.companion",
                "[QuestCorpseLoot] open.confirmed bot={} corpse={} item={} count={} takeable={}",
                bot->GetName(), guid.ToString(), itemid, itemcount, canTake);
        if (!canTake)
            continue;

        if (!slot.needed && loot_type != LOOT_SKINNING && !IsCompanionGatherLoot(botAI, guid) &&
            !IsLootAllowed(itemid, botAI))
            continue;

        ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemid);
        if (!proto)
            continue;

        if (slot.needed)
        {
            ItemPosCountVec destinations;
            InventoryResult const result = bot->CanStoreNewItem(NULL_BAG, NULL_SLOT, destinations, itemid, itemcount);
            if (result != EQUIP_ERR_OK)
            {
                LOG_INFO("playerbots.companion", "[QuestCorpseLoot] store.blocked bot={} corpse={} item={} error={}",
                    bot->GetName(), guid.ToString(), itemid, uint32(result));
                continue;
            }
        }
        else if (!IsRealPlayer(botAI->GetMaster()) && AI_VALUE(uint8, "bag space") > 80)
        {
            uint32 maxStack = proto->GetMaxStackSize();
            if (maxStack == 1)
                continue;

            std::vector<Item*> found = parseItems(chat->FormatItem(proto));

            bool hasFreeStack = false;

            for (auto stack : found)
            {
                if (stack->GetCount() + itemcount < maxStack)
                {
                    hasFreeStack = true;
                    break;
                }
            }

            if (!hasFreeStack)
                continue;
        }

        WorldPacket packet(CMSG_AUTOSTORE_LOOT_ITEM, 1);
        packet << slot.index;
        if (internal)
        {
            if (bot->GetLootGUID() != guid)
                break;

            uint32 const before = bot->GetItemCount(itemid);
            session->HandleAutostoreLootItemOpcode(packet);
            if (bot->GetItemCount(itemid) <= before)
                continue;
        }

        Player* master = botAI->GetMaster();
        if (sRandomPlayerbotMgr.IsRandomBot(bot) && master)
        {
            uint32 price = itemcount * proto->BuyPrice * sRandomPlayerbotMgr.GetBuyMultiplier(bot) + gold;
            if (price)
                sRandomPlayerbotMgr.AddTradeDiscount(bot, master, price);

            if (Group* group = bot->GetGroup())
                for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                    if (ref->GetSource() != bot)
                        GuildTaskMgr::instance().CheckItemTask(itemid, itemcount, ref->GetSource(), bot);
        }

        if (!internal)
            session->QueuePacket(new WorldPacket(std::move(packet)));
        botAI->SetNextCheckDelay(sPlayerbotAIConfig.lootDelay);

        if (proto->Quality > ITEM_QUALITY_NORMAL && !urand(0, 50) && botAI->HasStrategy("emote", BOT_STATE_NON_COMBAT) && sPlayerbotAIConfig.randomBotEmote)
            botAI->PlayEmote(TEXT_EMOTE_CHEER);

        if (proto->Quality >= ITEM_QUALITY_RARE && !urand(0, 1) && botAI->HasStrategy("emote", BOT_STATE_NON_COMBAT) && sPlayerbotAIConfig.randomBotEmote)
            botAI->PlayEmote(TEXT_EMOTE_CHEER);

        BroadcastHelper::BroadcastLootingItem(botAI, bot, proto);
    }

    AI_VALUE(LootObjectStack*, "available loot")->Remove(guid);
    FinishCompanionGather(botAI, guid);

    // The operation closes its own native window after the final slot.
    if (!internal)
    {
        WorldPacket* packet = new WorldPacket(CMSG_LOOT_RELEASE, 8);
        *packet << guid;
        session->QueuePacket(packet);
    }
    return true;
}

bool StoreLootAction::IsLootAllowed(uint32 itemid, PlayerbotAI* botAI)
{
    AiObjectContext* context = botAI->GetAiObjectContext();
    LootStrategy* lootStrategy = AI_VALUE(LootStrategy*, "loot strategy");

    ItemTemplate const* proto = sObjectMgr->GetItemTemplate(itemid);
    if (!proto)
        return false;

    std::set<uint32>& lootItems = AI_VALUE(std::set<uint32>&, "always loot list");
    if (lootItems.find(itemid) != lootItems.end())
        return true;

    uint32 max = proto->MaxCount;
    if (max > 0 && botAI->GetBot()->HasItemCount(itemid, max, true))
        return false;

    if (IsSelfbotProfessionMaterial(botAI, itemid))
        return true;

    if (proto->StartQuest)
    {
        return true;
    }

    if (botAI->GetBot()->HasQuestForItem(itemid))
        return true;

    // if (proto->Bonding == BIND_QUEST_ITEM ||  //Still testing if it works ok without these lines.
    //     proto->Bonding == BIND_QUEST_ITEM1 || //Eventually this has to be removed.
    //     proto->Class == ITEM_CLASS_QUEST)
    //{

    bool canLoot = lootStrategy->CanLoot(proto, context);
    // if (canLoot && proto->Bonding == BIND_WHEN_PICKED_UP && IsRealPlayer(botAI->GetMaster()))
    // canLoot = sPlayerbotAIConfig.IsInRandomAccountList(botAI->GetBot()->GetSession()->GetAccountId());

    return canLoot;
}

bool ReleaseLootAction::Execute(Event /*event*/)
{
    GuidVector gos = context->GetValue<GuidVector>("nearest game objects")->Get();
    for (ObjectGuid const guid : gos)
    {
        WorldPacket* packet = new WorldPacket(CMSG_LOOT_RELEASE, 8);
        *packet << guid;
        bot->GetSession()->QueuePacket(packet);
    }

    GuidVector corpses = context->GetValue<GuidVector>("nearest corpses")->Get();
    for (ObjectGuid const guid : corpses)
    {
        WorldPacket* packet = new WorldPacket(CMSG_LOOT_RELEASE, 8);
        *packet << guid;
        bot->GetSession()->QueuePacket(packet);
    }

    return true;
}
