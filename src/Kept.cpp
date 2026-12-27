// Test build only. Does with records of plugins that share what a player does, such as learning a spell or putting something into a chest,
// and looks after a save and a load whether all of it is still there. It needs the plugins that test/make_plugins.py makes for "kept".
// These have the same kind of record under the same number in each plugin, so that a number says which record is meant
#include "Verify.h"

#include "Engine.h"

#include <format>

namespace Verify {
    namespace {
        bool loaded = false;
        std::set<std::uint32_t> cells;  // the plugins whose cell the player has been in, by their number

        const RE::TESFile* File(std::uint32_t keep) { return Active(std::format("Keep{:02}.esp", keep)); }
        template <class T>
        T* Form(std::uint32_t keep, std::uint32_t raw) {
            const RE::TESFile* file = File(keep);
            return file ? RE::TESForm::LookupByID<T>(Engine::FormID(file, raw)) : nullptr;
        }
        constexpr std::uint32_t kMade = 4;  // for the first so many plugins a potion and an enchanted sword are made

        // What can be done anywhere
        void Do() {
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* made = RE::BGSCreatedObjectManager::GetSingleton();
            auto* sword = RE::TESForm::LookupByID<RE::TESBoundObject>(0x12EB7);
            for (std::uint32_t keep = 0; File(keep); ++keep) {
                auto* spell = Form<RE::SpellItem>(keep, 0x811);
                if (!spell) continue;
                player->AddSpell(spell);
                if (keep % 2) RE::MagicFavorites::GetSingleton()->SetFavorite(spell);
                player->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant)
                    ->CastSpellImmediate(spell, false, player, 1, false, 0, player);
                if (auto* book = Form<RE::TESObjectBOOK>(keep, 0x812); book && keep % 3) {
                    book->data.flags.set(RE::OBJ_BOOK::Flag::kHasBeenRead);
                    book->AddChange(RE::TESObjectBOOK::ChangeFlags::kRead);
                }
                player->AddToFaction(Form<RE::TESFaction>(keep, 0x813), static_cast<std::int8_t>(keep % 5));
                auto* thing = Form<RE::TESObjectMISC>(keep, 0x817);
                if (auto* list = Form<RE::BGSListForm>(keep, 0x814)) list->AddForm(thing);
                player->AddObjectToContainer(Form<RE::AlchemyItem>(keep, 0x816), nullptr, static_cast<std::int32_t>(keep) + 1, nullptr);
                if (keep >= kMade) continue;
                RE::BSTArray<RE::Effect> effects;
                RE::Effect effect;
                effect.effectItem.magnitude = 5;
                effect.effectItem.duration = 60;
                effect.baseEffect = Form<RE::EffectSetting>(keep, 0x810);
                effects.push_back(effect);
                static std::array<RE::BSTSmartPointer<RE::AlchemyItem, RE::BGSCreatedObjectManager::BSTCreatedObjectSmartPointerPolicy>,
                    kMade>
                    all;  // the game deletes one that nobody holds
                auto& potion = all[keep];
                made->AddPotion(potion, effects);
                SKSE::log::info("verify kept: potion {:08X}", potion ? potion->GetFormID() : 0);
                if (potion) player->AddObjectToContainer(potion.get(), nullptr, 1, nullptr);
                if (const auto ref = player->PlaceObjectAtMe(sword, true); ref) {
                    ref->extraList.Add(new RE::ExtraEnchantment(made->AddWeaponEnchantment(effects), 100));
                    player->PickUpObject(ref.get(), 1, false, false);
                }
            }
            if (auto* weather = Form<RE::TESWeather>(5, 0x815)) RE::Sky::GetSingleton()->ForceWeather(weather, true);
        }

        // Whether all of that is there after a load
        void Look() {
            auto* player = RE::PlayerCharacter::GetSingleton();
            Tally spells{"kept, spells"}, favourites{"kept, favourite spells"}, effects{"kept, effects at work"}, books{"kept, books read"},
                factions{"kept, factions"}, lists{"kept, lists a script added to"}, drinks{"kept, drinks"}, potions{"kept, potions made"},
                swords{"kept, enchantments made"}, weathers{"kept, weather"};
            const auto counts = player->GetInventoryCounts();
            std::set<const RE::EffectSetting*> ofPotions, ofSwords;
            std::set<const RE::MagicItem*> working;
            const auto of = [](const RE::MagicItem* item) {
                return item && !item->effects.empty() ? item->effects[0]->baseEffect : nullptr;
            };
            for (const auto& [item, count] : counts)
                if (const auto* potion = item->As<RE::AlchemyItem>(); potion && potion->GetFormID() >> 24 == 0xFF)
                    ofPotions.insert(of(potion));
            for (const auto& [item, data] : player->GetInventory())
                if (data.second && data.second->extraLists)
                    for (auto* extra : *data.second->extraLists)
                        if (const auto* made = extra ? extra->GetByType<RE::ExtraEnchantment>() : nullptr)
                            ofSwords.insert(of(made->enchantment));
            if (auto* active = player->AsMagicTarget()->GetActiveEffectList())
                for (const auto* one : *active)
                    if (one) working.insert(one->spell);
            const auto& liked = RE::MagicFavorites::GetSingleton()->spells;
            for (std::uint32_t keep = 0; File(keep); ++keep) {
                const std::string who = std::format("Keep{:02} ", keep);
                auto* spell = Form<RE::SpellItem>(keep, 0x811);
                auto* thing = Form<RE::TESObjectMISC>(keep, 0x817);
                spells(spell && player->HasSpell(spell), who);
                favourites(spell && std::ranges::contains(liked, static_cast<RE::TESForm*>(spell)) == (keep % 2 != 0), who);
                effects(working.contains(spell), who);
                const auto* book = Form<RE::TESObjectBOOK>(keep, 0x812);
                books(book && book->IsRead() == (keep % 3 != 0), who);
                auto* faction = Form<RE::TESFaction>(keep, 0x813);
                const std::int32_t rank = faction ? player->GetFactionRank(faction, true) : -9;
                factions(rank == static_cast<std::int32_t>(keep % 5), who + std::to_string(rank));
                auto* list = Form<RE::BGSListForm>(keep, 0x814);
                lists((!list && keep == 7) || (list && list->HasForm(thing)), who);
                const auto drink = counts.find(Form<RE::AlchemyItem>(keep, 0x816));
                drinks(drink != counts.end() && drink->second == static_cast<std::int32_t>(keep) + 1, who);
                if (keep >= kMade) continue;
                potions(ofPotions.contains(Form<RE::EffectSetting>(keep, 0x810)), who);
                swords(ofSwords.contains(Form<RE::EffectSetting>(keep, 0x810)), who);
            }
            const auto* sky = RE::Sky::GetSingleton();
            const auto* weather = Form<RE::TESWeather>(5, 0x815);
            weathers(weather && (sky->currentWeather == weather || sky->overrideWeather == weather),
                std::format("Keep05 {:08X} {:08X}", sky->currentWeather ? sky->currentWeather->GetFormID() : 0,
                    sky->overrideWeather ? sky->overrideWeather->GetFormID() : 0));
        }

        // Does something with the things in a plugin's cell, or looks at it after a load
        void Cell(std::uint32_t keep) {
            auto* chest = Form<RE::TESObjectREFR>(keep, 0x820);
            auto* other = Form<RE::TESObjectMISC>(keep + 1, 0x817);
            const auto ref = [&](std::uint32_t raw) { return Form<RE::TESObjectREFR>(keep, raw); };
            auto* faction = Form<RE::TESFaction>(keep, 0x813);
            const auto placed = [&] {  // a thing of the next plugin, made while playing
                std::uint32_t count = 0;
                for (const auto& one : RE::PlayerCharacter::GetSingleton()->GetParentCell()->GetRuntimeData().references)
                    if (one && one->GetFormID() >> 24 == 0xFF && one->GetBaseObject() == other) ++count;
                return count;
            };
            if (!loaded && cells.insert(keep).second) {
                if (!chest || !ref(0x821) || !ref(0x822) || !ref(0x823)) {
                    SKSE::log::error("verify kept: 0 right, 1 wrong; a thing in the cell of Keep{:02} is missing", keep);
                    return;
                }
                chest->AddObjectToContainer(other, nullptr, 7, nullptr);
                ref(0x821)->Disable();
                ref(0x822)->Disable();
                ref(0x822)->SetDelete(true);
                ref(0x823)->extraList.SetOwner(faction);
                ref(0x823)->AddChange(RE::TESObjectREFR::ChangeFlags::kOwnershipExtra);
                RE::PlayerCharacter::GetSingleton()->PlaceObjectAtMe(other, true);
                SKSE::log::info("verify kept: done in the cell of Keep{:02}", keep);
            } else if (loaded) {
                Tally things{"kept, things in a cell"};
                const std::string who = std::format("Keep{:02} ", keep);
                if (!chest) {
                    things(false, who + "no chest");
                    return;
                }
                const auto counts = chest->GetInventoryCounts();
                const auto found = counts.find(other);
                things(found != counts.end() && found->second == 7, who + "in the chest");
                const bool dropped = keep == 7 && !ref(0x821) && !ref(0x823);  // the update of make_plugins.py "dropped" has them no more
                things(dropped || (ref(0x821) && ref(0x821)->IsDisabled()), who + "disabled");
                things(!ref(0x822) || ref(0x822)->IsDeleted() || ref(0x822)->IsDisabled(), who + "deleted");
                things(dropped || (ref(0x823) && ref(0x823)->GetOwner() == faction), who + "owned");
                things(ref(0x824) && !ref(0x824)->IsDisabled() && !ref(0x824)->GetOwner(), who + "left alone");
                things(placed() == 1, who + std::format("made while playing: {}", placed()));
            }
        }
    }

    // Two seconds after the player came into a cell. The first time what can be done anywhere is done as well
    void Playthrough(const RE::TESObjectCELL* cell) {
        for (std::uint32_t keep = 0; File(keep); ++keep) {
            const auto* own = Form<RE::TESObjectCELL>(keep, 0x819);
            if (own != cell) continue;
            if (!loaded && cells.empty()) Do();
            Cell(keep);
        }
    }
    void KeptLoaded() {
        if (!File(0)) return;
        loaded = true;
        Look();
        // The game's function that turns a FormID of a save into the one of now, for every index and some of the numbers: kMissing, which
        // stands for no record, must not come out of it
        static const REL::Relocation<std::uint32_t(RE::BGSSaveLoadGame*, std::uint32_t)> convert{RELOCATION_ID(34673, 35596)};
        std::uint32_t strange = 0;
        for (std::uint32_t index = 0; index < 0xFE; ++index)
            for (const std::uint32_t raw : {0x814u, 0x821u, 0x823u})
                strange += convert(RE::BGSSaveLoadGame::GetSingleton(), index << 24 | raw) == 0xFF000001;
        SKSE::log::info("verify kept, FormIDs of the save that lead to a record nobody has: {}",
            strange ? std::format("0 right, {} wrong", strange) : "1 right, 0 wrong");
        // One plugin does not have such a record any more, and another plugin on its index has that number: what the save has for it is to
        // be left out, and no record is to be made for it
        for (const std::uint32_t formID : {0u, 0xFF000001u})
            SKSE::log::info("verify kept, no record made of {:08X}: {}", formID,
                RE::TESForm::LookupByID(formID) ? "0 right, 1 wrong" : "1 right, 0 wrong");
    }
}
