// Test build only. Goes through all records in memory and writes the links from one to another into IndexMapperNG-graph.bin: the place in
// the record and both records, by numbers. IndexMapperNG-graph.txt says what these numbers are. A record is known by its plugin and its
// number there and not by its FormID, so that the links are the same with and without plugins that share. test/graph.py compares the runs.
// Not seen: most of what lies behind two pointers, and in arrays of things that are longer than 8 bytes, except for the lists in Lists.
#include "Verify.h"

#include "Engine.h"
#include "Map.h"

#include <chrono>
#include <format>

#include <filesystem>
#include <fstream>
#include <map>
#include <unordered_map>

namespace Verify {
    namespace {
        // How large each type of record is in memory
        constexpr std::pair<RE::FormType, std::uint32_t> kSizes[]{{RE::FormType::AcousticSpace, 0x48}, {RE::FormType::Action, 0x30},
            {RE::FormType::Activator, 0xC8}, {RE::FormType::ActorCharacter, 0x98}, {RE::FormType::ActorValueInfo, 0x128},
            {RE::FormType::AddonNode, 0x80}, {RE::FormType::AlchemyItem, 0x168}, {RE::FormType::Ammo, 0x130},
            {RE::FormType::AnimatedObject, 0x68}, {RE::FormType::Apparatus, 0x120}, {RE::FormType::Armature, 0x178},
            {RE::FormType::Armor, 0x228}, {RE::FormType::ArtObject, 0x70}, {RE::FormType::AssociationType, 0x48},
            {RE::FormType::BodyPartData, 0x88}, {RE::FormType::Book, 0x138}, {RE::FormType::CameraPath, 0x58},
            {RE::FormType::CameraShot, 0xC0}, {RE::FormType::Cell, 0x90}, {RE::FormType::Class, 0x78}, {RE::FormType::Climate, 0x80},
            {RE::FormType::CollisionLayer, 0x60}, {RE::FormType::ColorForm, 0x38}, {RE::FormType::CombatStyle, 0xA0},
            {RE::FormType::ConstructibleObject, 0x58}, {RE::FormType::Container, 0xD0}, {RE::FormType::Debris, 0x38},
            {RE::FormType::Dialogue, 0x60}, {RE::FormType::DialogueBranch, 0x40}, {RE::FormType::Door, 0xD0},
            {RE::FormType::DualCastData, 0x60}, {RE::FormType::EffectShader, 0x220}, {RE::FormType::Enchantment, 0xC0},
            {RE::FormType::EncounterZone, 0x48}, {RE::FormType::EquipSlot, 0x40}, {RE::FormType::Explosion, 0xE8},
            {RE::FormType::Eyes, 0x48}, {RE::FormType::Faction, 0x100}, {RE::FormType::Flora, 0xE8}, {RE::FormType::Footstep, 0x30},
            {RE::FormType::FootstepSet, 0x98}, {RE::FormType::FormList, 0x48}, {RE::FormType::Furniture, 0xF0},
            {RE::FormType::Global, 0x38}, {RE::FormType::Grass, 0x78}, {RE::FormType::Hazard, 0xB8}, {RE::FormType::HeadPart, 0x120},
            {RE::FormType::Idle, 0x68}, {RE::FormType::IdleMarker, 0x78}, {RE::FormType::ImageAdapter, 0x2E0},
            {RE::FormType::ImageSpace, 0x70}, {RE::FormType::Impact, 0xB0}, {RE::FormType::ImpactDataSet, 0x58}, {RE::FormType::Info, 0x48},
            {RE::FormType::Ingredient, 0x140}, {RE::FormType::KeyMaster, 0x100}, {RE::FormType::Keyword, 0x28}, {RE::FormType::Land, 0x48},
            {RE::FormType::LandTexture, 0x50}, {RE::FormType::LensFlare, 0x40}, {RE::FormType::LeveledItem, 0x58},
            {RE::FormType::LeveledNPC, 0x90}, {RE::FormType::LeveledSpell, 0x58}, {RE::FormType::Light, 0x130},
            {RE::FormType::LightingMaster, 0xA0}, {RE::FormType::LoadScreen, 0x38}, {RE::FormType::Location, 0xF0},
            {RE::FormType::LocationRefType, 0x28}, {RE::FormType::MagicEffect, 0x198}, {RE::FormType::MaterialObject, 0xB8},
            {RE::FormType::MaterialType, 0x50}, {RE::FormType::MenuIcon, 0x30}, {RE::FormType::Message, 0x68}, {RE::FormType::Misc, 0x100},
            {RE::FormType::MovableStatic, 0xB0}, {RE::FormType::MovementType, 0x60}, {RE::FormType::MusicTrack, 0x38},
            {RE::FormType::MusicType, 0x78}, {RE::FormType::NPC, 0x268}, {RE::FormType::NavMesh, 0x140}, {RE::FormType::Navigation, 0xF0},
            {RE::FormType::Note, 0xB8}, {RE::FormType::Outfit, 0x38}, {RE::FormType::Package, 0xE0}, {RE::FormType::Perk, 0x80},
            {RE::FormType::Quest, 0x268}, {RE::FormType::Race, 0x4B8}, {RE::FormType::Ragdoll, 0x1B8}, {RE::FormType::Reference, 0x98},
            {RE::FormType::ReferenceEffect, 0x38}, {RE::FormType::Region, 0x50}, {RE::FormType::Relationship, 0x40},
            {RE::FormType::ReverbParam, 0x38}, {RE::FormType::Scene, 0xC8}, {RE::FormType::Script, 0x80}, {RE::FormType::Scroll, 0x168},
            {RE::FormType::Shout, 0xA8}, {RE::FormType::SoulGem, 0x110}, {RE::FormType::Sound, 0x38}, {RE::FormType::SoundCategory, 0x58},
            {RE::FormType::SoundOutputModel, 0x40}, {RE::FormType::SoundRecord, 0x30}, {RE::FormType::Spell, 0xE8},
            {RE::FormType::Static, 0x80}, {RE::FormType::StaticCollection, 0x68}, {RE::FormType::StoryManagerBranchNode, 0x60},
            {RE::FormType::StoryManagerEventNode, 0x68}, {RE::FormType::StoryManagerQuestNode, 0xE0},
            {RE::FormType::TalkingActivator, 0xD8}, {RE::FormType::TextureSet, 0x130}, {RE::FormType::Tree, 0xC8},
            {RE::FormType::VoiceType, 0x38}, {RE::FormType::VolumetricLighting, 0x50}, {RE::FormType::Water, 0x260},
            {RE::FormType::Weapon, 0x220}, {RE::FormType::Weather, 0x8D8}, {RE::FormType::WordOfPower, 0x38},
            {RE::FormType::WorldSpace, 0x358}};
        using Words = std::array<std::uint64_t, 8>;
        // Copies memory that may not be there. False: it is not
        bool Copy(void* to, const void* from, std::size_t size) {
            __try {
                std::memcpy(to, from, size);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }
        std::unordered_map<std::uint64_t, std::uint32_t> forms;  // address of a record: its number in the file
        std::unordered_map<std::uint32_t, std::uint32_t> ids;    // the same by FormID
        std::map<std::string, std::uint32_t> places;             // record type and place in it: its number in the file
        std::ofstream out;
        std::uint32_t source = 0;  // the record that is looked at
        std::string type;          // and its type

        // A link from that record. path: where in it, as offsets from one pointer to the next
        void Add(const std::string& path, std::uint32_t to) {
            const std::uint32_t place = places.try_emplace(type + " " + path, static_cast<std::uint32_t>(places.size())).first->second;
            const std::uint32_t link[]{place, source, to};
            out.write(reinterpret_cast<const char*>(link), sizeof(link));
        }
        // Whether this can be a pointer
        bool Pointer(std::uint64_t word) { return word > 0x10000 && word < 0x7F0000000000 && word % 8 == 0; }
        // Looks for links in what a pointer leads to, and in the nodes behind that if it is a list
        void Follow(std::uint64_t at, const std::string& path, int depth) {
            Words words{};
            for (int node = 0; node < 64 && Copy(words.data(), reinterpret_cast<const void*>(at), sizeof(words)); ++node) {
                for (std::size_t i = 0; i < words.size(); ++i) {
                    if (!Pointer(words[i])) continue;
                    if (const auto found = forms.find(words[i]); found != forms.end())
                        Add(std::format("{}>{:X}", path, i * 8), found->second);
                    else if (depth && i) Follow(words[i], std::format("{}>{:X}", path, i * 8), depth - 1);
                }
                // A list: the pointer to the next node comes first, or behind one to a record
                const std::uint64_t next = Pointer(words[0]) && !forms.contains(words[0])                               ? words[0]
                                           : forms.contains(words[0]) && Pointer(words[1]) && !forms.contains(words[1]) ? words[1]
                                                                                                                        : 0;
                if (!next || next == at) break;
                at = next;
            }
        }
    }

    namespace {
        // The lists that matter most in play, whole and with every entry's place: leveled lists, containers, inventories, form lists,
        // factions, perks, and a cell's world and light
        void Lists(RE::TESForm* form) {
            const auto add = [&](const char* list, std::size_t entry, const RE::TESForm* to) {
                if (const auto found = forms.find(reinterpret_cast<std::uint64_t>(to)); found != forms.end())
                    Add(std::format("={} {}", list, entry), found->second);
            };
            if (const auto* list = skyrim_cast<RE::TESLeveledList*>(form))
                for (std::uint32_t i = 0; i < list->entries.size(); ++i) add("leveled", i, list->entries[i].form);
            if (const auto* list = skyrim_cast<RE::TESContainer*>(form))
                for (std::uint32_t i = 0; i < list->numContainerObjects; ++i)
                    if (list->containerObjects[i]) add("item", i, list->containerObjects[i]->obj);
            if (const auto* list = skyrim_cast<RE::BGSPerkRankArray*>(form))
                for (std::uint32_t i = 0; i < list->perkCount; ++i) add("perk", i, list->perks[i].perk);
            if (const auto* list = form->As<RE::BGSListForm>())
                for (std::uint32_t i = 0; i < list->forms.size(); ++i) add("form", i, list->forms[i]);
            if (const auto* npc = form->As<RE::TESNPC>())
                for (std::uint32_t i = 0; i < npc->factions.size(); ++i) add("faction", i, npc->factions[i].faction);
            if (const auto* cell = form->As<RE::TESObjectCELL>()) {
                add("world", 0, cell->GetRuntimeData().worldSpace);
                add("light", 0, cell->GetRuntimeData().lightingTemplate);
            }
        }
    }

    void Graph() {
        const auto start = std::chrono::steady_clock::now();
        std::map<RE::FormType, std::uint32_t> sizes(std::begin(kSizes), std::end(kSizes));
        std::vector<RE::TESForm*> all;
        {
            const auto& [map, lock] = RE::TESForm::GetAllForms();
            const RE::BSReadLockGuard guard{lock};
            for (const auto& [id, form] : *map)
                if (form && id >> 24 != 0xFF) all.push_back(form);
        }
        std::ofstream names("Data/SKSE/Plugins/IndexMapperNG-graph.txt");
        out.open("Data/SKSE/Plugins/IndexMapperNG-graph.bin", std::ios::binary);
        forms.reserve(all.size());
        for (std::uint32_t number = 0; number < all.size(); ++number) {
            const RE::TESForm* form = all[number];
            const RE::TESFile* first = form->GetFile(0);
            const RE::TESFile* owner = Engine::Owner(form->GetFormID());
            names << std::format("form {} {:06X} {}\n", number, Engine::Original(form->GetFormID()),
                Shared::Lower(owner ? owner->fileName : first ? first->fileName : "none"));
            forms[reinterpret_cast<std::uint64_t>(form)] = ids[form->GetFormID()] = number;
        }
        std::vector<std::uint64_t> words;
        for (RE::TESForm* form : all) {
            source = forms.find(reinterpret_cast<std::uint64_t>(form))->second;
            type = RE::FormTypeToString(form->GetFormType());
            Lists(form);
            const auto size = sizes.find(form->GetFormType());
            if (size == sizes.end()) continue;
            words.assign(size->second / 8, 0);
            if (!Copy(words.data(), form, words.size() * 8)) continue;
            for (std::size_t i = 1; i < words.size(); ++i) {
                const std::uint64_t word = words[i];
                const std::string path = std::format("{:X}", i * 8);
                if (const auto found = forms.find(word); found != forms.end()) {
                    Add(path, found->second);
                } else if (Pointer(word)) {
                    const std::uint32_t room = i + 2 < words.size() ? static_cast<std::uint32_t>(words[i + 1]) : 0,
                                        count = i + 2 < words.size() ? static_cast<std::uint32_t>(words[i + 2]) : 0;
                    std::uint64_t one = 0;
                    if (count && count <= room && room <= 0x4000) {  // an array
                        for (std::uint32_t at = 0; at < count && Copy(&one, reinterpret_cast<const void*>(word + at * 8), 8); ++at)
                            if (const auto item = forms.find(one); item != forms.end()) Add(path + "[]", item->second);
                            else if (Pointer(one)) Follow(one, path + "[]", 0);
                    } else {
                        Follow(word, path, 1);
                    }
                } else if (i > 3) {
                    for (const std::uint32_t half : {static_cast<std::uint32_t>(word), static_cast<std::uint32_t>(word >> 32)})
                        if (half >= 0x01000000)
                            if (const auto id = ids.find(half); id != ids.end()) Add(path + "#", id->second);
                }
            }
        }
        for (const auto& [place, number] : places) names << std::format("place {} {}\n", number, place);
        out.close();
        SKSE::log::info("verify: links of {} records written in {} ms", all.size(),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
        forms.clear();
        ids.clear();
        places.clear();
    }
}
