/*
 * mod-classless-wildcard
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * Sons of Hodir satchels (Satchel of Helpful Goods, 51999-52005) that fit the
 * Hero who opens them.
 *
 * cw_world_class_loot.sql took the class gate off the satchels, so every one
 * pays out a uniformly random armour class with a random suffix. Here, once the
 * satchel's loot is rolled, the piece is swapped for the same slot in the
 * armour class the opener wears most of, and its suffix is picked to match the
 * Hero's primary stat allocation.
 *
 *  - Armour class: the most equipped pieces among head, shoulders, chest,
 *    waist, legs, feet, wrists and hands; ties go to the higher total item
 *    level. A satchel without that class (the two lowest, for levels 5-34, have
 *    no plate pieces) gives the nearest class beneath it. Nothing worn keeps the random roll.
 *  - Suffix: each suffix the item can carry is scored by its stats weighted by
 *    the allocation, the best wins (ties at random). Secondary stats count for
 *    the primary they go with: attack power for Strength and Agility, spell
 *    power for Intellect, mana regeneration for Spirit, defence, dodge, parry
 *    and block for Stamina. No points spent keeps the random suffix.
 *
 * The cloak, neck or ring that shares each satchel's group is left as it was,
 * so the odds of armour against jewellery do not change. The loot is changed
 * in Loot::FillLoot, before it is stored, so reopening the satchel shows the
 * same item.
 */

#include "ClasslessMgr.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Item.h"
#include "ItemEnchantmentMgr.h"
#include "Log.h"
#include "LootMgr.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "Random.h"
#include "ScriptMgr.h"
#include <array>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace ClasslessWildcard;

namespace
{
    constexpr uint32 SATCHEL_FIRST = 51999;
    constexpr uint32 SATCHEL_LAST = 52005;

    // One reference block of a satchel: the gear of one armour class, plus the
    // shared cloak, neck or ring.
    struct Block
    {
        uint32 armorSubclass = 0;       // ITEM_SUBCLASS_ARMOR_CLOTH..PLATE
        std::vector<uint32> armorItems; // the pieces of that class
    };

    std::unordered_map<uint32, std::vector<Block>> g_satchels; // satchel -> blocks
    std::unordered_map<uint32, uint32> g_itemSatchel;          // armour piece -> satchel
    std::unordered_set<uint32> g_satchelItems;                 // every item a satchel gives
    std::unordered_map<uint32, uint32> g_itemSlot;             // armour piece -> InventoryType
    std::unordered_map<int32, std::vector<uint32>> g_suffixPool; // RandomSuffix -> ItemRandomSuffix ids
    std::once_flag g_loadOnce;

    bool IsArmorPiece(ItemTemplate const* proto)
    {
        if (!proto || proto->Class != ITEM_CLASS_ARMOR)
            return false;
        if (proto->SubClass < ITEM_SUBCLASS_ARMOR_CLOTH || proto->SubClass > ITEM_SUBCLASS_ARMOR_PLATE)
            return false;
        switch (proto->InventoryType)
        {
            case INVTYPE_CLOAK:
            case INVTYPE_NECK:
            case INVTYPE_FINGER:
            case INVTYPE_TRINKET:
                return false;
            default:
                return true;
        }
    }

    void Load()
    {
        QueryResult result = WorldDatabase.Query(
            "SELECT ilt.Entry, rlt.Entry, rlt.Item FROM item_loot_template ilt "
            "JOIN reference_loot_template rlt ON rlt.Entry = ilt.Reference "
            "WHERE ilt.Entry BETWEEN {} AND {} ORDER BY ilt.Entry, rlt.Entry",
            SATCHEL_FIRST, SATCHEL_LAST);
        if (!result)
        {
            LOG_INFO("module.classless", "mod-classless-wildcard: no satchel loot found, satchels stay random");
            return;
        }

        std::unordered_map<uint32, std::unordered_map<uint32, Block>> blocks; // satchel -> ref -> block
        do
        {
            Field* f = result->Fetch();
            uint32 satchel = f[0].Get<uint32>();
            uint32 ref = f[1].Get<uint32>();
            uint32 item = f[2].Get<uint32>();
            ItemTemplate const* proto = sObjectMgr->GetItemTemplate(item);
            if (!proto)
                continue;
            g_satchelItems.insert(item);
            if (proto->RandomSuffix)
                g_suffixPool.emplace(int32(proto->RandomSuffix), std::vector<uint32>());
            if (!IsArmorPiece(proto))
                continue;
            Block& b = blocks[satchel][ref];
            b.armorSubclass = proto->SubClass;
            b.armorItems.push_back(item);
            g_itemSatchel[item] = satchel;
            g_itemSlot[item] = proto->InventoryType;
        } while (result->NextRow());

        for (auto& [satchel, refs] : blocks)
            for (auto& [ref, block] : refs)
                g_satchels[satchel].push_back(std::move(block));

        // The suffixes each item can roll, read from the same table the core
        // rolls them from.
        if (QueryResult ench = WorldDatabase.Query("SELECT entry, ench FROM item_enchantment_template"))
        {
            do
            {
                Field* f = ench->Fetch();
                auto it = g_suffixPool.find(int32(f[0].Get<uint32>()));
                if (it != g_suffixPool.end() && sItemRandomSuffixStore.LookupEntry(f[1].Get<uint32>()))
                    it->second.push_back(f[1].Get<uint32>());
            } while (ench->NextRow());
        }

        LOG_INFO("module.classless", "mod-classless-wildcard: {} satchels fit to the opener's armour and stats",
                 g_satchels.size());
    }

    // The armour class the player wears most of, 0 for none.
    uint32 WornArmorClass(Player* player)
    {
        static constexpr uint8 slots[] = {
            EQUIPMENT_SLOT_HEAD, EQUIPMENT_SLOT_SHOULDERS, EQUIPMENT_SLOT_CHEST, EQUIPMENT_SLOT_WAIST,
            EQUIPMENT_SLOT_LEGS, EQUIPMENT_SLOT_FEET, EQUIPMENT_SLOT_WRISTS, EQUIPMENT_SLOT_HANDS };

        std::array<uint32, ITEM_SUBCLASS_ARMOR_PLATE + 1> count{};
        std::array<uint32, ITEM_SUBCLASS_ARMOR_PLATE + 1> ilvl{};
        for (uint8 slot : slots)
        {
            Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot);
            ItemTemplate const* proto = item ? item->GetTemplate() : nullptr;
            if (!proto || proto->Class != ITEM_CLASS_ARMOR ||
                proto->SubClass < ITEM_SUBCLASS_ARMOR_CLOTH || proto->SubClass > ITEM_SUBCLASS_ARMOR_PLATE)
                continue;
            ++count[proto->SubClass];
            ilvl[proto->SubClass] += proto->ItemLevel;
        }

        uint32 best = 0;
        for (uint32 sub = ITEM_SUBCLASS_ARMOR_CLOTH; sub <= ITEM_SUBCLASS_ARMOR_PLATE; ++sub)
            if (count[sub] && (!best || count[sub] > count[best] ||
                               (count[sub] == count[best] && ilvl[sub] >= ilvl[best])))
                best = sub;
        return best;
    }

    // The block of the wanted class, or the nearest class beneath it.
    Block const* BlockFor(std::vector<Block> const& blocks, uint32 wanted)
    {
        Block const* best = nullptr;
        for (Block const& b : blocks)
            if (b.armorSubclass <= wanted && (!best || b.armorSubclass > best->armorSubclass))
                best = &b;
        return best;
    }

    // How much one point of an item stat is worth to each primary stat
    // (STR, AGI, STA, INT, SPI). Stats that serve every build count for none.
    std::array<float, MAX_STATS> StatShare(uint32 itemMod)
    {
        switch (itemMod)
        {
            case ITEM_MOD_STRENGTH:              return { 1, 0, 0, 0, 0 };
            case ITEM_MOD_AGILITY:               return { 0, 1, 0, 0, 0 };
            case ITEM_MOD_STAMINA:               return { 0, 0, 1, 0, 0 };
            case ITEM_MOD_INTELLECT:             return { 0, 0, 0, 1, 0 };
            case ITEM_MOD_SPIRIT:                return { 0, 0, 0, 0, 1 };
            case ITEM_MOD_ATTACK_POWER:
            case ITEM_MOD_RANGED_ATTACK_POWER:   return { 0.5f, 0.5f, 0, 0, 0 };
            case ITEM_MOD_SPELL_POWER:
            case ITEM_MOD_SPELL_PENETRATION:     return { 0, 0, 0, 1, 0 };
            case ITEM_MOD_MANA_REGENERATION:     return { 0, 0, 0, 0, 1 };
            case ITEM_MOD_DEFENSE_SKILL_RATING:
            case ITEM_MOD_DODGE_RATING:
            case ITEM_MOD_PARRY_RATING:
            case ITEM_MOD_BLOCK_RATING:
            case ITEM_MOD_BLOCK_VALUE:           return { 0, 0, 1, 0, 0 };
            default:                             return { 0, 0, 0, 0, 0 };
        }
    }

    float ScoreSuffix(uint32 suffixId, std::array<float, MAX_STATS> const& weight)
    {
        ItemRandomSuffixEntry const* suffix = sItemRandomSuffixStore.LookupEntry(suffixId);
        if (!suffix)
            return 0.0f;

        float score = 0.0f;
        for (uint8 i = 0; i < MAX_ITEM_ENCHANTMENT_EFFECTS; ++i)
        {
            SpellItemEnchantmentEntry const* ench = sSpellItemEnchantmentStore.LookupEntry(suffix->Enchantment[i]);
            if (!ench)
                continue;
            for (uint8 e = 0; e < MAX_SPELL_ITEM_ENCHANTMENT_EFFECTS; ++e)
            {
                if (ench->type[e] != ITEM_ENCHANTMENT_TYPE_STAT)
                    continue;
                std::array<float, MAX_STATS> share = StatShare(ench->spellid[e]);
                for (uint8 s = 0; s < MAX_STATS; ++s)
                    score += float(suffix->AllocationPct[i]) * share[s] * weight[s];
            }
        }
        return score;
    }

    // The suffix that best fits the allocation, 0 when there is no allocation
    // or nothing to choose from.
    uint32 PickSuffix(ItemTemplate const* proto, CharState const* st)
    {
        if (!proto || !proto->RandomSuffix || !st)
            return 0;

        uint32 total = 0;
        for (uint32 points : st->statAlloc)
            total += points;
        if (!total)
            return 0;

        std::array<float, MAX_STATS> weight{};
        for (uint8 s = 0; s < MAX_STATS; ++s)
            weight[s] = float(st->statAlloc[s]) / float(total);

        auto pool = g_suffixPool.find(int32(proto->RandomSuffix));
        if (pool == g_suffixPool.end() || pool->second.empty())
            return 0;

        float best = 0.0f;
        std::vector<uint32> top;
        for (uint32 id : pool->second)
        {
            float score = ScoreSuffix(id, weight);
            if (score > best + 0.5f)
            {
                best = score;
                top.assign(1, id);
            }
            else if (score >= best - 0.5f)
                top.push_back(id);
        }
        if (top.empty() || best <= 0.0f)
            return 0;
        return top[urand(0, uint32(top.size() - 1))];
    }
}

class ClasslessSatchelScript : public MiscScript
{
public:
    ClasslessSatchelScript() : MiscScript("ClasslessSatchelScript", {
        MISCHOOK_ON_AFTER_LOOT_TEMPLATE_PROCESS
    }) { }

    void OnAfterLootTemplateProcess(Loot* loot, LootTemplate const* /*tab*/, LootStore const& store,
                                    Player* player, bool /*personal*/, bool /*noEmptyError*/, uint16 /*lootMode*/) override
    {
        if (!loot || !player || &store != &LootTemplates_Item)
            return;
        if (!sClasslessMgr->cfg.enabled)
            return;

        std::call_once(g_loadOnce, Load);
        if (g_satchels.empty())
            return;

        for (LootItem& li : loot->items)
        {
            if (!g_satchelItems.count(li.itemid))
                continue;

            // the shared cloak, neck or ring keeps its item and only gets a suffix
            uint32 itemId = li.itemid;
            auto sat = g_itemSatchel.find(li.itemid);
            uint32 wanted = sat != g_itemSatchel.end() ? WornArmorClass(player) : 0;
            if (wanted)
            {
                Block const* block = BlockFor(g_satchels.at(sat->second), wanted);
                if (block && !block->armorItems.empty())
                {
                    // the same slot when the class has it, else any of its pieces
                    std::vector<uint32> sameSlot;
                    for (uint32 candidate : block->armorItems)
                        if (g_itemSlot.at(candidate) == g_itemSlot.at(li.itemid))
                            sameSlot.push_back(candidate);
                    std::vector<uint32> const& from = sameSlot.empty() ? block->armorItems : sameSlot;
                    itemId = from[urand(0, uint32(from.size() - 1))];
                }
            }

            if (itemId != li.itemid)
            {
                li.itemid = itemId;
                li.randomSuffix = GenerateEnchSuffixFactor(itemId);
                li.randomPropertyId = Item::GenerateItemRandomPropertyId(itemId);
            }

            if (uint32 suffix = PickSuffix(sObjectMgr->GetItemTemplate(itemId), sClasslessMgr->FindState(player)))
                li.randomPropertyId = -int32(suffix);
        }
    }
};

void AddClasslessSatchelScripts()
{
    new ClasslessSatchelScript();
}
