// Changes the code of other SKSE plugins in memory, so that they ask the map about plugins that share an index.
//
// Many SKSE plugins work with plugin indexes themselves, without calling the game: they compare the first byte of a FormID with
// TESFile::compileIndex, or put an index and a record's number together. That is wrong for a plugin that shares its index.
//
// What happens, in the order of the start of the game:
//   Reserve    takes addresses near every DLL, while they are still free. A jump reaches no further than 2 GB.
//   LookAhead  lets Dlls.cpp look for such places in the code of every SKSE plugin, on other threads while the game goes on starting.
//   Prepare    has the result of that. When a DLL uses an index in a way that nobody understands, it says so, and nothing is changed.
//   Install    changes the places that were found.
//   Release    gives back the addresses that were not needed.
//
// How a place is changed: its instructions are replaced by a jump to new code near the DLL. That code saves all registers and flags,
// calls a handler, puts everything back and goes on where the handler says. A handler is a C++ function here: it sees the registers as
// the instruction has them, and does what the instruction did, but with the map's answer when the index is a shared one. Which handler
// a place gets depends on how the DLL uses the index there (Dlls::Use): see Install at the end of this file.
//
// Some DLLs need more than these handlers can do. The patches for single mods are in ModPatches.cpp.
#include "Redirect.h"

#include "API.h"
#include "Dlls.h"
#include "Engine.h"
#include "Map.h"
#include "ModPatches.h"

#include <charconv>
#include <chrono>
#include <future>
#include <deque>
#include <execution>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

#include <windows.h>

#include <psapi.h>


namespace Redirect {
    namespace {
        // A loaded SKSE plugin, or SKSE itself
        struct Module {
            std::uint8_t* base;
            std::string name;  // of the file
            std::vector<Dlls::Site> sites{};
            std::size_t size = 0;
            const ModPatch* patch = nullptr;       // the patch for it in ModPatches.cpp, also when that does not fit
            std::vector<std::uint32_t> places{};  // where the patch's places are in it. Empty: it does not fit
            SKSE::Trampoline* beside = nullptr;  // room for new code that a jump from this module reaches
        };
        std::vector<Module> modules;
        std::deque<Hook> hooks;                // a deque: the new code has the addresses of these
        std::deque<SKSE::Trampoline> memory;  // what Module::beside points to

        // Some instructions need a value that was only there at an earlier instruction of the same function. This keeps it, for each call
        // of the function that has not ended: a function can call itself. A call is told apart by its stack pointer
        template <class T>
        struct PerCall {
            std::unordered_map<const void*, std::vector<std::pair<const void*, T>>> all;  // by Hook::key: stack pointer and value
            void Set(const void* key, const void* stack, T value) {
                auto& calls = all[key];
                std::erase_if(calls, [&](const auto& call) { return call.first <= stack; });  // calls that are deeper have ended
                calls.emplace_back(stack, value);
            }
            T Get(const void* key, const void* stack) {
                const auto& calls = all[key];
                const auto same = std::ranges::find(calls, stack, &std::pair<const void*, T>::first);
                if (same != calls.end()) return same->second;
                // The value of another call would be a wrong one, so there is none
                static std::once_flag once;
                std::call_once(once, [&] {
                    SKSE::log::error("Nothing is remembered for the use at {:X}: what it asks for is not found",
                        static_cast<const Dlls::Site*>(key)->at);
                });
                return T{};
            }
            // The same, but the value is used up. Without one there is nothing to report
            T Take(const void* key, const void* stack) {
                auto& calls = all[key];
                const auto same = std::ranges::find(calls, stack, &std::pair<const void*, T>::first);
                if (same == calls.end()) return T{};
                const T value = same->second;
                calls.erase(same);
                return value;
            }
        };
        thread_local PerCall<std::uint32_t> rememberedFormID;       // RememberFormID; RememberPair keeps its answer here too
        thread_local PerCall<const RE::TESFile*> rememberedPlugin;  // RememberPlugin
        thread_local std::uint32_t handedFormID = 0;                // HandOver
        // PluginByPosition gives a DLL a list with this one plugin in it
        thread_local const void* onlyPlugin = nullptr;

        // ---- Reading the values that Dlls.cpp found ----

        // Where a value is while the instruction runs. pushed: how many bytes the new code's caller has put on the stack since
        std::uint8_t* Address(Registers& at, const Dlls::Place& place, std::ptrdiff_t pushed) {
            auto* where = place.kind == Dlls::Place::kRegister ? reinterpret_cast<std::uint8_t*>(&at.reg[place.reg])
                                                               : reinterpret_cast<std::uint8_t*>(at.stack) + pushed + place.offset;
            return place.form ? *reinterpret_cast<std::uint8_t**>(where) + place.inner : where;
        }
        // The FormID there. 0 when the code has no form: it may only test for that later
        std::uint32_t Read(Registers& at, const Dlls::Place& place, std::ptrdiff_t pushed = 0) {
            if (place.form && *reinterpret_cast<const std::uint64_t*>(Address(at, {place.kind, place.reg, place.offset}, pushed)) < 0x10000)
                return 0;
            return *reinterpret_cast<const std::uint32_t*>(Address(at, place, pushed));
        }
        // The FormID that a use is about: it is there now, or was at an earlier instruction
        std::uint32_t FormID(Registers& at, const Hook& hook, std::ptrdiff_t pushed = 0) {
            const Dlls::Site& site = hook.site;
            return site.before ? rememberedFormID.Get(hook.Key(), reinterpret_cast<const std::uint8_t*>(at.stack) + pushed + site.rise)
                               : Read(at, site.formID, pushed);
        }

        // ---- Handlers for each kind of use ----
        // Each does what the replaced instruction did. The map's answer is different only when the index is a shared one

        // An earlier instruction of a use, where its FormID is still at hand
        void RememberFormID(Registers* at, const Hook* hook) {
            rememberedFormID.Set(hook->Key(), at->stack, Read(*at, hook->site.formID));
            at->next = hook->after;
        }
        // Before a call that gets only the first byte of a FormID: keeps the FormID for the kPosition in the function that is called
        void HandOver(Registers* at, const Hook* hook) {
            handedFormID = Read(*at, hook->site.formID);
            at->next = hook->after;
        }

        // The flags that an instruction like cmp or and sets
        constexpr std::uint64_t kCarry = 0x1, kParity = 0x4, kHalfCarry = 0x10, kZero = 0x40, kSign = 0x80, kOverflow = 0x800;
        constexpr std::uint64_t kArithmetic = kCarry | kParity | kHalfCarry | kZero | kSign | kOverflow;

        // Reads or compares TESFile::compileIndex.
        // kOwner: the DLL asks whether a record is this plugin's. When both have one index, but the record is another plugin's, the DLL
        // gets another index and finds that they are not the same.
        // kNumber: the DLL puts the index and a record's number together. The number is changed to the one that the record has now
        void ReadIndex(Registers* at, const Hook* hook) {
            const Dlls::Site& site = hook->site;
            const auto* file = reinterpret_cast<const RE::TESFile*>(at->reg[site.file.reg]);
            std::uint8_t index = file->compileIndex;
            if (Engine::Shares(index)) {
                if (site.use == Dlls::Use::kOwner) {
                    if (const std::uint32_t formID = FormID(*at, *hook); formID >> 24 == index && !Engine::Owns(file, formID)) index ^= 1;
                } else if (site.formID) {
                    auto* raw = reinterpret_cast<std::uint32_t*>(Address(*at, site.formID, 0));
                    const std::uint32_t number = Engine::Number(file, *raw & 0xFFFFFF, hook->cuts);
                    *raw = (*raw & 0xFF000000) | number;
                    for (const Dlls::Place& place : site.copies24) {
                        auto* copy = reinterpret_cast<std::uint32_t*>(Address(*at, place, 0));
                        *copy = (*copy & 0xFF000000) | number;
                    }
                }
            }
            // ah, ch, dh and bh have the numbers 4 to 7 in machine code, and are the second byte of rax, rcx, rdx and rbx
            auto* reg = reinterpret_cast<std::uint8_t*>(&at->reg[site.high ? site.to - 4 : site.to]) + site.high;
            if (site.compares) {
                const std::uint8_t left = site.swapped ? *reg : index;
                const std::uint8_t right = site.swapped ? index : *reg;
                const auto result = static_cast<std::uint8_t>(left - right);
                std::uint64_t flags = 0;
                flags |= left < right ? kCarry : 0;
                flags |= std::popcount(result) % 2 == 0 ? kParity : 0;
                flags |= (left ^ right ^ result) & kHalfCarry;
                flags |= result == 0 ? kZero : 0;
                flags |= result & kSign;
                flags |= ((left ^ right) & (left ^ result) & 0x80) != 0 ? kOverflow : 0;
                at->flags = (at->flags & ~kArithmetic) | flags;
            } else if (site.address) {
                at->reg[site.to] = reinterpret_cast<std::uintptr_t>(file) + site.disp;
            } else if (site.byte) {
                *reg = index;
            } else {
                at->reg[site.to] = site.wide && Engine::Shares(index) ? std::uint64_t{index} << 12 : index;
            }
            at->next = hook->after;
        }

        // An earlier instruction of a kJoin, where the plugin whose index is read is still at hand
        void RememberPlugin(Registers* at, const Hook* hook) {
            rememberedPlugin.Set(hook->Key(), at->stack, reinterpret_cast<const RE::TESFile*>(at->reg[hook->site.file.reg]));
            at->next = hook->after;
        }
        // JoinNumber changes the number for the one instruction that puts it and the index together. When the DLL needs the number as it
        // was after that, it is kept here and RestoreNumber puts it back
        thread_local std::optional<std::uint32_t> numberBefore;
        void RestoreNumber(Registers* at, const Hook* hook) {
            if (numberBefore)
                *reinterpret_cast<std::uint32_t*>(Address(*at, hook->site.formID, 0)) = *std::exchange(numberBefore, std::nullopt);
            at->next = hook->after;
        }
        // The DLL puts a plugin's index, already in the highest byte, and a record's number together: the number is changed to the one that
        // the record has now
        void JoinNumber(Registers* at, const Hook* hook) {
            const Dlls::Site& site = hook->site;
            const auto high = static_cast<std::uint32_t>(at->reg[site.to]);
            if (site.alone || (Engine::Shares(static_cast<std::uint8_t>(high >> 24)) && !(high & 0xFFFFFF))) {
                const void* stack = reinterpret_cast<const std::uint8_t*>(at->stack) + site.rise;
                const auto* file = site.once     ? rememberedPlugin.Take(hook->Key(), stack)
                                   : site.before ? rememberedPlugin.Get(hook->Key(), stack)
                                                 : *reinterpret_cast<const RE::TESFile* const*>(Address(*at, site.file, 0));
                auto& number = *reinterpret_cast<std::uint32_t*>(Address(*at, site.formID, 0));
                if (file && (site.alone ? Engine::Shares(file->compileIndex) : file->compileIndex == high >> 24) && !numberBefore) {
                    if (site.sumLength) numberBefore = number;
                    number = (number & 0xFF000000) | Engine::Number(file, number & 0xFFFFFF, hook->cuts);
                }
            }
            at->next = hook->after;
        }
        // The same behind an instruction that joins the index with a number in the DLL's own code: one register has both then
        void JoinFixedNumber(Registers* at, const Hook* hook) {
            const Dlls::Site& site = hook->site;
            const auto formID = static_cast<std::uint32_t>(at->reg[site.to]);
            if (Engine::Shares(static_cast<std::uint8_t>(formID >> 24)))
                if (const auto* file = site.before
                                           ? rememberedPlugin.Get(hook->Key(), reinterpret_cast<const std::uint8_t*>(at->stack) + site.rise)
                                           : *reinterpret_cast<const RE::TESFile* const*>(Address(*at, site.file, 0));
                    file && file->compileIndex == formID >> 24)
                    at->reg[site.to] = (formID & 0xFF000000) | Engine::Number(file, formID & 0xFFFFFF, hook->cuts);
            at->next = hook->after;
        }

        // ---- The lists of plugins ---- TESDataHandler has the lists of loaded plugins, where one that shares is not. A DLL that reads
        // them gets the address of a block of ours instead of TESDataHandler's: it has lists with all plugins, at the same offsets
        // (Engine::Shown). Not in Skyrim VR: the lists that DLLs get there are these already (Engine::HandOut)

        thread_local std::uint64_t hiddenData = 0;  // the register's own value between ShowLists and RestoreData; 0: it was not changed
        const void* Block(const Dlls::Site& site) { return site.lights ? Engine::ShownLights() : Engine::Shown(site.whole); }
        // The block to give instead of data. 0: data is not the TESDataHandler, or nothing shares
        std::uint64_t BlockFor(std::uint64_t data, const Dlls::Site& site) {
            return data && data == reinterpret_cast<std::uint64_t>(RE::TESDataHandler::GetSingleton())
                       ? reinterpret_cast<std::uint64_t>(Block(site))
                       : 0;
        }
        // The register with the TESDataHandler gets the block, and the DLL's own instruction reads from that
        void ShowLists(Registers* at, const Hook* hook) {
            auto& data = at->reg[hook->site.file.reg];
            const std::uint64_t shown = !hook->site.scripts           ? BlockFor(data, hook->site)
                                        : BlockFor(data, hook->site) ? reinterpret_cast<std::uint64_t>(Engine::ShownToScripts())
                                                                      : 0;
            hiddenData = shown ? data : 0;
            if (shown) data = shown;
            at->next = hook->after;
        }
        // Behind that instruction, when the DLL needs the register for something else
        void RestoreData(Registers* at, const Hook* hook) {
            if (hiddenData) at->reg[hook->site.file.reg] = hiddenData;
            at->next = hook->after;
        }
        // Behind an instruction that has no room for a jump: when the register has the address of one of the game's lists, it gets ours
        void ExchangeList(Registers* at, const Hook* hook) {
            auto& list = at->reg[hook->site.to];
            const auto* data = reinterpret_cast<const std::uint8_t*>(RE::TESDataHandler::GetSingleton());
            const auto* shown = static_cast<const std::uint8_t*>(Block(hook->site));
            for (const int place : {0xD70, 0xD88})  // the full list and the light list
                if (shown && list == *reinterpret_cast<const std::uint64_t*>(data + place)) {
                    list = *reinterpret_cast<const std::uint64_t*>(shown + place);
                    break;
                }
            at->next = hook->after;
        }
        // A call of a function that gets the TESDataHandler in rcx and adds the list's offset to it: it gets the block
        void PassLists(Registers* at, const Hook* hook) {
            if (const std::uint64_t shown = BlockFor(at->reg[rcx], hook->site)) at->reg[rcx] = shown;
            at->next = hook->target;
        }
        // A call whose result, the list's offset, the DLL adds to the TESDataHandler: it gets the distance to the block's list
        void ChooseOffset(Registers* at, const Hook* hook) {
            const std::uint64_t data = *reinterpret_cast<const std::uint64_t*>(Address(*at, hook->site.file, 0));
            const std::uint64_t shown = BlockFor(data, hook->site);
            at->reg[rax] = (shown ? shown - data : 0) + hook->site.disp;
            at->next = hook->after;
        }

        // ---- A record's number, to be kept or shown beside its plugin's name ----

        // The id that SkyUI has for an item, made as SKSE makes it: the CRC-32 of the name, which starts from the item's number
        std::uint32_t ItemID(std::uint32_t number, const char* name) {
            std::uint32_t sum = ~number;
            for (; *name; ++name) {
                sum ^= static_cast<std::uint8_t>(*name);
                for (int bit = 0; bit < 8; ++bit) sum = sum >> 1 ^ (sum & 1 ? 0xEDB88320 : 0);
            }
            return ~sum;
        }

        // and register, mask: takes the number out of a FormID. The DLL gets the number that the record has in its plugin's file
        void NumberInFile(Registers* at, const Hook* hook) {
            const Dlls::Site& site = hook->site;
            const std::uint32_t formID = *reinterpret_cast<const std::uint32_t*>(Address(*at, site.formID, 0));
            std::uint32_t mask =
                site.mask == 0xFF ? static_cast<std::uint32_t>(site.disp) : static_cast<std::uint32_t>(at->reg[site.mask]);
            if (site.inverse) mask = ~mask;
            std::uint32_t number = (Engine::Shares(static_cast<std::uint8_t>(formID >> 24)) ? Engine::Original(formID) : formID) & mask;
            // The DLL takes the index of a certain plugin away and tests whether a number below 1000000h is left. For a record of another
            // plugin on that index something is left, so that the DLL does not take it for a number in this plugin
            if (site.file && Engine::Shares(static_cast<std::uint8_t>(formID >> 24)))
                if (const auto* file = *reinterpret_cast<const RE::TESFile* const*>(Address(*at, site.file, 0));
                    file && file->compileIndex == formID >> 24 && Engine::Owner(formID) && !Engine::Owns(file, formID))
                    number |= 0x1000000;
            // SKSE's search for an item. Scripts such as iEquip make the id themselves, from the number that the record has now
            if (hook->nameRegister != 0xFF && number != (formID & mask))
                if (ItemID(formID & mask, reinterpret_cast<const char*>(at->reg[hook->nameRegister])) ==
                    static_cast<std::uint32_t>(at->reg[hook->sumRegister]))
                    number = formID & mask;
            at->reg[site.to] = number;
            at->flags = (at->flags & ~kArithmetic) | (number ? 0 : kZero) | (std::popcount(number & 0xFF) % 2 == 0 ? kParity : 0) |
                        (number >> 31 ? kSign : 0);
            at->next = hook->after;
        }

        // The DLL found a plugin in the light list and cuts a number to three digits. A full plugin that shares is in that list too, and
        // its numbers have six digits
        void CutNumber(Registers* at, const Hook* hook) {
            const std::uint32_t mask = Engine::Full(reinterpret_cast<const void*>(at->reg[hook->site.file.reg])) ? 0xFFFFFF : 0xFFF;
            at->next = hook->after;
            if (hook->site.mask != 0xFF) {  // the instruction puts the mask into a register
                at->reg[hook->site.to] = mask;
                return;
            }
            const auto number = static_cast<std::uint32_t>(at->reg[hook->site.to]) & mask;
            at->reg[hook->site.to] = number;
            at->flags = (at->flags & ~kArithmetic) | (number ? 0 : kZero) | (std::popcount(number & 0xFF) % 2 == 0 ? kParity : 0);
        }

        // ---- Whether two records are of one plugin ----

        // True when both have one shared index and are two plugins'. Anything else is left to the DLL's own comparison
        bool Differ(Registers& at, const Dlls::Site& site) {
            const std::uint32_t one = Read(at, site.formID);
            const std::uint32_t other = Read(at, site.copies24[0]);
            if (one >> 24 != other >> 24 || !Engine::Shares(static_cast<std::uint8_t>(one >> 24))) return false;
            const auto* a = Engine::Owner(one);
            const auto* b = Engine::Owner(other);
            return a && b && a != b;
        }
        // An earlier instruction, where both FormIDs are still at hand
        void RememberPair(Registers* at, const Hook* hook) {
            rememberedFormID.Set(hook->Key(), at->stack, Differ(*at, hook->site));
            at->next = hook->after;
        }
        // cmp of the first bytes of two FormIDs. When the plugins are not the same, neither is the result
        void ComparePair(Registers* at, const Hook* hook) {
            const Dlls::Site& site = hook->site;
            const bool differ = site.before
                                    ? rememberedFormID.Get(hook->Key(), reinterpret_cast<const std::uint8_t*>(at->stack) + site.rise)
                                    : Differ(*at, site);
            if (site.mixes) {  // xor instead of cmp: anything but 0 in the highest byte means two plugins
                if (differ) at->reg[site.to] |= 0x1000000;
                at->next = hook->after;
                return;
            }
            const std::uint32_t mask = site.byte ? 0xFF : 0xFFFFFFFF;
            const std::uint32_t top = site.byte ? 0x80 : 0x80000000;
            std::uint32_t left = static_cast<std::uint32_t>(at->reg[site.to]) & mask;
            const std::uint32_t right = static_cast<std::uint32_t>(at->reg[site.position]) & mask;
            if (left == right && differ) left ^= 1;
            const std::uint32_t result = (left - right) & mask;
            std::uint64_t flags = (left < right ? kCarry : 0) | (std::popcount(result & 0xFF) % 2 == 0 ? kParity : 0) |
                                  ((left ^ right ^ result) & kHalfCarry) | (result == 0 ? kZero : 0);
            flags |= (result & top ? kSign : 0) | ((left ^ right) & (left ^ result) & top ? kOverflow : 0);
            at->flags = (at->flags & ~kArithmetic) | flags;
            at->next = hook->after;
        }

        // ---- The plugin of an index ----

        // A call of a function that finds the plugin with an index. When the index is a shared one, the call is left out and rax gets the
        // plugin of the FormID that the index came from. Otherwise the call is made. The address that it returns to is on the stack already
        void PluginByIndex(Registers* at, const Hook* hook) {
            at->next = hook->target;
            if (hook->site.counted) {  // no FormID, but a number that counts up: the plugin at that place of the list that the DLL is shown
                if (RE::TESFile* file = Engine::Shown(static_cast<std::uint8_t>(at->reg[hook->site.to]))) {
                    at->reg[rax] = reinterpret_cast<std::uint64_t>(file);
                    at->next = hook->ret;
                }
                return;
            }
            const std::ptrdiff_t pushed = hook->called ? 8 : 0;
            const std::uint32_t formID = FormID(*at, *hook, pushed);
            if (!Engine::Shares(static_cast<std::uint8_t>(formID >> 24))) return;
            if (RE::TESFile* file = Engine::Owner(formID)) {
                at->reg[rax] = reinterpret_cast<std::uint64_t>(file);
                at->next = hook->ret;
            }
        }

        // The DLL reads where the list of full plugins is, and takes from it the plugin at the place that a FormID's first byte says. When
        // the index is a shared one, it gets the address of a list where the FormID's own plugin is at that place
        void PluginByPosition(Registers* at, const Hook* hook) {
            const Dlls::Site& site = hook->site;
            const std::uint32_t formID = site.handed ? handedFormID : FormID(*at, *hook);
            if (site.entry) {  // Skyrim VR: the list is a part of TESDataHandler, and the instruction reads the plugin itself
                const std::uint64_t index = at->reg[site.position];
                const RE::TESFile* file =
                    index == formID >> 24 && Engine::Shares(static_cast<std::uint8_t>(index)) ? Engine::Owner(formID) : nullptr;
                at->reg[site.to] = file ? reinterpret_cast<std::uint64_t>(file)
                                        : *reinterpret_cast<const std::uint64_t*>(at->reg[site.file.reg] + index * 8 + site.disp);
                at->next = hook->after;
                return;
            }
            // A copy of the game's array of plugins with its count, and where the real one is. A loop comes back here with the copy's
            // address
            thread_local std::array<std::uint64_t, 6> copy;
            thread_local std::uint64_t real = 0;
            std::uint64_t where = at->reg[site.file.reg] + (site.sum ? at->reg[site.offset] : site.disp);
            if (site.copies) real = where = where == reinterpret_cast<std::uint64_t>(copy.data()) ? real : where;
            std::uint64_t list = *reinterpret_cast<const std::uint64_t*>(where);
            const std::uint64_t index = site.handed ? at->reg[site.position] & 0xFF : at->reg[site.position];
            if (index == formID >> 24 && Engine::Shares(static_cast<std::uint8_t>(index)))
                if (const RE::TESFile* file = Engine::Owner(formID)) {
                    onlyPlugin = file;
                    list = reinterpret_cast<std::uint64_t>(&onlyPlugin) - index * 8;  // so that list[index] is that plugin
                }
            if (site.copies) {  // the DLL's own instructions follow, and read the list's address from the copy
                std::memcpy(copy.data(), reinterpret_cast<const void*>(where), sizeof(copy));
                if (std::exchange(copy[0], list) != list)
                    at->reg[site.sum ? site.offset : site.file.reg] =
                        reinterpret_cast<std::uint64_t>(copy.data()) - (site.sum ? at->reg[site.file.reg] : 0);
            } else {
                at->reg[site.to] = list;
            }
            at->next = hook->after;
        }

        // ---- New code ----

        // Writes machine code, one piece behind the other
        class Writer {
        public:
            explicit Writer(std::uint8_t* at) : at_(at) {}
            void Bytes(std::initializer_list<std::uint8_t> bytes) { at_ = std::ranges::copy(bytes, at_).out; }
            void Copy(const std::uint8_t* from, std::size_t size) { at_ = std::copy_n(from, size, at_); }
            void Whole(std::uint64_t value) { Copy(reinterpret_cast<const std::uint8_t*>(&value), sizeof(value)); }
            std::uint64_t Here() const { return reinterpret_cast<std::uint64_t>(at_); }

        private:
            std::uint8_t* at_;
        };
        constexpr std::size_t kSize = 800;  // room for the new code of one place

        // Puts the registers and flags back, from the block that rbp points to
        void WriteRestore(Writer& out) {
            // mov rsp, rbp; pop rax, rcx, rdx, rbx; lea rsp, [rsp+8] (leaves out rsp itself); pop rbp, rsi, rdi
            out.Bytes({0x48, 0x89, 0xEC, 0x58, 0x59, 0x5A, 0x5B, 0x48, 0x8D, 0x64, 0x24, 0x08, 0x5D, 0x5E, 0x5F});
            // pop r8 ... r15; popfq
            out.Bytes({0x41, 0x58, 0x41, 0x59, 0x41, 0x5A, 0x41, 0x5B, 0x41, 0x5C, 0x41, 0x5D, 0x41, 0x5E, 0x41, 0x5F, 0x9D});
        }

        // Code that saves everything, calls the handler, puts everything back and goes on where the handler says
        void WriteHandlerCall(Writer& out, Handler* handler, Hook* hook) {
            // The pushes make the block that a handler sees as Registers
            out.Bytes({0x50, 0x9C});  // push rax (this is Registers::next, only the room matters); pushfq
            out.Bytes({0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x41, 0x53, 0x41, 0x52, 0x41, 0x51, 0x41, 0x50});  // push r15 ... r8
            out.Bytes({0x57, 0x56, 0x55, 0x54, 0x53, 0x52, 0x51, 0x50});  // push rdi ... rax
            out.Bytes({0xFC, 0x48, 0x89, 0xE1, 0x48, 0x89, 0xE5});  // cld; mov rcx, rsp (the handler's first argument); mov rbp, rsp
            // Room on the stack, aligned as calls and the instructions below need it. A function that uses 256 bit registers needs their
            // upper halves saved too: that takes xsave and an area of its own, from rsp+80h on
            if (hook->site.vectors) out.Bytes({0x48, 0x81, 0xEC, 0, 4, 0, 0, 0x48, 0x83, 0xE4, 0xC0});  // sub rsp, 400h; and rsp, -40h
            else out.Bytes({0x48, 0x81, 0xEC, 0x80, 0, 0, 0, 0x48, 0x83, 0xE4, 0xF0});                  // sub rsp, 80h; and rsp, -10h
            // movaps [rsp+20h+i*10h], xmm(i): the six that a called function may change
            for (std::uint8_t i = 0; i < 6; ++i)
                out.Bytes({0x0F, 0x29, static_cast<std::uint8_t>(0x44 | i << 3), 0x24, static_cast<std::uint8_t>(0x20 + i * 0x10)});
            if (hook->site.vectors) {
                out.Bytes({0x31, 0xC0});  // xor eax, eax
                // mov [rsp+280h+i], rax: the header of the area has to be 0
                for (std::uint8_t i = 0; i < 0x40; i += 8)
                    out.Bytes({0x48, 0x89, 0x84, 0x24, static_cast<std::uint8_t>(0x80 + i), 2, 0, 0});
                out.Bytes({0xB0, 4, 0x31, 0xD2, 0x0F, 0xAE, 0xA4, 0x24, 0x80, 0, 0, 0});  // mov al, 4; xor edx, edx; xsave [rsp+80h]
            }
            out.Bytes({0x48, 0xBA});  // mov rdx, hook (the second argument)
            out.Whole(reinterpret_cast<std::uint64_t>(hook));
            out.Bytes({0x48, 0xB8});  // mov rax, handler
            out.Whole(reinterpret_cast<std::uint64_t>(handler));
            out.Bytes({0xFF, 0xD0});  // call rax
            // mov eax, 4; xor edx, edx; xrstor [rsp+80h]
            if (hook->site.vectors) out.Bytes({0xB8, 4, 0, 0, 0, 0x31, 0xD2, 0x0F, 0xAE, 0xAC, 0x24, 0x80, 0, 0, 0});
            // movaps xmm(i), [rsp+20h+i*10h]
            for (std::uint8_t i = 0; i < 6; ++i)
                out.Bytes({0x0F, 0x28, static_cast<std::uint8_t>(0x44 | i << 3), 0x24, static_cast<std::uint8_t>(0x20 + i * 0x10)});
            // Two ways to go on. Nearly always it is the same place, Hook::after, which Install puts into Hook::direct: a jump there. Any
            // other place is reached by a return, as that needs no free register. Processors are slow at a return that belongs to no call
            // mov rax, [rbp+88h] (next); cmp rax, [direct]; jne to the second way
            out.Bytes({0x48, 0x8B, 0x85, 0x88, 0, 0, 0, 0x48, 0x3B, 0x05, 0x2D, 0, 0, 0, 0x75, 0x33});
            WriteRestore(out);
            out.Bytes({0x48, 0x8D, 0x64, 0x24, 0x08, 0xFF, 0x25, 0, 0, 0, 0});  // lea rsp, [rsp+8] (leaves out next); jmp [direct]
            hook->direct = reinterpret_cast<std::uint64_t*>(out.Here());
            out.Whole(0);
            WriteRestore(out);  // the second way
            out.Bytes({0xC3});  // ret, to next
        }

        // Whether the instruction before this place is a call, that comes back here. A jump at such a place would be wrong: when there is
        // an exception in that call, Windows takes the jump for the end of the function and does not find who catches the exception
        bool AfterCall(const std::uint8_t* at) {
            return at[-5] == 0xE8 || (at[-6] == 0xFF && (at[-5] == 0x15 || (at[-5] & 0xF8) == 0x90)) ||
                   (at[-2] == 0xFF && (at[-1] & 0xF8) == 0xD0) || (at[-2] == 0xFF && (at[-1] & 0xF8) == 0x10) ||
                   (at[-3] == 0xFF && (at[-2] & 0xF8) == 0x50) || (at[-4] == 0xFF && at[-3] == 0x54) ||
                   (at[-3] == 0xFF && at[-2] == 0x14) || (at[-7] == 0xFF && at[-6] == 0x94);
        }
        // Replaces length bytes of a DLL's code by a jump or a call to new code. nop: with a nop before it. The rest is int3
        void WriteJump(std::uint8_t* at, std::size_t length, bool call, std::uint64_t to, bool nop) {
            std::array<std::uint8_t, 32> bytes;
            bytes.fill(0xCC);
            bytes[0] = 0x90;
            bytes[nop] = call ? 0xE8 : 0xE9;
            const auto distance = static_cast<std::int32_t>(to - (reinterpret_cast<std::uint64_t>(at) + nop + 5));
            std::memcpy(bytes.data() + nop + 1, &distance, sizeof(distance));
            REL::safe_write(reinterpret_cast<std::uintptr_t>(at), bytes.data(), length);
        }

        // ---- Looking at the loaded DLLs ----

        using Dlls::Changes;

        std::string FileName(HMODULE module) {
            wchar_t path[1024]{};
            GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
            const auto name = std::filesystem::path(path).filename().u8string();
            return {name.begin(), name.end()};
        }
    }

    namespace {
        // Calls each with every section of a DLL that has code. The other sections need not be readable
        void EachSection(std::span<const std::uint8_t> image, const DWORD kind, const auto& each) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
                image.data() + reinterpret_cast<const IMAGE_DOS_HEADER*>(image.data())->e_lfanew);
            const auto* section = IMAGE_FIRST_SECTION(nt);
            for (std::uint16_t i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
                if (section->Characteristics & kind && section->VirtualAddress < image.size())
                    each(image.subspan(section->VirtualAddress,
                        std::min<std::size_t>(section->Misc.VirtualSize, image.size() - section->VirtualAddress)));
        }

        void EachCodeSection(std::span<const std::uint8_t> image, const auto& each) { EachSection(image, IMAGE_SCN_MEM_EXECUTE, each); }

        // Bytes written as text. -1 for ??
        std::vector<int> Bytes(std::string_view text) {
            std::vector<int> bytes;
            for (const auto word : std::views::split(text, ' ')) {
                int byte = -1;
                std::from_chars(word.data(), word.data() + word.size(), byte, 16);
                bytes.push_back(byte);
            }
            return bytes;
        }

        // Where the places of a patch are in a DLL, in their order. Empty: not every one of them is there exactly once
        std::vector<std::uint32_t> FindPlaces(const Module& module, const ModPatch& patch) {
            std::vector<std::uint32_t> all;
            for (const Place& place : patch.places) {
                const std::vector<int> wanted = Bytes(place.code);
                const auto same = [](std::uint8_t byte, int one) { return one < 0 || byte == one; };
                std::vector<std::uint32_t> found;
                EachCodeSection({module.base, module.size}, [&](const std::span<const std::uint8_t> code) {
                    for (auto from = code.begin();
                        (from = std::ranges::search(from, code.end(), wanted.begin(), wanted.end(), same).begin()) != code.end(); ++from)
                        found.push_back(static_cast<std::uint32_t>(&*from - module.base));
                });
                if (found.size() != 1) {
                    DETAIL("{}: its patch does not fit, the code of place {} is there {} times", module.name, all.size() + 1, found.size());
                    return {};
                }
                all.push_back(found.front());
            }
            return all;
        }
    }

    static bool IsSKSE(std::string_view name) { return name.starts_with("skse64_1_") || name.starts_with("sksevr_1_"); }

    // SKSE and its plugins. aware: those that export IndexMapperNG_Aware and ask the map themselves, else those that do not
    static std::vector<HMODULE> LoadedPlugins(bool aware = false) {
        std::vector<HMODULE> all(4096);
        DWORD size = 0;
        if (!EnumProcessModules(GetCurrentProcess(), all.data(), static_cast<DWORD>(all.size() * sizeof(HMODULE)), &size)) return {};
        all.resize(std::min<std::size_t>(all.size(), size / sizeof(HMODULE)));
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&Prepare), &self);
        std::erase_if(all, [&](const HMODULE module) {
            if (module == self || aware != (GetProcAddress(module, "IndexMapperNG_Aware") != nullptr)) return true;
            const bool plugin = GetProcAddress(module, "SKSEPlugin_Load") || GetProcAddress(module, "SKSEPlugin_Load_Impl") ||
                                GetProcAddress(module, "SKSEPlugin_Version") || GetProcAddress(module, "SKSEPlugin_Query");
            return !plugin && !IsSKSE(FileName(module));
        });
        // SkyrimVRESL makes the lists of plugins and the FormIDs itself. What has to know the map there is changed by Engine.cpp
        std::erase_if(all, [](const HMODULE module) { return _stricmp(FileName(module).c_str(), "skyrimvresl.dll") == 0; });
        return all;
    }

    namespace {
        // A DLL whose code is looked at while the game goes on starting
        struct LookedAt {
            HMODULE module;
            bool aware;
            std::string name;
            std::span<const std::uint8_t> image{};
            std::optional<std::uint64_t> code{};  // the check sum of its code when it was looked at
            std::vector<Dlls::Site> sites{};
        };

        // A check sum of the DLL's code, by which a later change of it is found
        std::uint64_t CodeSum(std::span<const std::uint8_t> image) {
            std::uint64_t sum = 0;
            EachCodeSection(image, [&](const std::span<const std::uint8_t> part) {
                for (std::size_t at = 0; at + 8 <= part.size(); at += 8) {
                    std::uint64_t value;
                    std::memcpy(&value, part.data() + at, 8);
                    sum = (std::rotl(sum, 5) ^ value) * 0x9E3779B97F4A7C15;
                }
            });
            return sum;
        }

        std::vector<LookedAt> ToLookAt() {
            Dlls::vr = REL::Module::IsVR();
            std::vector<LookedAt> all;
            for (const HMODULE module : LoadedPlugins()) all.push_back({module, false, FileName(module)});
            for (const HMODULE module : LoadedPlugins(true)) all.push_back({module, true, FileName(module)});
            return all;
        }

        // Analyses one DLL's code, unless that was done before and the code is still the same
        void LookAtOne(LookedAt& one) {
            MODULEINFO info{};
            HMODULE held = nullptr;  // with this the DLL stays loaded for as long as it is read
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(one.module), &held)) return;
            if (GetModuleInformation(GetCurrentProcess(), held, &info, sizeof(info))) {
                one.image = {static_cast<const std::uint8_t*>(info.lpBaseOfDll), info.SizeOfImage};
                if (const std::uint64_t sum = CodeSum(one.image); one.code != sum) {
                    if (one.code) DETAIL("  {}: its code was changed after it was looked at", one.name);
                    one.code = sum;
                    one.sites = Dlls::Analyse(one.image, one.name);
                }
            }
            FreeLibrary(held);
        }

        // What LookAhead started last. It is never freed: a game that is closed at once must not wait for it
        std::future<std::vector<LookedAt>>* ahead = nullptr;
    }

    // Looks at all DLLs. before: the result of an earlier look, which is used where the code is the same
    static std::vector<LookedAt> LookAtAll(std::vector<LookedAt> before) {
        std::vector<LookedAt> all = ToLookAt();
        for (LookedAt& one : all)
            if (const auto same = std::ranges::find(before, one.module, &LookedAt::module);
                same != before.end() && same->name == one.name) {
                one.code = same->code;
                one.sites = std::move(same->sites);
            }
        std::for_each(std::execution::par, all.begin(), all.end(), [](LookedAt& one) { LookAtOne(one); });
        return all;
    }

    void LookAhead() {
        ahead = new std::future(
            std::async(std::launch::async, [last = ahead] { return LookAtAll(last ? last->get() : std::vector<LookedAt>{}); }));
    }

    // Finds the patch for a DLL that has one, and whether it fits
    static void FindPatch(Module& module) {
        // By a function that needs it. Another DLL can have the same function: then Reviewed does not know it there
        for (const Dlls::Site& site : module.sites)
            if (const ModPatch* patch = PatchFor(site.function); patch && !module.patch && Dlls::Reviewed(site.function, module.name)) {
                module.patch = patch;
                module.places = FindPlaces(module, *patch);
            }
        // By its name. These mostly keep FormIDs over time, which no use of an index shows. Another version than the known one goes on as
        // it would after a change of the load order, and the log says so
        if (const auto patches = PatchesFor(Shared::Lower(module.name)); !module.patch && !patches.empty()) {
            for (const ModPatch* patch : patches) {
                module.patch = patch;
                module.places = FindPlaces(module, *patch);
                if (!module.places.empty()) break;
            }
            if (module.places.empty() && module.patch->mustFit) {
                module.sites.push_back({Dlls::Use::kUnknown});
                module.sites.back().text = "reads plugins and numbers out of files in another way than the known version";
            } else if (module.places.empty() && !module.patch->minor) {
                SKSE::log::warn("{}: this version is not known. It may lose or mix up something when plugins share an index", module.name);
            }
        }
        // Uses that Dlls.cpp has found, where a place of the patch is: its handler does that already
        for (std::size_t i = 0; i < module.places.size(); ++i) {
            const std::uint32_t at = module.places[i];
            const std::uint32_t end = at + module.patch->places[i].length;
            std::erase_if(module.sites, [&](const Dlls::Site& site) {
                const bool replaced = site.use == Dlls::Use::kOriginal || site.use == Dlls::Use::kNumber || site.use == Dlls::Use::kShown;
                return (replaced && site.at < end && at < site.at + site.length) || (site.use == Dlls::Use::kJoin && site.before == at);
            });
        }
    }

    // Fills modules, once. Not empty: why that is not possible
    static std::string FillModules() {
        if (!modules.empty()) return {};
        const auto begin = std::chrono::steady_clock::now();
        std::vector<LookedAt> all = LookAtAll(ahead && ahead->valid() ? ahead->get() : std::vector<LookedAt>{});
        for (LookedAt& one : all) {
            if (!one.aware) {
                modules.push_back({reinterpret_cast<std::uint8_t*>(one.module), one.name, std::move(one.sites), one.image.size()});
            } else {  // for the authors of such DLLs, who may have overlooked something
                SKSE::log::info("{} asks the map itself and is left as it is; places that use an index without it: {}", one.name,
                    std::ranges::count_if(
                        one.sites, [](const Dlls::Site& site) { return Dlls::Changes(site) || site.use == Dlls::Use::kUnknown; }));
            }
        }
        if (modules.empty()) return "The list of loaded DLLs cannot be read.";
        for (Module& module : modules) {
            FindPatch(module);
            CorrectSites({module.base, module.size}, module.name, module.sites);
        }
        DETAIL("{} DLLs looked at in {} ms", modules.size(),
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
        return {};
    }

    std::set<std::string> TakesIndexes() {
        FillModules();
        std::set<std::string> names;
        for (const Module& module : modules)
            if (std::ranges::contains(module.sites, true, &Dlls::Site::gives)) names.insert(Shared::Lower(module.name));
        return names;
    }

    std::set<std::string> OwnIndexes() {
        std::set<std::string> names;
        for (const bool aware : {false, true})
            for (const HMODULE module : LoadedPlugins(aware))
                if (const auto* own = reinterpret_cast<const char* const*>(GetProcAddress(module, "IndexMapperNG_OwnIndex")); own && *own)
                    for (const auto name : std::views::split(Shared::Lower(*own), '|')) names.emplace(name.begin(), name.end());
        return names;
    }

    // DLLs that the game does not stop for. The two named here use indexes only for what they write into their own log
    static bool Trusted(const std::string& name, const std::vector<std::string>& trust) {
        return name == "crashlogger.dll" || name == "po3_headpartwhitelist.dll" || std::ranges::contains(trust, name);
    }

    std::set<std::string> JoinsUnasked(const std::vector<std::string>& trust) {
        std::set<std::string> names;
        for (const Module& module : modules)
            if ((std::ranges::contains(module.sites, true, &Dlls::Site::missed) ||
                    _stricmp(module.name.c_str(), "DynamicAnimationReplacer.dll") == 0 ||
                    _stricmp(module.name.c_str(), "SmoothCam.dll") == 0) &&
                !Trusted(Shared::Lower(module.name), trust) &&
                _stricmp(module.name.c_str(), "HelpExtender.dll") != 0)  // it joins them only for the key of its list of rooms
                names.insert(module.name);
        return names;
    }

    // ---- Memory near the DLLs ----

    // Addresses near a DLL, taken before the game has any of its data. That can fill everything around the DLLs, and nothing is free then
    struct Reserved {
        std::uint8_t* at = nullptr;
        std::size_t used = 0;
    };
    static std::map<std::uintptr_t, Reserved> reserved;  // by the DLL's address
    constexpr std::size_t kReserved = 1 << 20;           // bytes for each DLL

    // Memory that a jump from any part of the module reaches, or null
    static void* Allocate(const MODULEINFO& info, std::size_t size, DWORD type, DWORD protection) {
        const auto base = reinterpret_cast<std::uintptr_t>(info.lpBaseOfDll);
        const auto end = base + info.SizeOfImage;
        // Windows itself looks for a free place in these limits. If this code did, another thread could take what it found
        constexpr std::uintptr_t kReach = 0x7FFF0000, kGrain = 0x10000;
        MEM_ADDRESS_REQUIREMENTS where{};
        where.LowestStartingAddress = reinterpret_cast<void*>((std::max(end, kReach + kGrain) - kReach + kGrain - 1) & ~(kGrain - 1));
        where.HighestEndingAddress = reinterpret_cast<void*>(((base + kReach) & ~(kGrain - 1)) - 1);
        MEM_EXTENDED_PARAMETER parameter{};
        parameter.Type = MemExtendedParameterAddressRequirements;
        parameter.Pointer = &where;
        using Alloc = void*(WINAPI*)(HANDLE, void*, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
        static const auto alloc = reinterpret_cast<Alloc>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "VirtualAlloc2"));
        return alloc ? alloc(nullptr, nullptr, size, type, protection, &parameter, 1) : nullptr;
    }

    void Reserve() {
        for (const HMODULE module : LoadedPlugins()) {
            MODULEINFO info{};
            if (GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info)))
                if (void* at = Allocate(info, kReserved, MEM_RESERVE, PAGE_NOACCESS))
                    reserved[reinterpret_cast<std::uintptr_t>(module)].at = static_cast<std::uint8_t*>(at);
                else SKSE::log::warn("no room near {}: error {}", FileName(module), GetLastError());
        }
        DETAIL("room near {} DLLs", reserved.size());
    }

    void Release() {
        std::erase_if(reserved, [](const auto& one) { return !one.second.used && VirtualFree(one.second.at, 0, MEM_RELEASE); });
    }

    void Near(SKSE::Trampoline& room, std::size_t size, const void* module) {
        // From what was reserved
        if (const auto one = reserved.find(reinterpret_cast<std::uintptr_t>(module));
            one != reserved.end() && one->second.used + size <= kReserved)
            if (void* space = VirtualAlloc(one->second.at + one->second.used, size, MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
                one->second.used += (size + 0xFFF) & ~std::size_t{0xFFF};
                return room.set_trampoline(space, size);
            }
        // Else what is free now
        MODULEINFO info{};
        GetModuleInformation(GetCurrentProcess(), static_cast<HMODULE>(const_cast<void*>(module)), &info, sizeof(info));
        if (void* space = Allocate(info, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) return room.set_trampoline(space, size);
        // Else CommonLib looks, and stops the game when it finds nothing
        SKSE::log::warn("no memory near {}: error {}", info.lpBaseOfDll, GetLastError());
        room.create(size, static_cast<std::uint8_t*>(info.lpBaseOfDll) + info.SizeOfImage + 0x10000);
    }

    // Gets memory for the new code near each DLL. Not empty: why the code cannot be changed
    static std::string MakeRoom() {
        for (Module& module : modules) {
            // One piece for each use, one more where an earlier instruction is replaced too, and one for each patch
            const auto count = std::ranges::count_if(module.sites, Changes) +
                               std::ranges::count_if(module.sites, [](const auto& site) { return Changes(site) && site.before; }) +
                               std::ssize(module.places);
            if (!count) continue;
            if (const std::uint32_t both = Dlls::Overlap(module.sites))
                return std::format(
                    "The code of {} cannot be changed for plugins that share an index: two changes meet at {:X}. Remove that mod or some "
                    "plugins.",
                    module.name, both);
            const std::size_t room = static_cast<std::size_t>(count) * kSize;
            module.beside = &memory.emplace_back(std::string_view("Index Mapper NG"));
            Near(*module.beside, room, module.base);
            const auto first = static_cast<const std::uint8_t*>(module.beside->allocate(0));
            if (std::max(module.base + module.size - first, first + room - module.base) >= 0x7FFFFFFF)
                return std::format("No memory is free near {}.", module.name);
        }
        return {};
    }

    // Whether a DLL uses the API: include/IndexMapperNGAPI.h puts this name into it
    static bool AsksMap(const Module& module) {
        bool asks = false;
        EachSection({module.base, module.size}, IMAGE_SCN_MEM_READ, [&](const std::span<const std::uint8_t> part) {
            asks |= std::string_view(reinterpret_cast<const char*>(part.data()), part.size()).contains("IndexMapperNG_GetAPI");
        });
        return asks;
    }

    std::string Prepare(const std::vector<std::string>& trust, bool share) {
        if (std::string problem = FillModules(); !problem.empty()) return problem;
#ifdef INDEXMAPPER_VERIFY
        // The game's own code, which is encrypted in its file and can only be read here: every use that is more than making a FormID
        MODULEINFO game{};
        GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(nullptr), &game, sizeof(game));
        for (const Dlls::Site& site : Dlls::Analyse({static_cast<const std::uint8_t*>(game.lpBaseOfDll), game.SizeOfImage}, "SkyrimSE.exe"))
            if (site.use != Dlls::Use::kPlain)
                SKSE::log::info("verify: the game+{:X}: use {} {}", site.at, std::to_underlying(site.use), site.text);
#endif
        // An author can say that a DLL is not to be used with plugins that share. Its code is not changed then, and it is not left to take
        // one plugin for another either
        for (Module& module : modules) {
            const auto* refuses = reinterpret_cast<const bool*>(
                GetProcAddress(reinterpret_cast<HMODULE>(module.base), "IndexMapperNG_NotSupported"));
            if (!refuses || !*refuses) continue;
            if (share)
                return std::format(
                    "The author of {} does not support Index Mapper NG, so its code is not changed. Use one of the two, not both.", module.name);
            module.sites.clear();
            module.places.clear();
        }
        std::string problem;  // the names of the DLLs that are not understood
        std::string changed;  // and of those that are changed
        std::size_t changes = 0;
        for (const Module& module : modules) {
            if (!module.places.empty() || std::ranges::any_of(module.sites, Changes)) changed += (changed.empty() ? "" : ", ") + module.name;
            for (const Dlls::Site& site : module.sites) {
                changes += Changes(site);
                if (site.missed)
                    DETAIL("{}+{:X}: record numbers put together here stay as they are, right for all that settings, scripts or DLLs name",
                        module.name, site.at);
                if (site.use != Dlls::Use::kUnknown) continue;
                // A person has read this function and found it right, or right with the patch for it, which has to fit then
                const char* reviewed = Dlls::Reviewed(site.function, module.name);
                if (reviewed && (!PatchFor(site.function) || !module.places.empty())) {
                    DETAIL("  {}+{:X}: {}", module.name, site.at, reviewed);
                    continue;
                }
                const std::string name = Shared::Lower(module.name);
                const bool trusted = Trusted(name, trust);
                if (trusted || !share) continue;
                // It asks the map for what its author knows about. A new build of a DLL that has a patch here has other code, and must not
                // stop the game because its author did what docs/API.md asks for. That goes for mustFit too: what the patch did is the
                // author's then
                if (AsksMap(module)) {
                    SKSE::log::warn("{}+{:X}: {}. The game goes on, because this mod uses the API of Index Mapper NG", module.name, site.at,
                        site.text);
                    continue;
                }
                SKSE::log::error("{}+{:X} (function {:08X}) uses a plugin's index in an unknown way: {}", module.name, site.at,
                    site.function, site.text);
                if (!problem.contains(module.name)) problem += (problem.empty() ? "" : ", ") + module.name;
            }
        }
        DETAIL("{} places to change in the code of other DLLs", changes);
        if (problem.empty()) {
            static const std::string fits = MakeRoom();  // once: the game can load the list of plugins again, and Prepare is called again
            if (share && fits.empty() && !changed.empty())
                SKSE::log::info(
                    "changed in memory by Index Mapper NG, not by their authors. Report a problem with them to Index Mapper NG first: {}", changed);
            return fits;
        }
        return std::format(
            "Plugins share an index in this playthrough, and {} may take them for each other: Index Mapper NG does not understand how it "
            "uses a plugin's index. Remove that mod or update it. IndexMapperNG.log says where.",
            problem);
    }

    // ---- Changing the code ----

    namespace {
        // What happens to the instructions that a change replaces. They are, in this order: lead bytes that are run before the handler,
        // skip bytes, which are the instruction that the change is about, and the rest
        enum class Rest {
            kDropped,  // the handler does all that skip and the rest did. The code goes on behind them
            kRun,      // the handler is there instead of skip. The rest is run after it
            kAll       // the handler only changes a register before it. skip and the rest are run after it
        };
        // One place in a DLL that gets new code
        struct Change {
            const Dlls::Site& site;
            Handler* handler;
            std::uint32_t at;    // from the start of the DLL
            std::size_t length;  // of all replaced instructions, 5 at least
            Rest rest = Rest::kDropped;
            std::size_t lead = 0;
            std::size_t skip = 0;
        };

        // jmp [the address behind it]
        void WriteFarJump(Writer& out, std::uint64_t to) {
            out.Bytes({0xFF, 0x25, 0, 0, 0, 0});
            out.Whole(to);
        }
        // The call of a second handler for the same place, behind some of the replaced instructions. The code goes on right behind it
        void WriteSecondCall(Writer& out, Handler* handler, const Dlls::Site& site, const Module& module) {
            Hook& hook = hooks.emplace_back(site, module.base);
            WriteHandlerCall(out, handler, &hook);
            hook.after = out.Here();
        }

        // SKSE's functions that search for an item by a check sum go through the bytes of its name right behind the place where they take
        // the number. The instruction that tests for the end of the name says which registers have the name and the sum
        void FindItemSearch(Hook& hook, const std::uint8_t* behind) {
            const std::span code(behind, 24);
            const auto has = [&](const auto& bytes) { return !std::ranges::search(code, bytes).empty(); };
            if (has(std::array<std::uint8_t, 5>{0x42, 0x80, 0x3C, 0x06, 0})) hook.nameRegister = rsi;  // cmp byte ptr [rsi+r8], 0
            if (has(std::array<std::uint8_t, 4>{0x80, 0x3C, 0x28, 0})) hook.nameRegister = rbp;        // cmp byte ptr [rax+rbp], 0
            if (has(std::array<std::uint8_t, 4>{0x41, 0x38, 0x34, 0x11}) || has(std::array<std::uint8_t, 4>{0x43, 0x38, 0x34, 0x01})) {
                hook.nameRegister = r9;  // cmp byte ptr [r9+rdx], sil, or [r9+r8]
                hook.sumRegister = rbp;
            }
            if (!REL::Module::IsVR()) return;
            if (has(std::array<std::uint8_t, 5>{0x41, 0x80, 0x3C, 0x11, 0})) {  // cmp byte ptr [r9+rdx], 0
                hook.nameRegister = r9;
                hook.sumRegister = r14;
            }
            if (has(std::array<std::uint8_t, 4>{0x45, 0x38, 0x24, 0x11})) {  // cmp byte ptr [r9+rdx], r12b
                hook.nameRegister = r9;
                hook.sumRegister = rbp;
            }
        }

        // Rest::kAll: what is run after the handler, and the jump back
        void WriteAll(Writer& out, const Change& change, const Module& module, const std::uint8_t* at) {
            const Dlls::Site& site = change.site;
            const std::uint8_t* rest = at + change.lead + change.skip;
            out.Copy(at + change.lead, change.skip);
            if (site.restores) WriteSecondCall(out, RestoreData, site, module);
            if (!site.then) out.Copy(rest, at + change.length - rest);
            WriteFarJump(out, reinterpret_cast<std::uint64_t>(site.then ? module.base + site.then : at + change.length));
        }
        // Rest::kRun: the rest, and the jump back. earlier: the new code of another change of the same instruction, or 0. That runs the
        // instruction and the rest itself
        void WriteRest(Writer& out, const Change& change, const Module& module, const std::uint8_t* at, std::uint64_t earlier) {
            if (earlier) return WriteFarJump(out, earlier);
            const Dlls::Site& site = change.site;
            const auto behind = reinterpret_cast<std::uint64_t>(at) + change.length;
            const std::uint8_t* rest = at + change.lead + change.skip;
            // The rest can end with a jump, which has a relative address and is not copied: site.then is where it goes. An earlier
            // instruction of the use has no part in that
            const bool earlierInstruction =
                change.handler == RememberFormID || change.handler == RememberPair || change.handler == RememberPlugin;
            const std::size_t tail = earlierInstruction ? 0 : site.tail;
            const std::uint8_t* end = at + change.length - tail;
            if (site.sumLength && change.handler == JoinNumber) {
                rest = at + change.lead;
                out.Copy(rest, site.sumLength);
                WriteSecondCall(out, RestoreNumber, site, module);
                rest += site.sumLength;
            }
            out.Copy(rest, end - rest);
            if (tail && site.when) {  // the jump has a condition: its short form, over the jump that is for the other case
                out.Bytes({site.when, 14});
                WriteFarJump(out, behind);
            }
            if (tail && site.calls) {  // it is a call: push behind, in two halves
                const auto low = static_cast<std::uint32_t>(behind), high = static_cast<std::uint32_t>(behind >> 32);
                out.Bytes({0x68});
                out.Copy(reinterpret_cast<const std::uint8_t*>(&low), 4);
                out.Bytes({0xC7, 0x44, 0x24, 4});  // mov dword ptr [rsp+4], high
                out.Copy(reinterpret_cast<const std::uint8_t*>(&high), 4);
            }
            WriteFarJump(out, tail ? reinterpret_cast<std::uint64_t>(module.base) + site.then : behind);
        }

        // Writes the new code for one change and the jump to it. entry: where the new code of the last change at the same instruction
        // begins, 0 for the first. Two uses can be at one instruction: the first change replaces that, and the second one replaces the jump
        // to the first
        void Apply(const Module& module, const Change& change, std::uint64_t& entry) {
            std::uint8_t* at = module.base + change.at;
            const std::uint64_t earlier = entry;
            Hook& hook = hooks.emplace_back(change.site, module.base);
            hook.key = &change.site;
            hook.cuts = _stricmp(module.name.c_str(), "skee64.dll") == 0;
            if (change.handler == NumberInFile && IsSKSE(module.name)) FindItemSearch(hook, at + change.length);

            Writer out(static_cast<std::uint8_t*>(module.beside->allocate(kSize)));
            entry = out.Here();
            out.Copy(at, change.lead);
            WriteHandlerCall(out, change.handler, &hook);
            hook.after = reinterpret_cast<std::uint64_t>(at) + change.length;
            hook.ret = out.Here() - 1;  // WriteHandlerCall ends with a ret
            const bool call = change.handler == PluginByIndex || change.handler == PassLists;
            if (call) {
                std::int32_t distance = 0;
                std::memcpy(&distance, at + 1, sizeof(distance));
                hook.target = hook.after + distance;
            }
            if (change.rest != Rest::kDropped) hook.after = out.Here();
            if (change.rest == Rest::kAll) WriteAll(out, change, module, at);
            if (change.rest == Rest::kRun) WriteRest(out, change, module, at, earlier);

            // The jump. A call stays a call. Behind another call there has to be something else than a jump: see AfterCall. With room for 6
            // bytes that is a nop, else a call, to code that takes the address off the stack again
            hook.called = call && !earlier && *at == 0xE8;
            const std::size_t room = earlier ? 5 : change.length;
            const bool afterCall = !hook.called && AfterCall(at);
            if (afterCall && room < 6) {
                const std::uint64_t to = out.Here();
                out.Bytes({0x48, 0x8D, 0x64, 0x24, 8});  // lea rsp, [rsp+8]
                WriteFarJump(out, entry);
                WriteJump(at, room, true, to, false);
            } else {
                WriteJump(at, room, hook.called, entry, afterCall);
            }
        }

        // The change for a use that Dlls.cpp has found
        Change ChangeFor(const Dlls::Site& site) {
            using Dlls::Use;
            Change change{site, ReadIndex, site.at, site.length, Rest::kDropped, site.lead, site.skip};
            switch (site.use) {
            case Use::kShown:
                if (site.given) return {site, PassLists, site.at, site.length};
                if (site.after) return {site, ExchangeList, site.at, site.length, Rest::kRun};
                if (site.chooses) return {site, ChooseOffset, site.at, site.length};
                change.handler = ShowLists;
                change.rest = Rest::kAll;
                break;
            case Use::kByIndex: change.handler = PluginByIndex; break;
            case Use::kPosition:
                change.handler = PluginByPosition;
                if (site.copies) change.rest = Rest::kRun;
                break;
            case Use::kHand:
                change.handler = HandOver;
                change.rest = Rest::kRun;
                break;
            case Use::kOriginal:
                change.handler = site.cuts ? CutNumber : NumberInFile;
                change.rest = Rest::kRun;
                break;
            case Use::kPair:
                change.handler = ComparePair;
                change.rest = Rest::kRun;
                break;
            case Use::kJoin:
                change.handler = site.fixed ? JoinFixedNumber : JoinNumber;
                change.rest = Rest::kRun;
                if (site.fixed) {  // the instruction is run before the handler, which corrects its result
                    change.lead = site.lead + site.skip;
                    change.skip = 0;
                }
                break;
            default: break;  // kOwner, kNumber
            }
            return change;
        }
        // The change at an earlier instruction of a use, which keeps what the use needs
        Change ChangeBefore(const Dlls::Site& site) {
            Handler* handler = site.use == Dlls::Use::kJoin   ? RememberPlugin
                               : site.use == Dlls::Use::kPair ? RememberPair
                                                              : RememberFormID;
            return {site, handler, site.before, site.beforeLength, Rest::kRun};
        }
    }

    void Install() {
        static bool installed = false;  // once: the game can load the list of plugins again
        if (std::exchange(installed, true)) return;
        for (Module& module : modules) {
            if (!module.beside) continue;
            std::map<std::uint32_t, std::uint64_t> entries;  // by the place: where the new code for it begins
            const auto apply = [&](const Change& change) { Apply(module, change, entries[change.at]); };
            for (const Dlls::Site& site : module.sites)
                if (Changes(site)) apply(ChangeFor(site));
            for (const Dlls::Site& site : module.sites)
                if (Changes(site) && site.before) apply(ChangeBefore(site));
            for (std::size_t i = 0; i < module.places.size(); ++i) {
                const Place& place = module.patch->places[i];
                Dlls::Site site{Dlls::Use::kUnknown, module.places[i], place.length};
                site.to = static_cast<std::uint8_t>(place.number);
                site.disp = place.to;
                apply({site, place.handler, site.at, site.length, Rest::kRun, 0, place.skip});
            }
        }
        for (const Hook& hook : hooks) *hook.direct = hook.after;
        FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    }
}
