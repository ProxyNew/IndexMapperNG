// Test build only: compares what the game has in memory with what the plugin files say, in a game with the plugins of test/make_plugins.py
// and also in one with a real load order. Every check writes a line to the log with how often it was right and wrong.
//   Loaded     after the plugins are loaded: records, links, names, and what other DLLs get (Probe)
//   Saving     before a save: gives the player items and sets global variables, by which AfterLoad knows after a load whether they are
//   right
//   Mods       what script functions of other mods write and find again, when these mods are installed
//   Heard      decides when each of these runs Links between records are checked in Graph.cpp, more of what a save keeps in Kept.cpp.
#include "Verify.h"

#include "Engine.h"
#include "Map.h"
#include "../include/IndexMapperNGAPI.h"

#include <random>
#include <algorithm>
#include <Psapi.h>
#include <format>
#include <fstream>
#include <map>
#include <ranges>
#include <thread>

namespace Verify {
    namespace {
        constexpr std::uint32_t kRecord = 'PLIM';  // FormIDs of the test plugins' records in the co-save
        // The test plugins have numbers. 0 to 399 are LimitNNN.esp, which are full. From 10000 on they are LightNNNN.esp, which are light;
        // every fourth of these has no records of its own
        constexpr std::uint32_t kLight = 10000;
        constexpr std::uint32_t kEnd = 16000;
        // make_plugins.py can make the test plugins with other record numbers for each of them. This is the same as varied() there
        bool vary = false;
        std::uint32_t Vary(std::uint32_t number, std::uint32_t raw) {
            if (!vary || number >= kLight) return raw;
            constexpr std::array<std::uint32_t, 9> keys{
                0x000D62, 0x000D63, 0x001D62, 0x002D62, 0x0ABCDE, 0x00F123, 0x003D65, 0x004D66, 0x004D67};
            const auto key = static_cast<std::uint32_t>(std::ranges::find(keys, raw) - keys.begin());  // 9: the tree
            const std::array<std::uint32_t, 10> pages{0, 0, 1 + number % 5, 2 + number % 7, 0x20 + number * 3 % 200, 0xF, 3, 4, 4, 0xF};
            return pages[key] << 12 | (0x100 + number * 12 + key);
        }
        // The numbers of the records that a test plugin has; and of the item and the global variable that are used for the checks
        std::vector<std::uint32_t> Raws(std::uint32_t number) {
            if (number < kLight)
                return {
                    Vary(number, 0x000D62), Vary(number, 0x001D62), Vary(number, 0x0ABCDE), Vary(number, 0x002D62), Vary(number, 0x000D63)};
            if (number % 4 == 3) return {};
            return {0x800, 0x801, 0x802};
        }
        std::uint32_t Misc(std::uint32_t number) { return number < kLight ? Vary(number, 0x002D62) : 0x801; }
        std::uint32_t Value(std::uint32_t number) { return number < kLight ? Vary(number, 0x001D62) : 0x800; }

        std::string Name(std::uint32_t number) {
            return number < kLight ? std::format("Limit{:03}.esp", number) : std::format("Light{:04}.esp", number - kLight);
        }

        std::map<std::uint32_t, RE::TESFile*> files;  // the active test plugins, by their number
        std::vector<const RE::TESFile*> sharing;      // all plugins that share

        RE::TESFile* File(std::uint32_t number) {
            const auto found = files.find(number);
            return found == files.end() ? nullptr : found->second;
        }

        // Calls call for each record that belongs to the plugin whose file it is in, with its number there and whether it is in a cell or a
        // topic. False: the file cannot be read
        bool EachOwn(const RE::TESFile* file, const auto& call) {
            Shared::Contents contents;
            if (!Shared::Read(std::filesystem::path(file->path) / file->fileName, contents)) return false;
            for (const auto& [record, placed] : contents.records)
                if (record >> 24 >= contents.masters.size()) call(record & 0xFFFFFF, placed);
            return true;
        }

        // The FormID that a record has now, from the game's own function, as Game.GetFormFromFile asks it
        std::uint32_t Runtime(const RE::TESFile* file, std::uint32_t raw) { return Engine::FormID(file, raw); }

        // Whether the record has kept its number, so that index and number put together are its FormID
        bool Kept(const RE::TESFile* file, std::uint32_t raw) {
            return ((Runtime(file, raw) ^ raw) & (file->IsLight() ? 0xFFF : 0xFFFFFF)) == 0;
        }

        template <class T>
        T* Form(std::uint32_t number, std::uint32_t raw) {
            const RE::TESFile* file = File(number);
            return file ? RE::TESForm::LookupByID<T>(Runtime(file, raw)) : nullptr;
        }

        // Whether the save has this record from a time before an update that made the plugin a light one, where its number is too large
        bool Cut(const RE::TESFile* file, std::uint32_t raw) { return raw > 0xFFF && Runtime(file, raw) == Runtime(file, raw & 0xFFF); }

        // Whether a global variable of a test plugin has this value
        void Global(Tally& tally, std::uint32_t number, std::uint32_t raw, float expected) {
            const auto* global = Form<RE::TESGlobal>(number, raw);
            tally(global && global->value == expected,
                std::format("{} {:06X}: {}, expected {}", number, raw, global ? global->value : -1.0F, expected));
        }

        // A line for each plugin with check sums of which of its records are in memory, by raw FormID and type: these have to be the same
        // whether it shares or not
        void Forms(const char* when) {
            static std::map<const RE::TESFile*, std::set<std::uint32_t>> before;  // which were loaded the time before
            for (RE::TESFile* file : RE::TESDataHandler::GetSingleton()->files) {
                if (file && std::string_view(file->fileName).starts_with("Li") && file->fileName[5] < ':') continue;  // a test plugin
                std::set<std::uint32_t> own;
                if (!file || file->compileIndex == 0xFF || !EachOwn(file, [&](std::uint32_t raw, bool) { own.insert(raw); })) continue;
                std::uint32_t loaded = 0;
                std::uint64_t mark = 0;
                std::uint32_t others = 0;  // forms whose first file is not this one, and which file it is
                std::uint64_t which = 0;
                std::set<std::uint32_t> now;
                std::string later;
                std::size_t more = 0;
                for (const std::uint32_t raw : own) {
                    const auto* form = RE::TESForm::LookupByID(Runtime(file, raw));
                    if (!form) continue;
                    ++loaded;
                    now.insert(raw);
                    if (const auto known = before.find(file); known != before.end() && !known->second.contains(raw) && ++more <= 12)
                        later += std::format(" {:06X} {}", raw, RE::FormTypeToString(form->GetFormType()));
                    mark += (std::uint64_t{raw} << 8 | std::to_underlying(form->GetFormType())) * 0x9E3779B97F4A7C15 >> 7;
                    const RE::TESFile* first = form->GetFile(0);
                    if (first == file) continue;
                    ++others;
                    for (const char c : std::string_view(first ? first->fileName : "")) which = which * 31 + static_cast<unsigned char>(c);
                }
                SKSE::log::info("forms {} {}: {} records, {} loaded, {:016X}, {} first in another file, {:016X}", when, file->fileName,
                    own.size(), loaded, mark, others, which);
                if (more) SKSE::log::info("forms {} {}: {} loaded since:{}", when, file->fileName, more, later);
                before[file] = std::move(now);
            }
        }

        // How many of its item the player gets for a test plugin
        std::int32_t Count(std::uint32_t number) { return static_cast<std::int32_t>(number % 7) + 1; }

        void Saving() {
            Forms("in the world");
            Tally tally{"items given and globals set before the save"};
            for (const auto& [number, file] : files) {
                if (Raws(number).empty() || Cut(file, Value(number))) continue;
                auto* misc = Form<RE::TESObjectMISC>(number, Misc(number));
                auto* global = Form<RE::TESGlobal>(number, Value(number));
                tally(misc && global, Name(number));
                if (!misc || !global) continue;
                auto* player = RE::PlayerCharacter::GetSingleton();
                const std::int32_t has = player->GetItemCount(misc);
                if (has < Count(number)) player->AddObjectToContainer(misc, nullptr, Count(number) - has, nullptr);
                global->value = static_cast<float>(number) + 9000;
            }
        }

        // Things that are taken from one interior to the next. A save has such a thing although its own cell is not loaded
        struct Moved {
            std::uint32_t number, raw, cell;
        };
        constexpr std::uint32_t kMoved = 'PLMV';  // in the co-save: where these things are
        constexpr std::uint32_t kMade =
            'MADE';  // the FormID of a record that a DLL makes in Limit007.esp, which has an index of its own (probe.cpp)
        constexpr std::uint32_t kMadeNumber = 0x5BADE5;  // no plugin of make_plugins.py has it
        bool updatedSet = false;
        std::vector<Moved> carriedRefs;   // from the last interior
        std::vector<Moved> movedRefs;     // moved since the start of the game
        std::vector<Moved> expectedRefs;  // moved in the save that is loaded
        // The player is in this interior: moves what was taken along to it, and takes along what is there
        void Carry(const RE::TESObjectCELL* cell) {
            std::vector<Moved> next;
            for (const auto& ref : cell->GetRuntimeData().references)
                if (ref && ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Misc))
                    for (const auto& [number, file] : files)
                        if (ref->GetFile(0) == file && number < kLight &&
                            Runtime(file, Vary(number, number % 10 ? 0x004D67 : 0x004D66)) == ref->GetFormID() &&
                            cell->GetFile(0) != nullptr)
                            next.push_back({number, Vary(number, number % 10 ? 0x004D67 : 0x004D66), cell->GetFormID()});
            SKSE::GetTaskInterface()->AddTask([next = std::move(next), id = cell->GetFormID()] {
                for (Moved one : std::exchange(carriedRefs, next)) {
                    auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(Runtime(File(one.number), one.raw));
                    const bool fits = ref && one.cell != id &&
                                      !std::ranges::contains(movedRefs, std::pair(one.number, one.raw),
                                          [](const Moved& other) { return std::pair(other.number, other.raw); });
                    if (!fits) continue;
                    ref->MoveTo(RE::PlayerCharacter::GetSingleton());
                    one.cell = id;
                    std::erase_if(expectedRefs, [&](const Moved& other) {
                        return other.number == one.number && other.raw == one.raw;
                    });  // no longer where the save has it
                    movedRefs.push_back(one);
                    SKSE::log::info("verify: {} {:06X} moved to {:08X}", Name(one.number), one.raw, id);
                }
            });
        }
        // Whether these things are in the cell that they were moved to, once that is loaded. Before that not all of them are in memory
        void CheckMoved(std::uint32_t loaded) {
            Tally tally{"things moved to another cell, there when it is loaded"};
            for (const auto& list : {expectedRefs, movedRefs})
                for (const Moved& one : list) {
                    const auto* file = File(one.number);
                    if (one.cell != loaded || !file || Cut(file, one.raw) || (updatedSet && one.raw == 0x004D67))
                        continue;  // that one is in no plugin any more
                    const auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(Runtime(file, one.raw));
                    const auto* cell = ref ? ref->GetParentCell() : nullptr;
                    tally(cell && cell->GetFormID() == one.cell,
                        std::format("{} {:06X}: {}, in {:08X}, expected {:08X}", Name(one.number), one.raw, ref ? "there" : "missing",
                            cell ? cell->GetFormID() : 0, one.cell));
                }
        }

        void AfterLoad() {
            Tally marks{"plugins that share and are not marked as light, also after a DLL opened them"};
            for (const RE::TESFile* file : sharing) marks(!file->IsLight(), file->fileName);
            Tally items{"items after the load"};
            Tally globals{"globals after the load"};
            Tally strange{"items either right or gone"};
            for (const auto& [number, file] : files) {
                if (Raws(number).empty()) continue;
                if (Cut(file, Value(number))) {  // that record's value must not have come to the one left
                    const auto* left = Form<RE::TESGlobal>(number, Value(number));
                    strange(left && left->value != static_cast<float>(number) + 9000,
                        std::format("{}: the global left has another's value", number));
                    continue;
                }
                auto* misc = Form<RE::TESObjectMISC>(number, Misc(number));
                const std::int32_t has = misc ? RE::PlayerCharacter::GetSingleton()->GetItemCount(misc) : -1;
                items(has == Count(number), std::format("{}: {}", number, has));
                strange(has == Count(number) || has == 0, std::format("{}: {}", number, has));
                Global(globals, number, Value(number), static_cast<float>(number) + 9000);
            }
        }

        void WriteCoSave(SKSE::SerializationInterface* save) {
            Engine::SaveMap(save);
            if (!save->OpenRecord(kRecord, 1)) return;
            for (const auto& [number, file] : files) {
                for (const std::uint32_t raw : Raws(number)) {
                    if (Cut(file, raw)) continue;
                    const std::uint32_t entry[] = {number, raw, Runtime(file, raw)};
                    save->WriteRecordData(entry, sizeof(entry));
                }
            }
            if (save->OpenRecord(kMoved, 1))
                for (const auto& list : {expectedRefs, movedRefs})
                    for (const Moved& one : list) save->WriteRecordData(&one, sizeof(one));
            if (const RE::TESFile* file = File(7); file && std::ranges::count_if(files, [&](const auto& other) {
                    return other.second->compileIndex == file->compileIndex;
                }) == 1 && save->OpenRecord(kMade, 1)) {
                const std::uint32_t made = Runtime(file, kMadeNumber);
                save->WriteRecordData(&made, sizeof(made));
            }
        }

        void ReadCoSave(SKSE::SerializationInterface* save) {
            std::uint32_t type = 0;
            std::uint32_t version = 0;
            std::uint32_t length = 0;
            Tally tally{"co-save FormIDs"};
            Tally strange{"co-save FormIDs either right or refused"};
            expectedRefs.clear();
            movedRefs.clear();
            carriedRefs.clear();
            while (save->GetNextRecordInfo(type, version, length)) {
                std::uint32_t entry[3];
                if (type == kMade) {
                    Tally made{"a record that a DLL made in an index of its own, in a save"};
                    save->ReadRecordData(entry, sizeof(entry[0]));
                    std::uint32_t now = 0;
                    const bool resolved = save->ResolveFormID(entry[0], now);
                    made(resolved && File(7) && now == Runtime(File(7), kMadeNumber) && (now & 0xFFFFFF) == kMadeNumber,
                        std::format("{:08X} became {:08X}", entry[0], now));
                }
                for (Moved one; type == kMoved && length >= sizeof(one); length -= sizeof(one)) {
                    save->ReadRecordData(&one, sizeof(one));
                    if (save->ResolveFormID(one.cell, one.cell)) expectedRefs.push_back(one);
                }
                for (; type == kRecord && length >= sizeof(entry); length -= sizeof(entry)) {
                    save->ReadRecordData(entry, sizeof(entry));
                    const RE::TESFile* file = File(entry[0]);
                    std::uint32_t now = 0;
                    const bool resolved = save->ResolveFormID(entry[2], now);
                    strange(!resolved || (file && !Cut(file, entry[1]) && now == Runtime(file, entry[1])),
                        std::format("{} {:06X}: {:08X} became {:08X}", entry[0], entry[1], entry[2], now));
                    if (file && !Cut(file, entry[1]))
                        tally(resolved && now == Runtime(file, entry[1]), std::format("{} {:06X}: {:08X} became {:08X}, expected {:08X}",
                                                                              entry[0], entry[1], entry[2], now, Runtime(file, entry[1])));
                    else tally(!resolved, std::format("{} is gone, or cut, but {:08X} became {:08X}", entry[0], entry[2], now));
                }
            }
        }

        struct Cells : RE::BSTEventSink<RE::TESCellFullyLoadedEvent> {
            RE::BSEventNotifyControl ProcessEvent(
                const RE::TESCellFullyLoadedEvent* event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override {
                if (!event || !event->cell || !event->cell->IsInteriorCell()) return RE::BSEventNotifyControl::kContinue;
                std::string refs;
                for (const auto& ref : event->cell->GetRuntimeData().references)
                    if (ref && ref->GetBaseObject() && ref->GetBaseObject()->Is(RE::FormType::Misc))
                        refs += std::format(" {:08X}({})", ref->GetFormID(), ref->GetBaseObject()->GetName());
                for (const auto& ref : event->cell->GetRuntimeData().references) {
                    if (!ref || !ref->GetBaseObject() || !ref->GetBaseObject()->Is(RE::FormType::Tree)) continue;
                    for (const auto& [number, plugin] : files) {
                        const std::uint32_t raw = Vary(number, 0x00F200 + number);
                        if (number >= kLight || Runtime(plugin, raw) != ref->GetFormID()) continue;
                        const std::uint32_t expected = (ref->GetFormID() & 0xFFFFFF) == raw ? 0x05000000 | raw : ref->GetFormID();
                        const std::uint32_t now = Engine::TreeFormID(0x05000000 | raw);
                        SKSE::log::info("verify distant tree {:06X} of {}: {:08X}, {}", raw, plugin->fileName, now,
                            now == expected && Engine::TreeFormID(now) == now ? "1 right, 0 wrong" : "0 right, 1 wrong");
                    }
                }
                const RE::TESFile* file = event->cell->GetFile(0);
                SKSE::log::info("verify cell {:08X} of {}: misc{}", event->cell->GetFormID(), file ? file->fileName : "?",
                    refs.size() > 600 ? " (many)" : refs);
                Carry(event->cell);
                std::thread([id = event->cell->GetFormID()] {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    SKSE::GetTaskInterface()->AddTask([id] {
                        CheckMoved(id);
                        Playthrough(RE::TESForm::LookupByID<RE::TESObjectCELL>(id));
                    });
                }).detach();
                return RE::BSEventNotifyControl::kContinue;
            }
        } cells;

        // Whether every record of the plugins that share is in memory under the FormID that the game gives it, and the names of its voice
        // and face files are right
        void Records(const std::vector<const RE::TESFile*>& moved) {
            static const REL::Relocation<bool(RE::TESNPC*, char*, std::uint32_t)> faceTint{RELOCATION_ID(24204, 24708)};
            static const REL::Relocation<void(const void*, char*, RE::TESForm*, RE::TESForm*)> voice{RELOCATION_ID(24989, 25495)};
            Tally faces{"face file names"};
            Tally lines{"voice file names"};
            Tally back{"records with their own number that a DLL finds by plugin and number"};
            Tally owners{"owners of the sharing plugins' records"};
            std::string strangers;
            std::uint32_t missing = 0;  // records that are not in memory
            std::uint32_t other = 0;    // records with another number
            std::uint32_t strange = 0;  // those of them where a DLL finds something else under the number in the file
            for (const RE::TESFile* file : moved)
                EachOwn(file, [&](std::uint32_t raw, bool placed) {
                    auto* form = RE::TESForm::LookupByID(Runtime(file, raw));
                    if (!form) {
                        if (!placed && ++missing <= 8) strangers += std::format(" {:06X} of {}", raw, file->fileName);
                        return;
                    }
                    const std::uint32_t found = RE::TESDataHandler::GetSingleton()->LookupFormID(raw, file->fileName);
                    const bool right = RE::TESForm::LookupByID(found) == form;
                    owners(Engine::Owner(form->GetFormID()) == file, std::format("{:08X} of {}", form->GetFormID(), file->fileName));
                    if (!Kept(file, raw)) ++other, strange += RE::TESForm::LookupByID(found) != nullptr;
                    else
                        back(right, std::format("{} {:06X}: {:08X}, a DLL finds {:08X}, first file {}", file->fileName, raw,
                                        form->GetFormID(), found, form->GetFile(0) ? form->GetFile(0)->fileName : "none"));
                    char name[0x104]{};
                    if (auto* npc = form->As<RE::TESNPC>(); npc && !npc->faceNPC) {
                        faceTint(npc, name, sizeof(name));
                        faces(std::string_view(name).ends_with(std::format("{}\\{:08X}.dds", file->fileName, raw)),
                            std::format("{} {:06X}: {}", file->fileName, raw, name));
                    } else if (auto* info = form->As<RE::TESTopicInfo>(); info && info->parentTopic && !info->dataInfo) {
                        std::uint8_t response[0x20]{};
                        response[0x10] = 1;
                        voice(response, name, info->parentTopic, info);
                        lines(std::string_view(name).ends_with(std::format("_{:08X}_1", raw)),
                            std::format("{} {:06X}: {}", file->fileName, raw, name));
                    }
                });
            SKSE::log::info("verify: {} records outside of cells and topics are no form (outdoor cells are none until one is near):{}",
                missing, strangers);
            SKSE::log::info("verify: {} records have another number; for {} of them a DLL that asks by the file's finds another record",
                other, strange);
        }

        template <class Function>
        Function* Of(HMODULE module, const char* name) {
            return reinterpret_cast<Function*>(GetProcAddress(module, name));
        }

        // What another mod's DLL gets that works with indexes in all the usual ways. test/probe.cpp is such a DLL: its functions are called
        // for every record of every plugin that shares
        void Probe(const std::vector<const RE::TESFile*>& moved) {
            const HMODULE probe = GetModuleHandleW(L"IndexMapperNGProbe.dll");
            if (!probe) return;
            const auto inMod = Of<bool(const RE::TESFile*, std::uint32_t)>(probe, "Probe_InMod");
            const auto first = Of<const RE::TESFile*(const RE::TESFile* const*, std::uint32_t, const RE::TESForm*)>(probe, "Probe_First");
            const auto byIndex = Of<const RE::TESFile*(const RE::TESForm*)>(probe, "Probe_ByIndex");
            const auto position = Of<const RE::TESFile*(std::uint32_t)>(probe, "Probe_Position");
            const auto search = Of<const RE::TESFile*(const RE::TESForm*)>(probe, "Probe_Search");
            const auto same = Of<bool(const RE::TESForm*, const RE::TESForm*)>(probe, "Probe_Same");
            const auto formID = Of<std::uint32_t(const char*, std::uint32_t)>(probe, "Probe_FormID");
            const auto join = Of<std::uint32_t(const RE::TESFile*, std::uint32_t)>(probe, "Probe_Join");
            const auto met = Of<std::uint32_t(const RE::TESFile*, const std::uint32_t*)>(probe, "Probe_Met");
            const auto tested = Of<std::uint32_t(const RE::TESFile*, const std::uint32_t*)>(probe, "Probe_Tested");
            const auto fixed = Of<std::uint32_t(const RE::TESFile*)>(probe, "Probe_Fixed");
            const auto local = Of<std::uint32_t(const RE::TESForm*)>(probe, "Probe_Local");
            const auto mask = Of<std::uint32_t(const RE::TESForm*)>(probe, "Probe_Mask");
            const auto text = Of<std::uint32_t(char*, std::size_t, const RE::TESForm*)>(probe, "Probe_Text");
            const auto kept = Of<std::uint32_t(char*, std::size_t, const RE::TESForm*)>(probe, "Probe_Kept");
            const auto back = Of<std::uint32_t(const char*, std::uint32_t)>(probe, "Probe_Back");
            const auto lightCut = Of<std::uint32_t(const char*, std::uint32_t)>(probe, "Probe_LightCut");
            const auto isActive = Of<bool(const char*)>(probe, "Probe_Active");
            const auto isActiveSlow = Of<bool(const char*)>(probe, "Probe_ActiveSlow");
            const auto counted = Of<std::uint32_t()>(probe, "Probe_Count");
            const IndexMapperNG::API* map = Of<const IndexMapperNG::API*()>(probe, "Probe_API")();
            // The same DLL a second time, with the export that says that it asks the map itself: its code has to be as it was, and the
            // map's answers right
            const HMODULE other = GetModuleHandleW(L"IndexMapperNGAware.dll");
            const auto alone = other ? Of<std::uint32_t(const RE::TESForm*)>(other, "Probe_Local") : nullptr;
            const auto* asked = other ? Of<const IndexMapperNG::API*()>(other, "Probe_API")() : nullptr;
            Tally tests{"another DLL: index and number joined right before a test"},
                calls{"another DLL: index and number joined right before a call"};
            Tally left{"a DLL that asks the map itself: its code is as it was"},
                answers{"a DLL that asks the map itself: the map's answers"};
            Tally searches{"another DLL: a record's plugin, searched for in the full list"},
                sames{"another DLL: whether two records are of one plugin"};
            Tally owns{"another DLL: a record is its plugin's"}, others{"another DLL: and not that of others in the index"},
                loops{"another DLL: the first that has it, in a loop"};
            Tally indexes{"another DLL: the plugin by index"}, positions{"another DLL: the plugin by its place in the list"};
            Tally ids{"another DLL: a record by plugin and number"}, joins{"another DLL: index and number joined"};
            Tally asks{"the API: FormID, owner and number"}, lists{"the API: a place for every plugin"},
                own{"the API: an index of its own for a plugin that a DLL asks one for"};
            Tally numbers{"another DLL: the number in the plugin, from a record"}, texts{"another DLL: plugin and number as text"};
            Tally cuts{"another DLL: a number is cut to three digits only for a light plugin"};
            Tally keeps{"another DLL: an ID kept, then written as plugin and number"}, backs{"another DLL: and read back"};
            Tally slows{"another DLL: a full plugin is active, the list given by a function"},
                actives{"another DLL: a full plugin is active"}, fixes{"another DLL: a number in its code"};
            std::map<std::uint32_t, std::pair<const RE::TESForm*, const RE::TESFile*>> last;  // of each index
            if (!moved.empty()) SKSE::log::info("verify another DLL: {} plugins counted, {} active", counted(), map->Count());
            std::uint32_t count = 0;
            for (std::size_t i = 0; i < moved.size(); ++i) {
                if (std::string_view(moved[i]->fileName).ends_with(".esp") && map->Count() < 255)
                    actives(isActive(moved[i]->fileName), moved[i]->fileName),
                        slows(isActiveSlow(moved[i]->fileName), moved[i]->fileName);  // such DLLs count in one byte
                const std::uint32_t right = Runtime(moved[i], 0xD62);  // 0 when the plugin has no such record
                cuts(lightCut(moved[i]->fileName, 0x123456) == (Engine::Full(moved[i]) ? 0x123456u : 0x456u), moved[i]->fileName);
                fixes(right ? fixed(moved[i]) == right : !RE::TESForm::LookupByID(fixed(moved[i])), moved[i]->fileName);
                const RE::TESFile* file = moved[i];
                lists(map->Place(file) < map->Count() && map->Plugin(map->Place(file)) == file, file->fileName);
                if (Shared::Lower(file->fileName) == "limit007.esp")  // probe.cpp
                    own(std::ranges::count_if(files, [&](const auto& other) { return other.second->compileIndex == file->compileIndex; }) ==
                            1,
                        file->fileName);
                if (const std::uint32_t made = Runtime(file, kMadeNumber); Shared::Lower(file->fileName) == "limit007.esp")
                    own((made & 0xFFFFFF) == kMadeNumber && map->Owner(made) == file && map->Number(made) == kMadeNumber,
                        "a record that a DLL makes in it");
                EachOwn(file, [&](std::uint32_t raw, bool) {
                    const std::uint32_t now = Runtime(file, raw);
                    const auto* form = RE::TESForm::LookupByID(now);
                    if (!form || ++count > 200000) return;
                    const auto what = [&] { return std::format("{} {:06X}, {:08X}", file->fileName, raw, now); };
                    owns(inMod(file, now), what());
                    for (const std::size_t k : {i + 1, i + 7, i + moved.size() / 2})
                        others(k % moved.size() == i || !inMod(moved[k % moved.size()], now), what());
                    if (count % 16 == 0) loops(first(moved.data(), static_cast<std::uint32_t>(moved.size()), form) == file, what());
                    indexes(byIndex(form) == file, what());
                    calls(met(file, &raw) == now, what());
                    tests(tested(file, &raw) == now, what());
                    if (alone && now >> 24 < 0xFE && form->GetFile(0) == file) left(alone(form) == (now & 0xFFFFFF), what());
                    if (asked)
                        answers(
                            asked->FormID(file->fileName, raw) == now && asked->Owner(now) == file && asked->Number(now) == raw, what());
                    if (now >> 24 < 0xFE) {
                        searches(search(form) == file, what());
                        auto& [before, whose] = last[now >> 24];
                        if (before) sames(same(before, form) == (whose == file), what());
                        before = form, whose = file;
                    }
                    numbers((form->GetFile(0) != file || local(form) == raw) && mask(form) == raw,
                        what());  // placed objects can have none, or another first
                    std::array<char, 300> line{};
                    text(line.data(), line.size(), form);
                    texts(std::format("{}|{:06X}", file->fileName, raw) == line.data(), std::format("{}: {}", what(), line.data()));
                    kept(line.data(), line.size(), form);
                    keeps(std::format("{}|{:x}", file->fileName, raw) == line.data(), std::format("{}: {}", what(), line.data()));
                    if ((now & 0xFFFFFF) == raw && count % 16 == 0) backs(back(file->fileName, raw) == now, what());
                    positions(position(now) == file, what());
                    if (count % 16 == 0) ids(formID(file->fileName, raw) == now, what());
                    joins(join(file, raw) == now, std::format("{}, not {:08X}", what(), join(file, raw)));
                    asks(map->FormID(file->fileName, raw) == now && map->Owner(now) == file && map->Number(now) == raw, what());
                });
            }
        }

        // How long a lookup takes: with the same code in a DLL that is changed and in one that is left alone, and in the map itself. For
        // records of plugins that share, in a random order
        void Speed(const std::vector<const RE::TESFile*>& moved) {
            const HMODULE changed = GetModuleHandleW(L"IndexMapperNGProbe.dll"), alone = GetModuleHandleW(L"IndexMapperNGAware.dll");
            if (!changed || !alone) return;
            struct One {
                const RE::TESFile* file;
                const RE::TESForm* form;
                std::uint32_t raw, now;
            };
            std::vector<One> all;
            for (const RE::TESFile* file : moved)
                EachOwn(file, [&](std::uint32_t raw, bool) {
                    const std::uint32_t now = Runtime(file, raw);
                    if (const RE::TESForm* form = RE::TESForm::LookupByID(now)) all.push_back({file, form, raw, now});
                });
            if (all.empty()) return;
            std::ranges::shuffle(all, std::minstd_rand(1));
            all.resize(std::min<std::size_t>(all.size(), 20000));
            const auto time = [&](const auto& call) {
                double best = 1e9;
                for (int round = 0; round < 7; ++round) {
                    static volatile std::uint64_t sink = 0;
                    std::uint64_t sum = 0;
                    const std::size_t times = std::max<std::size_t>(1, 200000 / all.size());
                    const auto begin = std::chrono::steady_clock::now();
                    for (std::size_t k = 0; k < times; ++k)
                        for (const One& one : all) sum += static_cast<std::uint64_t>(call(one));
                    best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin).count() /
                                              static_cast<double>(times * all.size()));
                    sink = sum;
                }
                return best;
            };
            const auto both = [&]<class T>(const char* what, const char* name, T*, const auto& call) {
                auto *with = Of<T>(changed, name), *without = Of<T>(alone, name);
                const double before = time([&](const One& one) { return call(without, one); }),
                             after = time([&](const One& one) { return call(with, one); });
                SKSE::log::info("speed, {}: {:.1f} ns as it was, {:.1f} ns changed", what, before, after);
            };
            SKSE::log::info("speed: {} records of {} plugins that share", all.size(), moved.size());
            both("is the record this plugin's", "Probe_InMod", static_cast<bool (*)(const RE::TESFile*, std::uint32_t)>(nullptr),
                [](auto* f, const One& one) { return f(one.file, one.now) ? 1 : 0; });
            both("the plugin of a record", "Probe_ByIndex", static_cast<const RE::TESFile* (*)(const RE::TESForm*)>(nullptr),
                [](auto* f, const One& one) { return reinterpret_cast<std::uintptr_t>(f(one.form)); });
            both("a FormID of plugin and number", "Probe_Join", static_cast<std::uint32_t (*)(const RE::TESFile*, std::uint32_t)>(nullptr),
                [](auto* f, const One& one) { return f(one.file, one.raw); });
            both("a record's number in its plugin", "Probe_Mask", static_cast<std::uint32_t (*)(const RE::TESForm*)>(nullptr),
                [](auto* f, const One& one) { return f(one.form); });
            SKSE::log::info(
                "speed, the map: whose record {:.1f} ns, FormID of a number {:.1f} ns, number of a FormID {:.1f} ns; the game's own "
                "lookup of a record by FormID {:.1f} ns",
                time([](const One& one) { return reinterpret_cast<std::uintptr_t>(Engine::Owner(one.now)); }),
                time([](const One& one) { return Engine::FormID(one.file, one.raw); }),
                time([](const One& one) { return Engine::Original(one.now); }),
                time([](const One& one) { return reinterpret_cast<std::uintptr_t>(RE::TESForm::LookupByID(one.now)); }));
        }

        // Whether a form list of a test plugin has exactly these records
        void Linked(Tally& tally, std::uint32_t number, std::uint32_t raw, const std::vector<RE::TESForm*>& expected) {
            const auto* list = Form<RE::BGSListForm>(number, raw);
            bool same = list && list->forms.size() == expected.size();
            for (std::uint32_t i = 0; same && i < expected.size(); ++i) same = expected[i] && list->forms[i] == expected[i];
            tally(same, Name(number));
        }
    }

    RE::TESFile* Active(std::string_view name) {
        auto& all = RE::TESDataHandler::GetSingleton()->files;
        const auto found =
            std::ranges::find_if(all, [&](const RE::TESFile* one) { return one && one->compileIndex != 0xFF && name == one->fileName; });
        return found == all.end() ? nullptr : *found;
    }

    // The plugins that make_plugins.py makes for "lands": big ones that all have the same record numbers, with add-ons and quests in .seq
    // files
    void Lands() {
        if (!Active("Land00.esp")) return;
        Tally values{"lands, values"}, lists{"lands, links of add-ons"}, quests{"lands, quests in a .seq file"};
        // The game's list of quests from .seq files has no Address Library id
        const auto* started = REL::Module::get().version() == REL::Version{1, 6, 1170, 0}
                                  ? reinterpret_cast<const RE::BSTHashMap<RE::FormID, bool>*>(REL::Module::get().base() + 0x1FD4E68)
                                  : nullptr;
        for (std::uint32_t land = 0; const RE::TESFile* one = Active(std::format("Land{:02}.esp", land)); ++land) {
            for (std::uint32_t raw = 0x801; raw < 0x7D31; ++raw) {
                const auto* thing = RE::TESForm::LookupByID<RE::TESObjectMISC>(Runtime(one, raw));
                const auto expected = static_cast<std::int32_t>(land * 100000 + raw + (raw >= 0x1000 && raw < 0x1200 ? 1000000000 : 0));
                values(thing && thing->value == expected,
                    std::format("{} {:06X}: {} for {}", one->fileName, raw, thing ? thing->value : -1, expected));
            }
            const auto* quest = RE::TESForm::LookupByID<RE::TESQuest>(Runtime(one, 0x800));
            if (started)
                quests(quest && started->contains(quest->GetFormID()),
                    std::format("{} {:08X} of {}", one->fileName, quest ? quest->GetFormID() : 0, started->size()));
            for (std::uint32_t add = 0; add < 2; ++add) {
                const RE::TESFile* more = Active(std::format("Land{:02}_Add{}.esp", land, add));
                const auto* list = more ? RE::TESForm::LookupByID<RE::BGSListForm>(Runtime(more, 0x800)) : nullptr;
                for (std::uint32_t i = 0; i < 0x100; ++i)
                    lists(
                        list && i < list->forms.size() && list->forms[i] == RE::TESForm::LookupByID(Runtime(one, 0x1000 + add * 0x100 + i)),
                        std::format("Land{:02}_Add{} {}", land, add, i));
            }
        }
    }

    // The plugins that make_plugins.py makes for "stories": links that the game makes with code of its own, see Engine's late calls
    void Stories() {
        if (!Active("Story00.esp")) return;
        Tally branches{"stories, quests of dialogue branches"}, packages{"stories, packages"},
            places{"stories, people taken out of a location"};
        for (std::uint32_t story = 0; const RE::TESFile* one = Active(std::format("Story{:02}.esp", story)); ++story) {
            const RE::TESFile* more = Active(std::format("Story{:02}_Add.esp", story));
            const auto* quest = RE::TESForm::LookupByID<RE::TESQuest>(Runtime(one, 0x800));
            const auto* topic = RE::TESForm::LookupByID<RE::TESTopic>(Runtime(one, 0x802));
            for (const RE::TESFile* from : {one, more}) {
                const auto* branch = from ? RE::TESForm::LookupByID<RE::BGSDialogueBranch>(Runtime(from, 0x801)) : nullptr;
                branches(branch && quest && topic && branch->quest == quest && branch->startingTopic == topic,
                    from ? from->fileName : "no add-on");
            }
            auto* person = RE::TESForm::LookupByID<RE::TESNPC>(Runtime(one, 0x804));
            int count = 0;
            if (person)
                for ([[maybe_unused]] auto* package : person->aiPackages.packages) ++count;
            packages(count == 1, std::format("{}: {}", one->fileName, count));
            const auto* place = RE::TESForm::LookupByID<RE::BGSLocation>(Runtime(one, 0x807));
            places(place && std::ranges::none_of(
                                place->uniqueNPCs, [&](const auto& npc) { return static_cast<const void*>(npc.actor) == person; }),
                std::format("{}: {} left", one->fileName, place ? place->uniqueNPCs.size() : 99));
        }
    }

    void Loaded(const std::vector<const RE::TESFile*>& moved) {
        std::map<std::string, RE::TESFile*> byName;
        for (RE::TESFile* file : RE::TESDataHandler::GetSingleton()->files)
            if (file && file->compileIndex != 0xFF) byName[file->fileName] = file;
        files.clear();
        for (std::uint32_t number = 0; number < kEnd; ++number)
            if (const auto found = byName.find(Name(number)); found != byName.end()) files[number] = found->second;
        Shared::Contents first;
        if (files.contains(0) && Shared::Read(std::filesystem::path(files[0]->path) / files[0]->fileName, first))
            vary = std::ranges::none_of(first.records, [](const auto& record) { return (record.formID & 0xFFFFFF) == 0x001D62; });
        // The updated ones: each has the plugin after it as master and changes its records, every 16th is light and has one record left
        const bool updated = updatedSet = std::ranges::contains(first.masters, "limit001.esp", Shared::Lower);
        sharing = moved;
        Lands();
        Stories();
        Records(moved);
        if (GetEnvironmentVariableW(L"IMNG_GRAPH", nullptr, 0) || std::filesystem::exists("Data/SKSE/Plugins/IndexMapperNG-graph.on"))
            Graph();
        Probe(moved);
        Speed(moved);

        Tally globals{"values"};
        Tally lists{"links between plugins"};
        Tally names{"plugins and records a DLL finds by name, or gets nothing"};
        auto* data = RE::TESDataHandler::GetSingleton();
        for (const auto& [number, file] : files) {
            for (const std::uint32_t raw : Raws(number))
                if (Kept(file, raw))
                    names(RE::TESForm::LookupByID(data->LookupFormID(raw, file->fileName)) == RE::TESForm::LookupByID(Runtime(file, raw)),
                        std::format("{} {:06X}", file->fileName, raw));
            names(data->LookupLoadedModByName(file->fileName) || data->LookupLoadedLightModByName(file->fileName), file->fileName);
            const bool next = File(number + 1) != nullptr;
            if (number >= kLight) {
                const std::uint32_t light = number - kLight;
                if (light % 4 == 3) continue;
                Global(globals, number, 0x800, static_cast<float>(light % 4 == 2 && next ? light + 50001 : light));
                std::vector<RE::TESForm*> expected{Form<RE::TESForm>(number, 0x800), Form<RE::TESForm>(number, 0x801)};
                if (light) expected.push_back(Form<RE::TESForm>(light % 4 ? number - 1 : number - 2, 0x800));
                Linked(lists, number, 0x802, expected);
                continue;
            }
            if (updated) {
                const auto compact = [](std::uint32_t one) { return one % 16 == 3; };
                const bool changed = number && !compact(number) && !compact(number - 1) && File(number - 1);
                Global(globals, number, 0x000D62, static_cast<float>(changed ? number + 4999 : number));
                if (compact(number)) continue;
                Global(globals, number, 0x001D62, static_cast<float>(number) + 1000);
                Global(globals, number, 0x0ABCDE, static_cast<float>(number) + 2000);
                if (number % 5 == 0) Global(globals, number, 0x2ABCDE, static_cast<float>(number) + 3000);
                if (changed) Global(globals, number, 0x00F123, static_cast<float>(number) + 5999);
                std::vector<RE::TESForm*> expected{Form<RE::TESForm>(number, 0x000D62), Form<RE::TESForm>(number, 0x001D62)};
                if (next && !compact(number + 1))
                    expected.insert(expected.end(), {Form<RE::TESForm>(number + 1, 0x000D62), Form<RE::TESForm>(number + 1, 0x001D62)});
                Linked(lists, number, 0x000D63, expected);
                continue;
            }
            Global(globals, number, Vary(number, 0x000D62), static_cast<float>(next ? number + 5001 : number));
            Global(globals, number, Vary(number, 0x001D62), static_cast<float>(number) + 1000);
            Global(globals, number, Vary(number, 0x0ABCDE), static_cast<float>(number) + 2000);
            if (next) Global(globals, number, Vary(number, 0x00F123), static_cast<float>(number) + 6001);
            std::vector<RE::TESForm*> expected{
                Form<RE::TESForm>(number, Vary(number, 0x000D62)), Form<RE::TESForm>(number, Vary(number, 0x001D62))};
            if (number)
                expected.insert(expected.end(),
                    {Form<RE::TESForm>(number - 1, Vary(number - 1, 0x000D62)), Form<RE::TESForm>(number - 1, Vary(number - 1, 0x001D62))});
            Linked(lists, number, Vary(number, 0x000D63), expected);
        }
        SKSE::log::info("verify: {} test plugins active", files.size());
        Forms("at the menu");

        // Loading threads work with copies of a file entry, whose flags come from the file on disk
        Tally copies{"FormIDs from a loading thread's copy of a plugin"};
        std::thread([&] {
            using Duplicate = RE::TESFile*(RE::TESFile*, std::uint32_t);
            static const REL::Relocation<Duplicate> duplicate{RELOCATION_ID(13923, 14018)};
            for (const auto& [number, file] : files | std::views::take(100)) {
                if (Raws(number).empty()) continue;
                const RE::TESFile* copy = duplicate(file, 0);
                copies(copy != file && Runtime(copy, Raws(number)[0]) == Runtime(file, Raws(number)[0]),
                    std::format("{}: {:08X} for {:08X}", file->fileName, Runtime(copy, Raws(number)[0]), Runtime(file, Raws(number)[0])));
            }
        }).join();

        // Every way of making a FormID of a file entry that was found in SKSE DLLs: the record, or none
        std::array<Tally, 6> made{Tally{"FormIDs a DLL makes: slot always added"}, Tally{"FormIDs a DLL makes: slot left out"},
            Tally{"FormIDs a DLL makes: slot added if light"}, Tally{"FormIDs a DLL makes: slot added if the index is FE"},
            Tally{"FormIDs a DLL makes: FE and slot if light"}, Tally{"FormIDs a DLL makes: slot always joined with OR"}};
        for (const RE::TESFile* file : moved) {
            const std::uint32_t index = std::uint32_t{file->compileIndex} << 24, slot = std::uint32_t{file->smallFileCompileIndex} << 12;
            EachOwn(file, [&](std::uint32_t raw, bool) {
                const std::uint32_t right = Runtime(file, raw);
                if (!Kept(file, raw)) return;
                const std::array<std::uint32_t, 6> ids{index + slot + raw, index | raw, index + (file->IsLight() ? slot : 0) + raw,
                    index + (file->compileIndex == 0xFE ? slot : 0) + raw,
                    file->IsLight() ? 0xFE000000 | slot | (raw & 0xFFF) : index | raw, index | slot | raw};
                for (std::size_t i = 0; i < ids.size(); ++i)
                    made[i](ids[i] == right || !RE::TESForm::LookupByID(ids[i]),
                        std::format("{} {:06X}: {:08X} for {:08X}", file->fileName, raw, ids[i], right));
            });
        }

        // The ways other DLLs ask, for plugins as usual (with those in a light slot) and for moved ones
        std::map<std::string, std::array<std::uint32_t, 3>> ways;
        for (const auto& [number, file] : files) {
            if (Raws(number).empty()) continue;
            auto& way = ways[std::ranges::contains(moved, file) ? "moved" : "others"];
            const std::uint32_t raw = Raws(number)[0];
            const std::uint32_t formID = Runtime(file, raw);
            ++way[0];
            way[1] += file->IsFormInMod(formID);
            way[2] += formID == (file->IsLight() ? 0xFE000000 | std::uint32_t{file->smallFileCompileIndex} << 12 | (raw & 0xFFF)
                                                 : std::uint32_t{file->compileIndex} << 24 | raw);
        }
        for (const auto& [kind, way] : ways)
            SKSE::log::info("verify ways, {}: of {} plugins {} say a record is theirs, {} are right for a FormID built by hand", kind,
                way[0], way[1], way[2]);
    }

    // ---- Script functions of other mods ----
    // They get records of plugins that share. What they write is checked, and what they find again after a load

    // Calls a function with the result of a script function
    class Then : public RE::BSScript::IStackCallbackFunctor {
    public:
        explicit Then(std::function<void(RE::BSScript::Variable&)> then) : then_(std::move(then)) {}
        void operator()(RE::BSScript::Variable result) override { then_(result); }
        void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

    private:
        std::function<void(RE::BSScript::Variable&)> then_;
    };
    template <class... Arguments>
    void Ask(const char* script, const char* function, std::function<void(RE::BSScript::Variable&)> then, Arguments... arguments) {
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> answer(new Then(std::move(then)));
        if (!RE::BSScript::Internal::VirtualMachine::GetSingleton()->DispatchStaticCall(
                script, function, RE::MakeFunctionArguments(std::move(arguments)...), answer))
            SKSE::log::info("verify mods: {}.{} cannot be called", script, function);
    }

    // As old scripts look for a mod: the names of all plugins from 0 to Game.GetModCount()
    void AskNames(std::int32_t at, std::int32_t count, std::shared_ptr<std::set<std::string>> names) {
        if (at >= count) {
            const bool there = File(100) == nullptr || names->contains("limit100.esp");
            SKSE::log::info("verify Game.GetModName for all {}: {} names, {}", count, names->size(),
                there && names->contains("skyrim.esm") ? "1 right, 0 wrong" : "0 right, 1 wrong");
            return;
        }
        Ask(
            "Game", "GetModName",
            [=](RE::BSScript::Variable& got) {
                if (got.IsString()) names->insert(Shared::Lower(std::string(got.GetString())));
                AskNames(at + 1, count, names);
            },
            std::int32_t{at});
    }
    void AskScripts() {
        Ask("Game", "GetModCount",
            [](RE::BSScript::Variable& got) { AskNames(0, got.IsInt() ? got.GetSInt() : 0, std::make_shared<std::set<std::string>>()); });
        for (const char* name :
            {"Skyrim.esm", "Limit000.esp", "Limit319.esp", "Light0000.esp", "Light0399.esp", "SkyUI_SE.esp", "Nothing.esp"})
            Ask(
                "Game", "GetModByName",
                [name](RE::BSScript::Variable& got) {
                    SKSE::log::info("verify Game.GetModByName {}: {}", name, got.IsInt() ? got.GetSInt() : -1);
                },
                RE::BSFixedString(name));
    }

    // A record that is used for these checks
    struct Sample {
        RE::TESForm* form;
        std::string plugin;
        std::uint32_t raw;
        bool Renumbered() const { return ((form->GetFormID() ^ raw) & (form->GetFormID() >> 24 == 0xFE ? 0xFFF : 0xFFFFFF)) != 0; }
    };
    std::vector<Sample> samples, armors, heads, actors;
    void Choose() {
        std::vector<const RE::TESFile*> from = sharing;
        if (from.empty())  // nothing shares: the same with some that could
            for (const RE::TESFile* file : RE::TESDataHandler::GetSingleton()->files)
                if (file && file->compileIndex != 0xFF && file->compileIndex > 5) from.push_back(file);
        for (const RE::TESFile* file : from) {
            int same = 0, other = 0;
            EachOwn(file, [&](std::uint32_t raw, bool placed) {
                auto* form = RE::TESForm::LookupByID(Runtime(file, raw));
                if (!form || form->GetFile(0) != file) return;
                if (form->Is(RE::FormType::ActorCharacter) && form->As<RE::TESObjectREFR>()->IsPersistent())
                    actors.push_back({form, file->fileName, raw});
                if (placed) return;
                const auto* armor = form->As<RE::TESObjectARMO>();
                if (armor && !armor->armorAddons.empty() && armor->armorAddons[0]) armors.push_back({form, file->fileName, raw});
                if (const auto* head = form->As<RE::BGSHeadPart>();
                    head && head->type != RE::BGSHeadPart::HeadPartType::kMisc && head->validRaces &&
                    head->validRaces->HasForm(RE::PlayerCharacter::GetSingleton()->GetRace()) &&
                    head->flags.any(RE::BGSHeadPart::Flag::kMale))
                    heads.push_back({form, file->fileName, raw});
                if (int& count = Kept(file, raw) ? same : other; count++ < 2 && samples.size() < 600)
                    samples.push_back({form, file->fileName, raw});
            });
        }
    }
    // RaceMenu keeps values by actor, armor and addon in its co-save, and reads back only the first armor of an actor. In its files it
    // names the parts of a face by plugin and number
    void Faces(bool first) {
        const auto values = std::shared_ptr<Tally>(
            new Tally{first ? "mods, RaceMenu: a value of an armor" : "mods, RaceMenu: a value of an armor, after a load"});
        const RE::BSFixedString node("IndexMapperNGTest");
        const std::size_t count = std::min<std::size_t>({armors.size(), actors.size(), 300});
        SKSE::log::info(
            "verify mods, RaceMenu: {} armors, {} actors, {} face parts to choose from", armors.size(), actors.size(), heads.size());
        for (std::size_t i = 0; i < count; ++i) {
            const Sample one = armors[i * armors.size() / count];
            const Sample& whose = actors[i * actors.size() / count];  // it may be gone since: those not kept in memory go with their cell
            auto* actor = RE::TESForm::LookupByID<RE::TESObjectREFR>(
                Runtime(RE::TESDataHandler::GetSingleton()->LookupModByName(whose.plugin), whose.raw));
            if (!actor || actor->IsDeleted()) continue;
            auto* armor = one.form->As<RE::TESObjectARMO>();
            auto* addon = armor->armorAddons[0];
            const float value = static_cast<float>(i) + 0.5F;
            const auto check = [=](RE::BSScript::Variable& got) {
                (*values)(got.IsFloat() && got.GetFloat() == value,
                    std::format("{} {:06X}: {}", one.plugin, one.raw, got.IsFloat() ? got.GetFloat() : -1));
            };
            const auto ask = [=] {
                Ask("NiOverride", "GetOverrideFloat", check, actor, false, armor, addon, node, std::int32_t{1}, std::int32_t{-1});
            };
            if (first)
                Ask(
                    "NiOverride", "AddOverrideFloat", [=](RE::BSScript::Variable&) { ask(); }, actor, false, armor, addon, node,
                    std::int32_t{1}, std::int32_t{-1}, value, true);
            else ask();
        }
        if (heads.empty()) return;
        if (first) {
            std::ranges::sort(
                heads, {}, [](const Sample& one) { return std::pair(one.plugin, one.raw); });  // the same with and without sharing
            // One with another number when there is one
            const auto other =
                std::ranges::find_if(heads, [](const Sample& one) { return one.plugin.ends_with(".esl") && one.Renumbered(); });
            if (other != heads.end()) std::iter_swap(heads.begin(), other);
            RE::PlayerCharacter::GetSingleton()->GetActorBase()->ChangeHeadPart(heads.front().form->As<RE::BGSHeadPart>());
            Ask(
                "CharGen", "SaveCharacterPreset", [](RE::BSScript::Variable&) {},
                static_cast<RE::Actor*>(RE::PlayerCharacter::GetSingleton()), RE::BSFixedString("IndexMapperNGTest"));
            return;
        }
        std::ifstream in("Data/SKSE/Plugins/CharGen/Presets/IndexMapperNGTest.jslot");
        const std::string text(std::istreambuf_iterator<char>(in), {});
        std::string parts;
        for (std::size_t at = text.find("formIdentifier"); at != std::string::npos; at = text.find("formIdentifier", at + 1))
            parts += text.substr(at + 14, text.find('\n', at) - at - 14) + " ";
        const Sample& one = heads.front();
        Tally named{"mods, RaceMenu: a face part's plugin and number in its file"};
        const auto low = [&](std::uint32_t number) { return Shared::Lower(std::format("{}|{:06x}\"", one.plugin, number)); };
        named(Shared::Lower(parts).contains(low(one.raw)) ||
                  (one.form->GetFormID() >> 24 == 0xFE && Shared::Lower(parts).contains(low(one.form->GetFormID() & 0xFFFFFF))),
            std::format("{} {:06X}, {:08X}, in {} bytes: {}", one.plugin, one.raw, one.form->GetFormID(), text.size(), parts));
        // Read back, with a number as RaceMenu writes it for a light plugin: its slot is in front
        const auto* mine = one.form->As<RE::BGSHeadPart>();
        const auto other = std::ranges::find_if(
            heads, [&](const Sample& head) { return head.form != one.form && head.form->As<RE::BGSHeadPart>()->type == mine->type; });
        const std::size_t at = Shared::Lower(text).find(Shared::Lower(std::format("{}|", one.plugin)));
        if (other != heads.end() && at != std::string::npos) {
            std::string changed = text;
            if (one.raw <= 0xFFF && one.plugin.ends_with(".esl") && one.form->GetFormID() >> 24 != 0xFE)
                changed.replace(at + one.plugin.size() + 1, 3, "0AB");
            std::ofstream("Data/SKSE/Plugins/CharGen/Presets/IndexMapperNGTest2.jslot") << changed;
            RE::PlayerCharacter::GetSingleton()->GetActorBase()->ChangeHeadPart(other->form->As<RE::BGSHeadPart>());
            Ask(
                "CharGen", "LoadCharacterPresetEx",
                [one, mine](RE::BSScript::Variable& got) {
                    auto* base = RE::PlayerCharacter::GetSingleton()->GetActorBase();
                    const std::span parts(base->headParts, static_cast<std::size_t>(base->numHeadParts));
                    Tally read{"mods, RaceMenu: a face part of its file"};
                    read(got.IsBool() && got.GetBool() && std::ranges::contains(parts, mine),
                        std::format("{} {:06X}, loaded: {}", one.plugin, one.raw, got.IsBool() && got.GetBool()));
                },
                static_cast<RE::Actor*>(RE::PlayerCharacter::GetSingleton()), RE::BSFixedString("IndexMapperNGTest2"),
                static_cast<RE::BGSColorForm*>(nullptr), std::int32_t{-1});
        }
        SKSE::log::info(
            "verify mods, RaceMenu: the face part {} {:06X} is {:08X}; in the file: {}", one.plugin, one.raw, one.form->GetFormID(), parts);
    }

    // MCM Helper: global variables that its settings name decide which options a page has. The log gets a check sum of the options with 0
    // and with 1. It has to be the same as in a run where nothing shares
    struct Page {
        const char *mod, *plugin;
        std::uint32_t raw;
        const char* page;
    };
    constexpr std::array kPages{Page{"TrueHUD", "TrueHUD.esl", 0x802, "$TrueHUD_ActorInfoBars"},
        Page{"TrueHUD", "TrueHUD.esl", 0x802, "$TrueHUD_BossBars"}, Page{"TrueHUD", "TrueHUD.esl", 0x802, "$TrueHUD_PlayerWidget"},
        Page{"TrueDirectionalMovement", "TrueDirectionalMovement.esp", 0x810, "$TrueDirectionalMovement_HUDPage"},
        Page{"TrueDirectionalMovement", "TrueDirectionalMovement.esp", 0x811, "$TrueDirectionalMovement_HeadtrackingPage"},
        Page{"TrueDirectionalMovement", "TrueDirectionalMovement.esp", 0x812, "$TrueDirectionalMovement_MiscPage"},
        Page{"TrueDirectionalMovement", "TrueDirectionalMovement.esp", 0x813, "$TrueDirectionalMovement_LeaningPage"},
        Page{"Precision", "Precision.esp", 0x801, "$Precision_Misc_Page"},
        Page{"ImmersiveHunting", "ImmersiveHunting.esp", 0xD7D, "$_ih_PageConfig"}};
    using Script = RE::BSTSmartPointer<RE::BSScript::Object>;

    void Call(Script script, const char* function, std::function<void(RE::BSScript::Variable&)> then,
        RE::BSScript::IFunctionArguments* arguments) {
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> answer(new Then([then = std::move(then)](RE::BSScript::Variable& got) {
            SKSE::GetTaskInterface()->AddTask([then, got]() mutable { then(got); });
        }));
        if (!RE::BSScript::Internal::VirtualMachine::GetSingleton()->DispatchMethodCall(script, function, arguments, answer))
            SKSE::log::info("verify mcm: {} cannot be called", function);
    }
    void Menus(std::size_t i, int value, int before) {
        if (i == kPages.size()) {
            SKSE::log::info("verify mcm: done");
            return;
        }
        const Page& page = kPages[i];
        const auto next = [=] { Menus(i + 1, 0, 0); };
        auto* global = RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESGlobal>(page.raw, page.plugin);
        Script script;
        if (global) {
            const std::uint32_t formID = global->GetFormID();
            auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
            const RE::TESFile* file = Engine::Owner(formID);
            if (!file) file = global->GetFile(0);
            RE::BSSpinLockGuard lock(vm->attachedScriptsLock);
            for (const auto* quest : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::TESQuest>()) {
                const RE::TESFile* own = Engine::Owner(quest->GetFormID());
                if ((own ? own : quest->GetFile(0)) != file) continue;
                const auto found = vm->attachedScripts.find(vm->GetObjectHandlePolicy()->GetHandleForObject(quest->GetFormType(), quest));
                if (found == vm->attachedScripts.end()) continue;
                for (const auto& one : found->second)
                    for (const auto* type = one->GetTypeInfo(); type; type = type->GetParent())
                        if (_stricmp(type->GetName(), "MCM_ConfigBase") == 0) script = Script(one.get());
            }
        }
        if (!script) {
            SKSE::log::info("verify mcm: {} {:X}: record {}, no menu script", page.plugin, page.raw, global != nullptr);
            return next();
        }
        const float was = global->value;
        global->value = static_cast<float>(value);
        // Opens the page, and then lets the script make its options once more. SkyUI sends them to the menu after the first time and
        // forgets them
        Call(
            script, "OpenConfig",
            [=](RE::BSScript::Variable&) {
                Call(
                    script, "SetPage",
                    [=](RE::BSScript::Variable&) {
                        const auto set = [&](const char* name, std::int32_t to) {
                            if (auto* variable = script->GetVariable(name)) variable->SetSInt(to);
                        };
                        set("_state", 1);
                        set("_cursorPosition", 0);
                        Call(
                            script, "OnPageReset",
                            [=](RE::BSScript::Variable&) {
                                std::int32_t off = 0;  // of what kind each option is, and whether it is hidden or off
                                if (const auto* flags = script->GetVariable("_optionFlagsBuf"); flags && flags->IsArray())
                                    if (const auto list = flags->GetArray())
                                        for (std::uint32_t k = 0; k < list->size(); ++k)
                                            off = static_cast<std::int32_t>(
                                                static_cast<std::uint32_t>(off) * 31 + static_cast<std::uint32_t>((*list)[k].GetSInt()));
                                if (auto* state = script->GetVariable("_state")) state->SetSInt(0);
                                global->value = was;
                                if (!value) return Menus(i, 1, off);
                                SKSE::log::info("verify mcm: {} {:X}, page {}: sum of its options: {:08X} with 0, {:08X} with 1",
                                    page.plugin, page.raw, page.page, static_cast<std::uint32_t>(before), static_cast<std::uint32_t>(off));
                                next();
                            },
                            RE::MakeFunctionArguments(RE::BSFixedString(page.page)));
                    },
                    RE::MakeFunctionArguments(RE::BSFixedString(page.page), std::int32_t{0}));
            },
            RE::MakeFunctionArguments());
    }

    // SKSE's Actor.EquipItemById takes the id that SkyUI has for an item: a check sum of the record's number and the item's name. Scripts make
    // it of the number in the plugin file, as SKSE does, or like iEquip of the one the record has now. Both have to equip the item
    void AskPlayer(const char* function, std::function<void(RE::BSScript::Variable&)> then, auto... arguments) {
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        const auto handle = vm->GetObjectHandlePolicy()->GetHandleForObject(
            std::to_underlying(RE::FormType::ActorCharacter), RE::PlayerCharacter::GetSingleton());
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> answer(new Then(std::move(then)));
        if (!vm->DispatchMethodCall(handle, "Actor", function, RE::MakeFunctionArguments(std::move(arguments)...), answer))
            SKSE::log::info("verify mods: Actor.{} cannot be called", function);
    }
    std::uint32_t ItemID(std::uint32_t number, std::string_view name) {
        std::uint32_t sum = ~number;
        for (const char one : name) {
            sum ^= static_cast<std::uint8_t>(one);
            for (int bit = 0; bit < 8; ++bit) sum = sum >> 1 ^ (sum & 1 ? 0xEDB88320 : 0);
        }
        return ~sum;
    }
    void EquipNext(std::shared_ptr<std::array<Tally, 2>> tallies, std::size_t at, int done) {
        while (at < armors.size() && (!armors[at].Renumbered() || !*armors[at].form->GetName())) ++at;
        if (at == armors.size() || done == 6) return;
        auto* armor = armors[at].form->As<RE::TESObjectARMO>();
        auto* player = RE::PlayerCharacter::GetSingleton();
        player->AddObjectToContainer(armor, nullptr, 1, nullptr);
        const std::uint32_t mask = armor->GetFormID() >> 24 == 0xFE ? 0xFFF : 0xFFFFFF;
        const std::uint32_t number = done % 2 ? armors[at].raw & mask : armor->GetFormID() & mask;
        AskPlayer(
            "EquipItemById",
            [=](RE::BSScript::Variable&) {
                Ask(
                    "Utility", "Wait",
                    [=](RE::BSScript::Variable&) {
                        (*tallies)[done % 2](player->GetWornArmor(armor->GetFormID()) == armor,
                            std::format("{} {:06X}, {:08X}, {}", armors[at].plugin, armors[at].raw, armor->GetFormID(), armor->GetName()));
                        player->RemoveItem(armor, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
                        EquipNext(tallies, at + 1, done + 1);
                    },
                    0.5F);
            },
            static_cast<RE::TESForm*>(armor), static_cast<std::int32_t>(ItemID(number, armor->GetName())), std::int32_t{0}, false, false);
    }

    void Mods() {
        if (!GetModuleHandleW(L"JContainers64.dll") && !GetModuleHandleW(L"JContainersNG.dll")) return;  // without the mods
        if (GetModuleHandleW(L"MCMHelper.dll")) Menus(0, 0, 0);
        static int loads = 0;
        const bool first = ++loads == 1;
        if (first) Choose();
        if (GetModuleHandleW(L"skee64.dll")) Faces(first);
        if (first)
            EquipNext(std::shared_ptr<std::array<Tally, 2>>(new std::array<Tally, 2>{Tally{"mods, SKSE: an item by an id of the number of now"},
                          Tally{"mods, SKSE: an item by an id of the number in the file"}}),
                0, 0);
        const auto tally = [](const char* what) { return std::shared_ptr<Tally>(new Tally{what}); };
        const auto path = std::filesystem::path("Data/SKSE/Plugins/StorageUtilData/IndexMapperNGTest.json");
        const auto texts = tally(first ? "mods, JContainers: a record as text" : "mods, JContainers: a record as text, after a load");
        const auto forms = tally("mods, JContainers: and the record of that text");
        const auto names = tally("mods, Papyrus Extender: a record's plugin");
        const auto stored =
            tally(first ? "mods, StorageUtil: a value of a record" : "mods, StorageUtil: a value of a record, after a load");
        const auto json = tally(first ? "mods, JsonUtil: a record in a file" : "mods, JsonUtil: a record in a file, read again");
        const auto moved = std::ranges::count_if(samples, &Sample::Renumbered);
        SKSE::log::info("verify mods: {} records, {} of them with another number", samples.size(), moved);
        const auto set = std::make_shared<std::atomic<std::int64_t>>(0);
        std::error_code none;
        if (first) std::filesystem::remove(path, none);  // from an earlier start
        if (!first) {  // the file as it was written: a line has plugin and number
            std::ifstream in(path);
            const std::string text = Shared::Lower(std::string(std::istreambuf_iterator<char>(in), {}));
            Tally written{"mods, JsonUtil: plugin and number in its file"};
            for (const Sample& one : samples)
                written(text.contains(Shared::Lower(std::format("{}|{}", one.raw, one.plugin))) ||
                            text.contains(Shared::Lower(std::format("{:x}|{}", one.raw, one.plugin))),
                    std::format("{} {:06X} in {} bytes: {}", one.plugin, one.raw, text.size(), text.substr(0, 120)));
        }
        for (std::int32_t i = 0; i < std::ssize(samples); ++i) {
            const Sample one = samples[i];
            const RE::BSFixedString key(std::format("k{}", i));
            const auto what = [one](const std::string& got) {
                return std::format("{} {:06X}, {:08X}: {}", one.plugin, one.raw, one.form->GetFormID(), got);
            };
            Ask(
                "JString", "encodeFormToString",
                [=](RE::BSScript::Variable& got) {
                    const std::string text(got.IsString() ? got.GetString() : "no text");
                    (*texts)(Shared::Lower(text) == Shared::Lower(std::format("__formData|{}|0x{:x}", one.plugin, one.raw)), what(text));
                    if (first)
                        Ask(
                            "JString", "decodeFormStringToForm",
                            [=](RE::BSScript::Variable& back) {
                                const auto* form = back.Unpack<RE::TESForm*>();
                                (*forms)(form == one.form, what(form ? std::format("{:08X}", form->GetFormID()) : "none"));
                            },
                            RE::BSFixedString(text));
                },
                one.form);
            if (first) {
                Ask(
                    "PO3_SKSEFunctions", "GetFormModName",
                    [=](RE::BSScript::Variable& got) {
                        (*names)(got.IsString() && Shared::Lower(std::string(got.GetString())) == Shared::Lower(one.plugin),
                            what(got.IsString() ? std::string(got.GetString()) : "no text"));
                    },
                    one.form, false);
                Ask(
                    "StorageUtil", "SetIntValue",
                    [=](RE::BSScript::Variable& got) { (*stored)(got.IsInt() && got.GetSInt() == i + 7, what("not set")); }, one.form,
                    RE::BSFixedString("IndexMapperNGTest"), i + 7);
                Ask(
                    "JsonUtil", "SetFormValue",
                    [=](RE::BSScript::Variable& got) {
                        (*json)(got.Unpack<RE::TESForm*>() == one.form, what("not set"));
                        if (++*set == std::ssize(samples))  // written when all are in it
                            Ask(
                                "JsonUtil", "Unload", [](RE::BSScript::Variable&) {}, RE::BSFixedString("IndexMapperNGTest"), true, false);
                    },
                    RE::BSFixedString("IndexMapperNGTest"), key, one.form);
            } else {
                Ask(
                    "StorageUtil", "GetIntValue",
                    [=](RE::BSScript::Variable& got) {
                        (*stored)(got.IsInt() && got.GetSInt() == i + 7, what(std::format("{}", got.IsInt() ? got.GetSInt() : -1)));
                    },
                    one.form, RE::BSFixedString("IndexMapperNGTest"), std::int32_t{0});
                Ask(
                    "JsonUtil", "GetFormValue",
                    [=](RE::BSScript::Variable& got) {
                        const auto* form = got.Unpack<RE::TESForm*>();
                        (*json)(form == one.form, what(form ? std::format("{:08X}", form->GetFormID()) : "none"));
                    },
                    RE::BSFixedString("IndexMapperNGTest"), key, static_cast<RE::TESForm*>(nullptr));
            }
        }
        // Immersive Equipment Displays knows an item by the name of the plugin that made it, and keeps the record
        const auto items =
            tally(first ? "mods, Immersive Equipment Displays: an item made" : "mods, Immersive Equipment Displays: an item after a load");
        int count = 0;
        auto* player = static_cast<RE::Actor*>(RE::PlayerCharacter::GetSingleton());
        for (const Sample& one : samples) {
            if ((!one.form->Is(RE::FormType::Armor) && !one.form->Is(RE::FormType::Weapon) && !one.form->Is(RE::FormType::Misc)) ||
                ++count > 12)
                continue;
            const RE::BSFixedString plugin(one.plugin), name(std::format("item{}", count));
            const auto what = std::format("{} {:06X}", one.plugin, one.raw);
            if (first)
                Ask(
                    "IED", "CreateItemActor", [=](RE::BSScript::Variable& got) { (*items)(got.IsBool() && got.GetBool(), what); }, player,
                    plugin, name, false, one.form, false, RE::BSFixedString("NPC Spine2 [Spn2]"));
            else
                Ask(
                    "IED", "ItemExistsActor", [=](RE::BSScript::Variable& got) { (*items)(got.IsBool() && got.GetBool(), what); }, player,
                    plugin, name);
        }
    }

    void Trees() {
        static std::atomic<std::uint32_t> count = 0;
        if (const std::uint32_t now = ++count; now == 1 || now % 5000 == 0)
            SKSE::log::info("verify: {} updates of distant tree blocks", now);
    }

    // Writes which DLL opens the skill menu. That menu stops scripts and saving, and in a test nobody is there to close it
    REL::Relocation<void(RE::UIMessageQueue*, const RE::BSFixedString&, RE::UI_MESSAGE_TYPE, RE::IUIMessageData*)> addMessage;
    void AddMessage(RE::UIMessageQueue* queue, const RE::BSFixedString& menu, RE::UI_MESSAGE_TYPE type, RE::IUIMessageData* data) {
        if (menu == "StatsMenu" && type == RE::UI_MESSAGE_TYPE::kShow) {
            void* frames[24]{};
            std::string text;
            for (const auto frame : std::span(frames, RtlCaptureStackBackTrace(1, 24, frames, nullptr))) {
                HMODULE module = nullptr;
                wchar_t path[MAX_PATH]{};
                GetModuleHandleExW(6, static_cast<LPCWSTR>(frame), &module);  // from an address, without a reference
                GetModuleFileNameW(module, path, MAX_PATH);
                text += std::format(" < {}+{:X}", std::filesystem::path(path).filename().string(),
                    reinterpret_cast<std::uintptr_t>(frame) - reinterpret_cast<std::uintptr_t>(module));
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            SKSE::log::info("verify: the skill menu is opened at level {} with {} perk points by{}", player->GetLevel(),
                player->GetGameStatsData().perkCount, text);
        }
        addMessage(queue, menu, type, data);
    }
    void HookMessages() {
        const REL::Relocation<std::uintptr_t> at{RELOCATION_ID(13530, 13631)};
        std::array<std::uint8_t, 14> before{0x40, 0x56, 0x57, 0x41, 0x56, 0xFF, 0x25};  // its first five bytes, then a jump to the rest
        auto& trampoline = SKSE::GetTrampoline();
        std::uintptr_t rest = at.address() + 5;
        if (*reinterpret_cast<std::uint8_t*>(at.address()) == 0xE9) {
            addMessage = trampoline.write_branch<5>(at.address(), AddMessage);
            return;
        }
        if (std::memcmp(reinterpret_cast<void*>(at.address()), before.data(), 5) != 0) return;
        auto* code = static_cast<std::uint8_t*>(trampoline.allocate(19));
        std::memcpy(code, before.data(), 11);
        std::memcpy(code + 11, &rest, 8);
        addMessage = reinterpret_cast<std::uintptr_t>(code);
        trampoline.write_branch<5>(at.address(), AddMessage);
    }

    // Writes every minute how long the frames took and how much memory is in use
    struct Frames {
        static void Advance(RE::HUDMenu* menu, float interval, std::uint32_t now) {
            next(menu, interval, now);
            using Clock = std::chrono::steady_clock;
            static Clock::time_point last = Clock::now(), begin = last;
            static std::vector<float> all;
            static int minute = 0;
            const auto here = Clock::now();
            const float took = std::chrono::duration<float, std::milli>(here - std::exchange(last, here)).count();
            if (took < 1000) all.push_back(took);  // longer: a load
            if (here - begin < std::chrono::minutes(1) || all.empty()) return;
            begin = here;
            std::ranges::sort(all);
            PROCESS_MEMORY_COUNTERS_EX memory{};
            K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
            SKSE::log::info(
                "verify frames: minute {}, {} frames, middle {:.2f} ms, 99 of 100 under {:.2f} ms, longest {:.0f} ms; {} MB in use",
                ++minute, all.size(), all[all.size() / 2], all[all.size() * 99 / 100], all.back(), memory.PrivateUsage >> 20);
            all.clear();
        }
        static inline REL::Relocation<decltype(Advance)> next;
    };

    // The game can crash while a console command runs: the condition IsInCombat writes its result to the console then, also when there is
    // no actor, and asks that for its name. The tests travel by console commands, so this answers for no actor
    static const char* NameOf(RE::TESObjectREFR* ref) { return ref ? ref->GetDisplayFullName() : ""; }
    static void GuardNames() {
        const std::uintptr_t condition = REL::RelocationID(21124, 21576).address(), name = REL::RelocationID(19354, 19781).address();
        int calls = 0;
        for (std::uintptr_t at = condition; at < condition + 0xCE - 5; ++at) {
            std::int32_t distance = 0;
            std::memcpy(&distance, reinterpret_cast<const void*>(at + 1), sizeof(distance));
            if (*reinterpret_cast<const std::uint8_t*>(at) == 0xE8 && at + 5 + distance == name)
                SKSE::GetTrampoline().write_call<5>(at, NameOf), ++calls;
        }
        SKSE::log::info("verify: {} calls for a name guarded", calls);
    }

    // Writes the first crashes in the game's code to the log: registers and callers, with the records that they point to. Crash Logger can
    // miss one
    static LONG CALLBACK Crash(EXCEPTION_POINTERS* pointers) {
        static std::atomic<int> count;
        static const auto game = REL::Module::get().base();
        auto context = *pointers->ContextRecord;
        if (pointers->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || context.Rip - game > 0x4000000 || count++ > 4)
            return EXCEPTION_CONTINUE_SEARCH;
        const auto shown = [](std::uint64_t value) {
            std::uint8_t form[0x1B]{};
            SIZE_T read = 0;
            if (value < 0x10000 || !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(value), form, sizeof form, &read))
                return std::format("{:X}", value);
            return std::format("{:X}({:08X} type {:X})", value, *reinterpret_cast<std::uint32_t*>(form + 0x14), form[0x1A]);
        };
        SKSE::log::info("crash: address {:X}, rax {} rcx {} rdx {} r8 {} r9 {}", pointers->ExceptionRecord->ExceptionInformation[1],
            shown(context.Rax), shown(context.Rcx), shown(context.Rdx), shown(context.R8), shown(context.R9));
        for (int i = 0; i < 40 && context.Rip; ++i) {
            HMODULE module = nullptr;
            wchar_t path[MAX_PATH]{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(context.Rip), &module);
            if (module) GetModuleFileNameW(module, path, MAX_PATH);
            SKSE::log::info("crash {}: {}+{:X} rbx {} rsi {} rdi {} rbp {} r12 {} r13 {} r14 {} r15 {}", i,
                std::filesystem::path(path).filename().string(), context.Rip - reinterpret_cast<std::uint64_t>(module), shown(context.Rbx),
                shown(context.Rsi), shown(context.Rdi), shown(context.Rbp), shown(context.R12), shown(context.R13), shown(context.R14),
                shown(context.R15));
            std::uint64_t base = 0, frame = 0;
            void* data = nullptr;
            if (const auto entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &data, &frame, nullptr);
            } else {  // code made at run time: a hook's jump
                SIZE_T read = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(context.Rsp), &context.Rip, 8, &read)) break;
                context.Rsp += 8;
            }
        }
        spdlog::default_logger()->flush();
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void Heard(SKSE::MessagingInterface::Message* message, bool alone) {
        if (alone && message->type == SKSE::MessagingInterface::kDataLoaded) Loaded({});
        if (message->type == SKSE::MessagingInterface::kDataLoaded) {
            HookMessages();
            RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESCellFullyLoadedEvent>(&cells);
        }
        if (message->type == SKSE::MessagingInterface::kSaveGame) Saving();
        if (message->type == SKSE::MessagingInterface::kPostLoadGame) {
            AfterLoad();
            KeptLoaded();
            AskScripts();
            Mods();
        }
    }

    void Listen() {
        AddVectoredExceptionHandler(1, Crash);
        GuardNames();
        Frames::next = REL::Relocation<std::uintptr_t>{RE::VTABLE_HUDMenu[0]}.write_vfunc(5, Frames::Advance);
        auto* serialization = SKSE::GetSerializationInterface();
        serialization->SetSaveCallback(WriteCoSave);
        serialization->SetLoadCallback(ReadCoSave);
    }
}
