// The game's side: which plugins share an index, and every place in the game that has to know it.
//
// The game gives a full plugin one of 254 indexes and a light plugin one of 4,096 slots. Here full plugins share indexes, also below the
// limit, and so do the light ones that no slot is left for. Each keeps its records' numbers. Only a record whose number another plugin on
// that index has already gets a free one. The map (Map.h) says which record has which number. It is the only source for who owns a FormID
// of a shared index. Each shared index has an entry in the game's plugin list that stands for it, without a file: the game and the saves
// know the index by the name of that entry. A plugin that shares has the shared index as its compileIndex, so that index << 24 | number, as
// other DLLs make FormIDs, is right for every record that kept its number.
//
// What happens, in this order:
//   1. Install, when SKSE loads this DLL (in Skyrim VR once all DLLs are loaded): finds the game's code, tests that it is as expected, and
//      changes only the calls in the function that loads the plugin list.
//   2. The game loads the plugin list. ResolveMasters: it reads the header of every active plugin. None has an index yet.
//   3. The first AddFile: Plan reads the map and all plugin files, chooses who shares which index (Planner), lets Redirect look at the
//      other DLLs, writes the map, and only then changes the rest of the game's code (InstallRecordHooks) and SKSE.
//      When something stands in the way, the game stops with a message. If nothing has to share yet, it starts without sharing instead.
//   4. Every AddFile: a plugin that shares gets its shared index. The others go to the game's own function. After the last full one the
//      entries for the shared indexes are added.
//   5. The game loads the records. Every FormID out of a plugin file goes through ToRuntime.
//   6. Finish: the game has all records. The lists that other DLLs and scripts are to see are made (Show), and the API answers from now on.
//   7. A save is loaded. FindName tests that the map has what the save needs. FromSave, ResolveFormID and ResolveHandle turn each FormID in
//      the save and in the SKSE co-save into the one that the record has now.
//   8. A save is made: SaveMap writes the map into the co-save too.
#include "Engine.h"

#include "API.h"
#include "Map.h"
#include "Named.h"
#include "Redirect.h"
#include "Verify.h"

#include "SKSE/Impl/Stubs.h"

#include <algorithm>
#include <chrono>
#include <execution>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace Engine {
    namespace {
        constexpr std::uint8_t kLightIndex = 0xFE;

        // ---- What is known about the plugins ----

        // Plugins that never share: the game's own files, and
        // - DynDOLOD's: its DLL has record numbers of them, and no file names these numbers together with the plugin;
        // - NPC Spell Variance's: it makes spells while playing, and counts their numbers up from 800 in this plugin;
        // - Terrors of the Void's: it asks for the FormID of number 0 and adds its record numbers to that.
        constexpr const char* kNeverShare[] = {"skyrim.esm", "update.esm", "dawnguard.esm", "hearthfires.esm", "dragonborn.esm",
            "skyrimvr.esm", "dyndolod.esm", "dyndolod.esp", "nsv spell copies.esp", "terrorsofthevoid.esp"};

        // Dynamic Persistent Forms makes records in its plugins while playing. There can be several: "DPF 1.esp" and so on
        bool NeverShares(const std::string& name) {
            return std::ranges::contains(kNeverShare, name) || (name.starts_with("dpf") && name.ends_with(".esp"));
        }

        // A plugin that shares an index
        struct Sharer {
            RE::TESFile* file;
            bool light;           // the file is a light plugin
            std::uint32_t index;  // the shared index, by its number in the map
            std::uint8_t place = 0;           // the game's index for it
            std::vector<Shared::Run> runs{};  // the numbers that its records have, by the raw FormID
            std::string name{};               // the file's name. The game can delete file itself
        };
        // A run of numbers in a shared index, and whose records have them. The plugin is null when it is not active
        struct Part {
            Shared::Run run;
            const Sharer* plugin;
        };
        struct Index {
            RE::TESFile* file = nullptr;  // the entry in the plugin list that stands for it
            std::uint8_t place = 0;       // the game's index for it
            std::vector<Part> parts{};    // by number: see Arrange
            std::array<std::uint32_t, 4097> from{};  // for a faster search: the first part that begins at or after each 4,096th number
        };

        Settings settings;
        Shared::Map map;
        std::unordered_map<const RE::TESFile*, Sharer> sharers;  // every plugin that shares
        std::unordered_set<const RE::TESFile*> namedPlugins;  // plugins that settings, scripts or DLLs name, and those that never share
        std::map<std::uint32_t, Index> sharedIndexes;  // shared ones, by their number in the map
        std::array<const Index*, 0x100> sharedAt{};  // the same by the game's index; null: not a shared one
        std::vector<std::pair<std::uint32_t, const RE::TESFile*>> renumbered;  // every record with another number, by its raw FormID
        bool planned = false;  // Plan has run for this load of the plugin list

        // The user wants to remove Index Mapper NG, and has put this file there. Nothing shares an index any more. Older saves still have
        // FormIDs of the shared indexes: these are read with the map once more, and the next save is one without them
        constexpr const char* kRemove = "Data/SKSE/Plugins/IndexMapperNG-remove.txt";
        std::map<std::uint32_t, Index> formerIndexes;  // the shared indexes of before. Their entries are in none of the game's lists
        std::map<std::string, Sharer> formerSharers;   // all active plugins, by name in small letters

        // The game's list of all plugin files. Its first node is a part of the TESDataHandler
        struct Node {
            RE::TESFile* file;
            Node* next;
        };
        Node* Files() { return reinterpret_cast<Node*>(&RE::TESDataHandler::GetSingleton()->files); }

        // Thrown instead of stopping the game when nothing has to share and nothing did before: the game starts without sharing then
        struct NothingToShare {
            std::string why;
        };
        bool mayGoOn = false;
        // Stops the game with a message
        [[noreturn]] void Stop(const std::string& why) {
            if (mayGoOn) throw NothingToShare{why};
            SKSE::stl::report_and_fail(why);
        }

        // What a plugin shares; null: it does not
        const Sharer* Of(const RE::TESFile* file) {
            if (!sharedAt[file->compileIndex]) return nullptr;
            while (file->threadSafeParent) file = file->threadSafeParent;  // threads that load something have copies of a file's entry
            const auto found = sharers.find(file);
            return found == sharers.end() ? nullptr : &found->second;
        }

        // Once an index has all its parts: puts them in the order that Find needs
        void Arrange(Index& index) {
            std::ranges::sort(index.parts, {}, [](const Part& part) { return part.run.first; });
            for (std::uint32_t part = 0, block = 0; block < index.from.size(); ++block) {
                while (part < index.parts.size() && index.parts[part].run.first < block << 12) ++part;
                index.from[block] = part;
            }
        }
        // The part that has this number; null: no record has it
        const Part* Find(const Index& index, std::uint32_t number) {
            const auto after =
                std::upper_bound(index.parts.begin() + index.from[number >> 12], index.parts.begin() + index.from[(number >> 12) + 1],
                    number, [](std::uint32_t one, const Part& part) { return one < part.run.first; });
            if (after == index.parts.begin()) return nullptr;
            const Part& part = *std::prev(after);
            return number - part.run.first < part.run.size ? &part : nullptr;
        }
        // The same for a whole FormID; null too when its index is not a shared one
        const Part* Find(std::uint32_t formID) {
            const Index* index = sharedAt[formID >> 24];
            return index ? Find(*index, formID & 0xFFFFFF) : nullptr;
        }

        // ---- Where the game's code is ----

        // Another DLL can have replaced a function of the game that is replaced here too. Its function goes on answering for every plugin
        // that does not share
        template <class Function>
        struct Replaced {
            Function* function = nullptr;
            // Finds that function by the jump at the entry (E9, or FF 25 with the address in memory). It stays null for the game's own code
            void Take(std::uintptr_t at) {
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(at);
                std::int32_t distance = 0;
                std::memcpy(&distance, bytes + (bytes[0] == 0xE9 ? 1 : 2), sizeof(distance));
                if (bytes[0] == 0xE9) function = reinterpret_cast<Function*>(at + 5 + distance);
                if (bytes[0] == 0xFF && bytes[1] == 0x25) function = *reinterpret_cast<Function**>(at + 6 + distance);
            }
        };
        Replaced<void(const RE::TESFile*, std::uint32_t*)> toRuntimeBefore;
        Replaced<void(std::uint32_t*, const RE::TESFile*)> ofRecordBefore;
        Replaced<bool(const RE::TESForm*, std::uint32_t)> matchesBefore;
        template <int Shift>
        Replaced<std::uint32_t(const RE::TESObjectCELL*)> cellLabelBefore;

        // An address in the game: an Address Library id and an offset from there. Each was read in the file of its game version, none was
        // taken over from another version. A version that is not listed can differ in any of them: Index Mapper NG is off there
        struct Spot {
            std::uint64_t id = 0;  // 0: the offset is from the start of the game's file, as for Skyrim VR
            std::int32_t offset = 0;
            constexpr Spot() = default;
            constexpr Spot(std::uint64_t id, std::int32_t offset = 0) : id(id), offset(offset) {}
            // 0: this game version has no such place
            std::uintptr_t address() const { return id || offset ? (id ? REL::ID(id).address() : REL::Module::get().base()) + offset : 0; }
        };
        // Machine code that is at such a place, or is to be written there
        struct Bytes {
            std::array<std::uint8_t, 18> data;
            std::uint8_t size;  // how many of them count
        };
        // The places in Game::calls
        enum Call : std::size_t {
            kResolveMasters,
            kAddFile,
            kFinish,
            kNames,  // eight places: four times a call of FirstFile and one of Format behind it
            kFromSave = 11,
            kUpdateTrees,
            kFindName,  // in Skyrim VR: LoadNames
            kCalls
        };
        // The places in Game::late
        enum LateCall : std::size_t {
            kBranchQuest,  // the quest of a dialogue branch
            kCellWorld,    // the world of a cell that is looked for by name
            kOfficial,     // whether a plugin is the game's or a creation
            kConsoleCells,  // the console's list of cells
            kUniqueNPC,     // a person that a plugin takes out of a location
            kSameOrder,     // two calls: whether a save has the plugins in the game's order
            kTriedPair = 7,  // two ingredients that were tried together
            kLateCalls
        };
        // Everything that is called or changed in one version of the game
        struct Game {
            // Whole functions
            Spot toRuntime;  // turns a raw FormID, as in a plugin file, into the one in the game
            Spot matches;    // whether a FormID is the one in the label of a group in a plugin file
            Spot block;      // the label of the block that a cell is in
            Spot subBlock;   // and of the sub-block
            Spot fromSave;   // turns a FormID of a save into the one of now
            Spot construct;  // the constructor of a file's entry
            std::uint8_t cellData;  // the offset in a cell of the pointer to its coordinates
            // The function that reads the header of a record. It makes the FormID with a copy of toRuntime of its own, or calls that
            Spot header;
            Bytes headerCode;       // what is there
            Bytes headerFiles;      // instructions that put the file that owns the record into rcx and the file that is read into rdx
            std::uint8_t headerOn;  // how far behind header the code goes on once the FormID is made
            // The game takes a full plugin's numbers 1 to 7FF for records of its own, in that place too.
            // Backported Extended ESL Support (BEES) changes that
            bool reserves;
            Spot flags;                // where the game has read a file's header
            Bytes flagsCode;           // the instructions that are there
            std::uint8_t flagsLength;  // so many bytes of them, five or more, are moved out of the way for a call
            std::array<Spot, kCalls> calls;
            std::array<Spot, 4> moved;  // calls that ask for the plugin of a reference in a save that is not loaded: PluginOf
            // mov eax, [the converted number]: in the links of a dialogue line, the packages of an NPC and the grass of a land texture
            std::array<Spot, 3> loops;
            // and ebp, FFFFFFh; and eax, FFFFFFh: where a reference is looked for in a cell's part of a plugin file
            std::array<Spot, 2> masks;
            // Calls where something small is wrong without the change. The game goes on without them
            std::array<Spot, kLateCalls> late;
        };
        // Skyrim VR has no Address Library ids here: an offset from the start of its file
        constexpr Spot At(std::int32_t offset) { return {0, offset}; }

        // 1.6.1170, 1.6.1179 and 1.7.104. All have the same code in these places. In 1.7.104 four of the offsets differ: see Install
        constexpr Game kNow{
            .toRuntime = 14003,
            .matches = 14665,
            .block = 18885,
            .subBlock = 18886,
            .fromSave = 35596,
            .construct = 441548,
            .cellData = 0x68,
            .header = {14033, 0x153},
            .headerCode = {{0x88, 0x83, 0x93, 0x02, 0x00, 0x00, 0x8B, 0x87, 0x38, 0x04, 0x00, 0x00, 0xC1, 0xE8, 0x09, 0xA8, 0x01}, 17},
            .headerFiles = {{0x48, 0x8B, 0xCF, 0x48, 0x8B, 0xD3}, 6},  // mov rcx, rdi; mov rdx, rbx
            .headerOn = 0x5F,
            .reserves = false,
            .flags = {13936, 0x430},
            .flagsCode = {{0x8B, 0x8F, 0x84, 0x02, 0x00, 0x00, 0x85, 0xC9}, 8},  // mov ecx, [rdi+284h]; test ecx, ecx
            .flagsLength = 6,
            .calls = {{{13753, 0xFF}, {13753, 0x18F}, {13753, 0x363}, {25495, 0x142}, {25495, 0x186}, {25502, 0x172}, {25502, 0x1BB},
                {24708, 0x60}, {24708, 0x9E}, {24726, 0x50}, {24726, 0xA0}, {35596, 0x4E}, {31838, 0x1B1}, {442571, 0xE9}}},
            .moved = {{{15152, -0x9D6}, {15152, -0x87D}, {15152, -0x6CE}, {15152, -0x59A}}},
            .loops = {{{25598, 0x1FD}, {29787, 0x103}, {18843, 0xCD}}},
            .masks = {{{19102, 0x8D}, {19102, 0xAD}}},
            .late = {{{23520, 0x30}, {13846, 0x109}, {13798, 0x54}, {22839, 0xA30}, {18353, 0x90A}, {442571, 0x4AD}, {35600, 0x16E},
                {11237, 0x53}}},
        };
        // 1.6.640
        constexpr Game k640{
            .toRuntime = 14003,
            .matches = 14665,
            .block = 18885,
            .subBlock = 18886,
            .fromSave = 35596,
            .construct = 13927,
            .cellData = 0x68,
            .header = {14033, 0x144},
            .headerCode =
                {{0xC6, 0x83, 0x93, 0x02, 0x00, 0x00, 0x00, 0x8B, 0x81, 0x38, 0x04, 0x00, 0x00, 0xC1, 0xE8, 0x09, 0xA8, 0x01}, 18},
            .headerFiles = {{0x48, 0x8B, 0xD3}, 3},  // mov rdx, rbx. rcx has the owner already
            .headerOn = 0x6A,
            .reserves = true,
            .flags = {13936, 0x430},
            .flagsCode = kNow.flagsCode,
            .flagsLength = 6,
            .calls = {{{13753, 0xFF}, {13753, 0x18F}, {13753, 0x363}, {25495, 0x142}, {25495, 0x186}, {25502, 0x172}, {25502, 0x1BB},
                {24708, 0x60}, {24708, 0x9E}, {24726, 0x50}, {24726, 0xA0}, {35596, 0x4E}, {31838, 0x1B1}, {35603, 0xD9}}},
            .moved = kNow.moved,
            .loops = kNow.loops,
            .masks = kNow.masks,
            .late = {{{23520, 0x30}, {13846, 0x109}, {13798, 0x54}, {}, {18353, 0x90A}, {}, {}, {11237, 0x53}}},
        };
        // 1.5.97
        constexpr Game k597{
            .toRuntime = 13915,
            .matches = 14507,
            .block = 18454,
            .subBlock = 18455,
            .fromSave = 34673,
            .construct = 13852,
            .cellData = 0x60,
            .header = {13935, 0x141},
            .headerCode = {{0x48, 0x8D, 0x97, 0x90, 0x02, 0x00, 0x00, 0xE8}, 8},  // lea rdx, [rdi+290h]; call
            .headerFiles = {{0x48, 0x8B, 0xD7}, 3},                               // mov rdx, rdi. rcx has the owner already
            .headerOn = 0x28,
            .reserves = true,
            .flags = {13860, 0x560},
            .flagsCode = {{0x83, 0xBF, 0x84, 0x02, 0x00, 0x00, 0x00, 0x75, 0x1B}, 9},  // cmp dword ptr [rdi+284h], 0; jne
            .flagsLength = 7,
            // The names of voice lines are made in one place only
            .calls = {{{13645, 0xF5}, {13645, 0x17E}, {13645, 0x341}, {24989, 0x60}, {24989, 0xA1}, {}, {}, {24204, 0x60}, {24204, 0x9E},
                {24222, 0x50}, {24222, 0xA0}, {34673, 0x4E}, {31051, 0x1C1}, {34680, 0xD9}}},
            .moved = {{{14971, -0x7C5}, {14971, -0x5E8}}},
            .loops = {{{25059, 0x1B1}, {28986, 0x101}, {18412, 0xCB}}},
            .masks = {{{18630, 0x98}, {18630, 0xC0}}},
            .late = {{{23064, 0x2E}, {13730, 0x108}, {13684, 0x64}, {}, {17949, 0xA28}, {}, {}, {11124, 0x81}}},
        };
        // Skyrim VR 1.4.15 with SkyrimVRESL. That gives the game light plugins and the lists of plugins that Special Edition has, and
        // writes jumps into the game for it. Its changes and these are beside each other. This game has the code of toRuntime in six
        // places, each time written out: the one here is the function for the FormIDs inside of records, which SkyrimVRESL has replaced
        // already
        constexpr Game kVR{
            .toRuntime = At(0x1A5510),
            .matches = At(0x1A5310),
            .block = At(0x271D80),
            .subBlock = At(0x271DE0),
            .fromSave = {},
            .construct = At(0x189CF0),
            .cellData = 0x60,
            .header = At(0x18EBD7),
            .headerCode = {{0x3B, 0x05, 0x53, 0x0D, 0xCE, 0x01, 0x0F, 0x84, 0x85, 0x00, 0x00, 0x00}, 12},
            .headerFiles = {},
            .headerOn = 0,
            .reserves = false,
            .flags = At(0x18B3B0),
            .flagsCode = k597.flagsCode,
            .flagsLength = 7,
            // The names of files are formatted in five places, each with one call: Print
            .calls = {{At(0x17F0F7), At(0x17F186), At(0x17F31B), At(0x36FBFA), At(0x36FCAF), At(0x372BB7), At(0x372CAE), At(0x39D704),
                {}, {}, {}, At(0x581711), At(0x4C48F1), At(0x584A1A)}},
            .moved = {{At(0x1B9CB6), At(0x1B9ED1)}},
            .loops = {{At(0x3A1A11), At(0x4507A1), At(0x26F98B)}},
            .masks = {{At(0x27B938), At(0x27B960)}},
            .late = {{At(0x33E23E), {}, {}, {}, At(0x2530D8), {}, {}, At(0x10FB71)}},
        };
        const Game* game = nullptr;  // the one that runs

        RE::TESFileCollection* vrLists = nullptr;  // Skyrim VR: SkyrimVRESL's lists of plugins. Null in the other versions
        // SkyrimVRESL loads some plugins without an index: those that have no records of their own
        bool Overlay(const RE::TESFile* file) { return vrLists && file->recordFlags.underlying() >> 20 & 1; }

        // ---- FormIDs of plugin files ----

        // A FormID that no record has: those that the game makes while playing begin at FF000800. 0 would be wrong for a record that is
        // missing: the game takes that for "none was chosen"
        constexpr std::uint32_t kMissing = 0xFF000001;

        // Turns a raw FormID into the one in the game. file: the plugin that owns the record, so that the first byte of the raw FormID does
        // not count. This replaces the game's function: both branches of that are at the end here
        void ToRuntime(const RE::TESFile* file, std::uint32_t* formID) {
            std::uint32_t raw = *formID & 0xFFFFFF;
            if (const Sharer* plugin = Of(file)) {
                if (plugin->light) raw &= 0xFFF;
                const std::uint32_t top = std::uint32_t{plugin->place} << 24;
                const auto after = std::ranges::upper_bound(plugin->runs, raw, {}, &Shared::Run::raw);
                const Shared::Run* run = after == plugin->runs.begin() ? nullptr : &*std::prev(after);
                if (run && raw - run->raw < run->size) *formID = top | (run->first + (raw - run->raw));
                // Else the plugin has no such record: this must not lead to another plugin's
                else *formID = Find(top | raw) ? kMissing : top | raw;
            } else if (toRuntimeBefore.function) {
                toRuntimeBefore.function(file, formID);
            } else if (file->IsLight()) {
                *formID = 0xFE000000 | std::uint32_t{file->smallFileCompileIndex} << 12 | (raw & 0xFFF);
            } else {
                *formID = std::uint32_t{file->compileIndex} << 24 | raw;
            }
        }

        // The same for the record whose header is read. Before 1.6.1126 the game takes the numbers below 800 of full plugins for records of
        // its own: that stays as it is
        void FromHeader(const RE::TESFile* owner, RE::TESFile* file) {
            std::uint32_t& formID = file->currentform.formID;
            const std::uint32_t raw = formID & 0xFFFFFF;
            ToRuntime(owner, &formID);
            if (!game->reserves) return;
            const Sharer* sharer = Of(owner);
            if (sharer && sharer->light) return;
            const std::uint32_t number = sharer ? raw : formID & 0xFFFFFF;
            if (number && number < 0x800) formID = number;
        }

        // The plugin that owns a record, from a raw FormID in a file: the first byte is the place among the file's masters, or behind them
        // for the file itself
        const RE::TESFile* OwnerIn(const RE::TESFile* file, std::uint32_t raw) {
            const RE::TESFile* master = file->masterPtrs && raw >> 24 < file->masterCount ? file->masterPtrs[raw >> 24] : nullptr;
            return master ? master : file;
        }

        // The other way: the last six digits that a FormID has in the plugin file
        std::uint32_t Raw(std::uint32_t formID) {
            const Part* part = Find(formID);
            return part ? part->run.raw + ((formID & 0xFFFFFF) - part->run.first) : formID & 0xFFFFFF;
        }

        // ---- Which plugins share ----

        // The records that belong to a plugin, sorted by raw FormID. Another plugin's file can have some that this one's does not
        struct Records {
            std::vector<std::uint32_t> named{};   // other files ask for these by number: they are to keep it
            std::vector<std::uint32_t> others{};
            std::vector<std::uint32_t> placed{};  // in cells and topics: hardly ever asked for by number
        };

        // An active plugin while it is decided who shares
        struct Plugin {
            RE::TESFile* file;
            std::string name;
            bool light;
            std::size_t own = 0;  // how many records its file has that belong to it
            std::optional<Shared::Contents> contents{};
            bool candidate = false;  // it shares already, or may. Only then the two below are filled
            Named::Plugin wants{};   // what other files say about it
            Records records{};
        };

        void CheckGame();
        void InstallRecordHooks();
        // The name of a shared index's entry. The game writes it into every save, so it says which map the save needs: the map's id, how
        // many claims it had, and their check sum
        std::string IndexName(std::uint32_t index, std::size_t count) {
            return std::format("IndexMapperNG {:08X} {} {} {:016X}.esm", map.Id(), index, count, map.Sum(count));
        }

        // Reads the map. When it is missing, damaged or older than the saves, it is restored from the co-saves beside it: each of them has
        // the map. Stops the game when a damaged map cannot be restored: a new one would make every save unusable
        void LoadMap(const std::filesystem::path& path) {
            std::error_code error;
            const bool exists = std::filesystem::exists(path, error);
            const bool whole = exists && map.Load(path);
            bool unread = false;  // there is a co-save that cannot be read
            const bool restored = !error && map.Restore(path.parent_path(), whole, unread);
            // That one may have the newest map. With an older map its save would miss plugins
            if (!whole && unread)
                Stop(std::format(
                    "{} is missing or damaged, and a co-save (.skse) beside it cannot be read. If your saves are in a cloud folder, make "
                    "them available offline and start again.",
                    path.string()));
            if (restored) {
                SKSE::log::warn("{} was {}: restored from the saves beside it", path.string(),
                    whole    ? "older than the saves"
                    : exists ? "damaged"
                             : "missing");
                if (exists && !whole) {  // kept: it may have claims the restored one lacks
                    auto kept = path;
                    kept += std::format(".damaged-{:X}", std::random_device{}());
                    std::filesystem::rename(path, kept, error);
                    if (error) Stop(std::format("{} is damaged or in use, and cannot be renamed.", path.string()));
                }
                if (!map.Save(path)) Stop(std::format("{} cannot be written.", path.string()));
            } else if (exists) {
                if (!whole)
                    Stop(std::format(
                        "{} is damaged. It holds which plugins share an index, and the saves beside it need it. "
                        "Restore it from a backup: saves newer than the backup are then reported as missing plugins.",
                        path.string()));
            } else if (error) {
                Stop(std::format("{} cannot be read.", path.string()));
            } else {
                // A new map. The id is a part of the names in IndexName, so that a save never takes another map for its own
                map.Clear(std::random_device{}());
            }
        }

        // Fills Plugin::records of the candidates. Every active plugin's file can have records that belong to one of them
        void Gather(std::vector<Plugin>& plugins) {
            using Raw = std::pair<std::uint32_t, bool>;
            std::map<std::string, std::vector<Raw>> all;
            for (const Plugin& plugin : plugins)
                if (plugin.candidate) all[plugin.name];
            for (const Plugin& plugin : plugins) {
                std::vector<std::vector<Raw>*> owners;
                for (const std::string& master : plugin.contents->masters) {
                    const auto found = all.find(Shared::Lower(master));
                    owners.push_back(found == all.end() ? nullptr : &found->second);
                }
                const auto own = all.find(plugin.name);
                for (const auto& record : plugin.contents->records) {
                    auto* owner = record.formID >> 24 < owners.size() ? owners[record.formID >> 24]
                                  : own == all.end()                  ? nullptr
                                                                      : &own->second;
                    if (owner) owner->emplace_back(record.formID & 0xFFFFFF, record.placed);
                }
            }
            std::for_each(std::execution::par, plugins.begin(), plugins.end(), [&](Plugin& plugin) {
                if (!plugin.candidate) return;
                auto& raws = all.find(plugin.name)->second;
                if (plugin.light)
                    for (auto& raw : raws) raw.first &= 0xFFF;
                std::ranges::sort(raws);
                raws.erase(std::ranges::unique(raws, {}, &Raw::first).begin(), raws.end());
                Records& out = plugin.records;
                for (const auto& [raw, placed] : raws)
                    (raw && (!plugin.wants.dlls.empty() || plugin.wants.Has(raw)) ? out.named
                        : placed                                                  ? out.placed
                                                                                  : out.others)
                        .push_back(raw);
            });
        }

        // Reads all plugin files, and all other files for what they say about the plugins. Fills everything in Plugin
        void ReadAll(std::vector<Plugin>& plugins) {
            std::for_each(std::execution::par, plugins.begin(), plugins.end(), [](Plugin& plugin) {
                Shared::Contents contents;
                if (!Shared::Read(std::filesystem::path(plugin.file->path) / plugin.file->fileName, contents)) return;
                plugin.own = std::ranges::count_if(
                    contents.records, [&](const auto& record) { return record.formID >> 24 >= contents.masters.size(); });
                plugin.contents = std::move(contents);
            });
            const auto never = [](const Plugin& plugin) {
                return NeverShares(plugin.name) || std::ranges::contains(settings.keep, plugin.name);
            };
            std::set<std::string, std::less<>> candidates;
            for (Plugin& plugin : plugins) {
                if (!plugin.contents) Stop(std::format("{} cannot be read.", plugin.file->fileName));
                plugin.candidate = map.Index(plugin.name) || (!never(plugin) && !Overlay(plugin.file));
                if (plugin.candidate) candidates.insert(plugin.name);
            }
            auto named = Named::Find(candidates);
            const auto aloneByDll = Redirect::OwnIndexes();  // plugins that DLLs ask an index of their own for
            for (Plugin& plugin : plugins) {
                Named::Plugin& wants = plugin.wants;
                if (plugin.candidate) {
                    wants = std::move(named.find(plugin.name)->second);
                    wants.alone |= never(plugin) || aloneByDll.contains(plugin.name);
                }
                if (!plugin.candidate || !wants.dlls.empty() || wants.rule || wants.set) namedPlugins.insert(plugin.file);
            }
            Gather(plugins);
        }

        // Chooses which plugins share which index, and claims numbers for their records in the map. A plugin that shares since before stays
        // on its index (Stay), unless its records are asked for by numbers that they do not have there: then it goes to another index, and
        // older saves still find it on the first one. After that the plugins that do not share yet are put together, on as few or as many
        // indexes as it takes for every record to keep its number (Join)
        struct Planner {
            const std::vector<Plugin>& plugins;
            std::uint32_t full, light;  // how many have an index or slot of their own
            std::uint32_t sharing = 0;
            std::set<std::string, std::less<>> present{};  // the names of these plugins
            std::set<std::uint32_t> single{};  // shared indexes that only one plugin may be on, as it needs an index of its own
            bool anyway = false;               // plugins may join where records asked for by number get another one: the map answers

            void Run() {
                for (const Plugin& plugin : plugins) present.insert(plugin.name);
                // First with plugins on another index where their records are asked for by number. When that takes more indexes than there
                // are, once more with those plugins where they are: there the map answers for such records
                const Shared::Map start = map;
                for (const bool moves : {true, false}) {
                    map = start;
                    Stay(moves);
                    if (Join(moves && map.All().size() != start.All().size())) return;
                    DETAIL("  no room for that: those moved for records asked for by number stay where they were");
                }
            }

            // How many of the plugin's records would need another number on that index: of those asked for by number, and of the others
            static std::pair<std::size_t, std::size_t> Clashes(const Shared::Map& in, const Plugin& plugin, std::uint32_t index) {
                const Records& own = plugin.records;
                return {in.Clashes(plugin.name, index, own.named),
                    in.Clashes(plugin.name, index, own.others) + in.Clashes(plugin.name, index, own.placed)};
            }
            // The shared index where the fewest of the plugin's records need another number, and without anyway none that is asked for by number. Two
            // maps, as several plugins may join at once: in has the numbers that those before this one are asked for by, later has all of
            // their numbers
            std::optional<std::uint32_t> Best(
                const Shared::Map& in, const Shared::Map& later, const Plugin& plugin, const std::set<std::uint32_t>& all) const {
                std::optional<std::uint32_t> found;
                std::size_t fewest = 0;
                for (const std::uint32_t index : all) {
                    if (!anyway && Clashes(in, plugin, index).first) continue;
                    const auto [fixed, others] = Clashes(later, plugin, index);
                    const std::size_t moved = fixed + others;
                    if (found && moved >= fewest) continue;
                    found = index;
                    fewest = moved;
                    if (!moved) break;
                }
                return found;
            }
            // Claims numbers for plugins that have got their index. First for all records asked for by number, last for those hardly ever
            // asked for
            static void Claim(const std::vector<std::pair<const Plugin*, std::uint32_t>>& where) {
                for (const auto part : {&Records::named, &Records::others, &Records::placed})
                    for (const auto& [plugin, index] : where)
                        if (!map.Add(plugin->name, index, plugin->records.*part, part == &Records::placed))
                            Stop("There is no room for more plugins in a shared index.");
            }

            // The shared indexes that are needed: also those that a plugin was on before it went to another one, as older saves have its
            // records there
            std::set<std::uint32_t> Used() const {
                std::set<std::uint32_t> now;
                for (const Shared::Claim& claimed : map.All())
                    if (present.contains(claimed.name)) now.insert(claimed.index);
                return now;
            }
            // Whether other active plugins than this one have numbers on that index
            bool Crowded(const std::string& name, std::uint32_t index) const {
                return std::ranges::any_of(map.All(),
                    [&](const Shared::Claim& other) { return other.index == index && other.name != name && present.contains(other.name); });
            }
            // Those of the indexes that more plugins may come to
            std::set<std::uint32_t> Open(std::set<std::uint32_t> all) const {
                std::erase_if(all, [&](std::uint32_t index) { return single.contains(index); });
                return all;
            }

            // The plugins that share since before. moves: those whose records are asked for by number go where they have these numbers
            void Stay(bool moves) {
                // What a plugin had for itself stays closed, also when it is not active or not alone any more: saves can have records there
                // that a DLL made for it, which the map does not know. A claim with a * before the plugin's name says so
                single.clear();
                for (const Shared::Claim& claimed : map.All())
                    if (claimed.name.starts_with('*')) single.insert(claimed.index);
                for (const Plugin& plugin : plugins)
                    if (const auto index = map.Index(plugin.name); index && plugin.wants.alone && !Crowded(plugin.name, *index))
                        single.insert(*index);
                sharing = 0;
                std::vector<std::pair<const Plugin*, std::uint32_t>> where;
                for (const Plugin& plugin : plugins) {
                    auto index = map.Index(plugin.name);
                    if (!index) continue;
                    ++sharing;
                    // After an update, or with new settings of another mod, a record can be asked for by a number that it does not have
                    const bool lone = plugin.wants.alone;  // it needs an index of its own, which can also be new since the last start
                    const auto [askedForm, unasked] = Clashes(map, plugin, *index);
                    // Everybody else leaves an index that a plugin has for itself, as when they come back after it got that
                    const bool own = map.Index("*" + plugin.name) == index;
                    const bool shut = std::ranges::any_of(map.All(), [&](const Shared::Claim& other) {
                        return other.index == *index && other.name.starts_with('*') && other.name != "*" + plugin.name;
                    });
                    const bool leaves = (lone && (unasked || (Crowded(plugin.name, *index) && !own))) || shut;
                    const auto stays = [&] {
                        if (!askedForm) return;
                        DETAIL("  {}: stays, although files ask for records by number that have another one: the map answers",
                            plugin.file->fileName);
                    };
                    if (!leaves && !moves) stays();
                    if (leaves || (moves && askedForm)) {
                        const auto all = Used();
                        index = lone ? std::nullopt : Best(map, map, plugin, Open(all));
                        for (std::uint32_t next = 0; !index && next < 0x100; ++next)
                            if (const auto [fixed, others] = Clashes(map, plugin, next);
                                !all.contains(next) && !single.contains(next) && !fixed && !(lone && others))
                                index = next;
                        if (!index && lone) Stop("There is no room for more plugins in a shared index.");
                        if (index) {
                            DETAIL("  {}: to another shared index, {}", plugin.file->fileName,
                                lone   ? "without others, for a script, a DLL or Keep"
                                : shut ? "as another plugin has the old one for itself"
                                       : "for records asked for by number");
                            Claim({{&plugin, *index}});
                        } else {
                            index = map.Index(plugin.name);  // no room
                            stays();
                        }
                    }
                    if (lone) {
                        single.insert(*index);
                        map.Add("*" + plugin.name, *index, {}, false);
                    }
                    where.emplace_back(&plugin, *index);
                }
                Claim(where);  // for records that are new since the last start
            }

            // Tries to put these plugins on the indexes in all. The result is the map with them, and how many of their records have another
            // number there. Null: they do not fit
            std::optional<std::pair<Shared::Map, std::size_t>> Together(
                const std::vector<const Plugin*>& joining, const std::set<std::uint32_t>& all) const {
                Shared::Map with = map, later = map;
                for (const Plugin* plugin : joining) {
                    const auto index = Best(with, later, *plugin, all);
                    // Only the numbers it is asked for by are claimed now. Its other records could take numbers that a later plugin is
                    // asked for by
                    const Records& own = plugin->records;
                    if (!index || !with.Add(plugin->name, *index, own.named, false)) return std::nullopt;
                    for (const auto* raws : {&own.named, &own.others, &own.placed})
                        if (!later.Add(plugin->name, *index, *raws, false)) return std::nullopt;
                }
                std::size_t moved = 0;
                for (const auto part : {&Records::others, &Records::placed})
                    for (const Plugin* plugin : joining) {
                        const std::uint32_t index = *with.Index(plugin->name);
                        moved += with.Clashes(plugin->name, index, plugin->records.*part);
                        if (!with.Add(plugin->name, index, plugin->records.*part, part == &Records::placed)) return std::nullopt;
                    }
                return std::pair(std::move(with), moved);
            }

            // The plugins that share from now on. The answer is false when they do not fit and again is set: Run tries once more then
            bool Join(bool again) {
                std::vector<const Plugin*> others;
                for (const Plugin& plugin : plugins)
                    if (plugin.candidate && !map.Index(plugin.name)) others.push_back(&plugin);
                // The first ones share first: those that nothing names, and of these the ones with the fewest records. There is the least
                // in them that any code can look for. Those that a DLL names and the big ones keep an index of their own as long as
                // there is room for that, and those with a record numbered 0, as some patchers make: it would need another number
                const auto keeps = [](const Plugin* plugin) {
                    const Records& own = plugin->records;
                    return !plugin->wants.dlls.empty() || plugin->own > 0x1000 ||
                           std::ranges::any_of(std::array{&own.named, &own.others, &own.placed},
                               [](const auto* numbers) { return std::ranges::contains(*numbers, 0U); });
                };
                std::ranges::sort(others, {}, [&](const Plugin* plugin) {
                    const Named::Plugin& wants = plugin->wants;
                    return std::tuple(keeps(plugin), !wants.dlls.empty() ? 3 : wants.rule ? 2 : wants.set ? 1 : 0, plugin->own, plugin->name);
                });
                std::vector<const Plugin*> fulls, lights;
                for (const Plugin* plugin : others)
                    if (plugin->wants.alone)
                        DETAIL("  {}: keeps an index of its own, for a script or DLL that needs it", plugin->file->fileName);
                    else if (!plugin->light) fulls.push_back(plugin);
                    else if (!plugin->wants.spelledOut) lights.push_back(plugin);
                const std::uint32_t tooMany = std::max(light, settings.maxLight) - settings.maxLight;
                if (tooMany > lights.size())
                    Stop(std::format(
                        "{} light plugins too many are active: settings of other mods have a whole FormID of the others. Deactivate or "
                        "merge some.",
                        tooMany - lights.size()));
                lights.resize(tooMany);

                // Tries with the shared indexes that there are, then with one more, two, four and so on, until every record keeps its
                // number. When some do not, more indexes are only taken if at most half as many of these records are left then. Full
                // plugins that need not share do so only with settings.always
                const auto active = Used();
                const auto shared = static_cast<std::uint32_t>(active.size());
                const auto want = static_cast<std::uint32_t>(std::ranges::count_if(fulls, [&](const Plugin* plugin) { return !keeps(plugin); }));
                if (full + shared <= settings.maxFull && lights.empty() && (!settings.always || !want)) return true;
#ifdef INDEXMAPPER_VERIFY
                for (const Plugin* plugin : fulls)
                    SKSE::log::info("rule: {} {} records, {}{}{}{}", keeps(plugin) ? "own  " : "share", plugin->own, plugin->name,
                        plugin->wants.dlls.empty() ? "" : ", a DLL names it", plugin->wants.rule ? ", a rule" : "", plugin->wants.set ? ", settings or a script" : "");
#endif
                std::optional<Shared::Map> chosen;
                std::vector<const Plugin*> joined;
                std::size_t fewest = 0;
                // So many more shared indexes there can be when all full plugins that can share do
                const auto most =
                    std::int64_t{settings.maxFull} - shared - std::max<std::int64_t>(0, std::int64_t{full} - std::ssize(fulls));
                // 16 indexes stay free if possible, for plugins that are added later and need one of their own. Those that keep theirs do
                // not give way so that fewer records of the others get another number, only when nothing fits
                const auto own = std::int64_t{settings.maxFull} + want - full - shared;  // so many more until one of those has to share
                const auto enough = std::max<std::int64_t>(std::min(most, own) - 16, 0);
                const auto after = [&](std::int64_t more) {
                    if (more < enough) return std::min(more ? more * 2 : 1, enough);
                    if (more < own) return own;
                    // From here on ever more of those that keep theirs give way
                    return more < most ? std::min(most, more + std::max<std::int64_t>(more - std::max<std::int64_t>(own, 0), 1)) : most + 1;
                };
                for (std::int64_t more = !shared; more <= most && (more <= enough || !chosen); more = after(more)) {
                    const auto total = static_cast<std::uint32_t>(full + shared + more);
                    const auto leave = std::min(static_cast<std::uint32_t>(fulls.size()),
                        std::max(settings.always ? want : 0U, total - std::min(total, settings.maxFull)));
                    std::set<std::uint32_t> all = active;
                    for (std::uint32_t next = 0; std::ssize(all) < shared + more; ++next)
                        if (!single.contains(next)) all.insert(next);
                    std::vector<const Plugin*> joining(lights);
                    joining.insert(joining.end(), fulls.begin(), fulls.begin() + leave);
                    // The ones with the most records asked for by number choose their index first
                    std::ranges::stable_sort(joining, std::greater{}, [](const Plugin* plugin) {
                        const Records& own = plugin->records;
                        return std::pair(own.named.size(), own.others.size() + own.placed.size());
                    });
                    auto with = Together(joining, Open(std::move(all)));
                    if (!with) continue;
                    if (!chosen || with->second * 2 <= fewest) {
                        chosen = std::move(with->first);
                        joined = std::move(joining);
                        fewest = with->second;
                    }
                    if (!fewest) break;
                }
                if (!chosen) {
                    if (again) return false;
                    if (!anyway) {
                        anyway = true;
                        return Join(false);
                    }
                    Stop(std::format(
                        "The active plugins do not fit into {} indexes. {} full plugins cannot share one: settings, scripts or DLLs of "
                        "other mods need them as they are. Deactivate or merge some.",
                        settings.maxFull, full - fulls.size()));
                }
                map = std::move(*chosen);
                for (const Plugin* plugin : joined) {
                    --(plugin->light ? light : full);
                    ++sharing;
                }
                return true;
            }
        };

        // A plugin that has a shared index for itself owns every number there that nothing else has. A DLL may make records there that no
        // plugin file has: they are this plugin's, also in saves. This is not written into the map, which has only what plugin files have
        void GiveRest(Sharer& plugin, Index& index) {
            std::vector<std::pair<std::uint32_t, std::uint32_t>> taken;  // first and size, of numbers and also of raw FormIDs
            for (const auto& [run, whose] : index.parts) {
                taken.emplace_back(run.first, run.size);
                if (whose == &plugin) taken.emplace_back(run.raw, run.size);
            }
            taken.emplace_back(plugin.light ? 0x1000 : 0x1000000, 0);
            std::ranges::sort(taken);
            std::uint32_t next = 1;
            for (const auto& [first, size] : taken) {
                if (next < first) {
                    Shared::Run rest{};
                    rest.raw = rest.first = next;
                    rest.size = first - next;
                    index.parts.push_back({rest, &plugin});
                    plugin.runs.push_back(rest);
                }
                next = std::max(next, first + size);
                if (plugin.light && next > 0xFFF) break;
            }
        }

        // Instead of sharing, when the user wants to remove Index Mapper NG: every plugin has an index of its own, and formerly shared
        // indexes are only there to read older saves
        void Leave(const std::vector<Plugin>& plugins) {
            const auto light = std::ranges::count_if(plugins, &Plugin::light), full = std::ssize(plugins) - light;
            mayGoOn = map.All().empty() && full <= settings.maxFull && light <= settings.maxLight;
            if (mayGoOn) Stop("it is to be removed, and no plugin ever shared");
            if (full > settings.maxFull || light > settings.maxLight)
                Stop(std::format(
                    "To remove Index Mapper NG no more plugins can be active than the game allows by itself, {} full and {} light ones. "
                    "Now it is {} and {}. Deactivate some, or take {} away again.",
                    settings.maxFull, settings.maxLight, full, light, kRemove));
            // Mods that keep FormIDs in the co-save read them with their own code. Versions before 1.2.0 changed that, this one does not
            if (const auto dlls = Redirect::Unsupported(); !dlls.empty())
                Stop(std::format(
                    "To remove Index Mapper NG from this playthrough, use version 1.1.0: {} of your SKSE plugins, such as {}, could "
                    "lose what they have in your saves with this one. Nothing has been changed.",
                    dlls.size(), dlls.front()));
            CheckGame();
            if (const std::string problem = Redirect::Prepare(); !problem.empty()) Stop(problem);
            for (const Plugin& plugin : plugins)
                formerSharers[plugin.name] = {.file = plugin.file, .light = plugin.light, .index = 0, .name = plugin.file->fileName};
            for (const Shared::Claim& claimed : map.All()) {
                if (claimed.name.starts_with('*')) continue;
                const auto found = formerSharers.find(claimed.name);
                auto& parts = formerIndexes[claimed.index].parts;
                for (const Shared::Run& run : claimed.runs) parts.push_back({run, found == formerSharers.end() ? nullptr : &found->second});
                if (found == formerSharers.end())
                    SKSE::log::warn("{} is not active: what your saves have of it is gone once they are saved again", claimed.name);
            }
            std::map<std::uint32_t, std::set<const Sharer*>> onIndex;
            for (const auto& [name, plugin] : formerSharers)
                if (const auto number = map.Index(name)) onIndex[*number].insert(&plugin);
            for (auto& [number, index] : formerIndexes) {
                // The only active plugin on the index, if there is just one: another can have been there before. When none is on it now, the
                // only one that was. Parts without a plugin belong to plugins that are not active
                std::set<const Sharer*> ever;
                for (const Part& part : index.parts)
                    if (part.plugin) ever.insert(part.plugin);
                const auto& now = onIndex[number];
                if (const auto& of = now.empty() ? ever : now; of.size() == 1) GiveRest(const_cast<Sharer&>(**of.begin()), index);
                Arrange(index);
            }
            SKSE::log::info(
                "to be removed: no plugin shares an index. Load each save you want to keep and save it again: it does not need Index "
                "Mapper NG then");
        }

        // Fills plan, indexes and trees from the map
        void FillPlan(const std::vector<Plugin>& plugins) {
            std::unordered_map<std::string, Sharer*> byName;
            for (const Plugin& plugin : plugins)
                if (const auto index = map.Index(plugin.name)) {
                    byName[plugin.name] =
                        &(sharers[plugin.file] =
                                {.file = plugin.file, .light = plugin.light, .index = *index, .name = plugin.file->fileName});
                    sharedIndexes[*index];
                    plugin.file->recordFlags.reset(RE::TESFile::RecordFlag::kSmallFile);
                }
            for (const Shared::Claim& claimed : map.All()) {
                const auto found = byName.find(claimed.name);
                Sharer* plugin = found == byName.end() ? nullptr : found->second;
                if (plugin) sharedIndexes[claimed.index];
                if (const auto index = sharedIndexes.find(claimed.index); index != sharedIndexes.end())
                    for (const Shared::Run& run : claimed.runs) index->second.parts.push_back({run, plugin});
                if (!plugin || plugin->index != claimed.index) continue;
                plugin->runs.insert(plugin->runs.end(), claimed.runs.begin(), claimed.runs.end());
                for (const Shared::Run& run : claimed.runs)
                    for (std::uint32_t i = 0; run.first != run.raw && i < run.size; ++i) renumbered.emplace_back(run.raw + i, plugin->file);
            }
            for (const Plugin& plugin : plugins)
                if (const auto found = sharers.find(plugin.file);
                    found != sharers.end() && (plugin.wants.alone || map.Index("*" + plugin.name) == found->second.index) &&
                    std::ranges::count(sharers, found->second.index, [](const auto& one) { return one.second.index; }) == 1)
                    GiveRest(found->second, sharedIndexes.find(found->second.index)->second);
            for (auto& [number, index] : sharedIndexes) Arrange(index);
            for (auto& [file, plugin] : sharers) std::ranges::sort(plugin.runs, {}, &Shared::Run::raw);
            std::ranges::sort(renumbered);
            for (const Plugin& plugin : plugins)
                if (const auto found = sharers.find(plugin.file); found != sharers.end()) {
                    std::size_t other = 0;
                    for (const Shared::Run& run : found->second.runs) other += run.first == run.raw ? 0 : run.size;
                    DETAIL("  {}: shared index {}, {} records under another number", plugin.file->fileName, found->second.index, other);
                }
        }

        // Gives the shared indexes the game's next ones, behind those of all other full plugins. Some DLLs tell a FormID of the game from a
        // raw one by the rule that a plugin has no more masters than there are plugins before it. For that the index whose plugins have the
        // fewest masters comes first
        void GivePlaces(std::uint32_t place) {
            std::map<std::uint32_t, std::uint32_t> masters;
            for (const auto& [file, plugin] : sharers) masters[plugin.index] = std::max(masters[plugin.index], file->masterCount);
            std::vector<std::uint32_t> order;
            for (const auto& [number, index] : sharedIndexes) order.push_back(number);
            std::ranges::stable_sort(order, {}, [&](std::uint32_t number) { return masters[number]; });
            for (const std::uint32_t number : order) {
                Index& index = sharedIndexes.find(number)->second;
                index.place = static_cast<std::uint8_t>(place++);
                sharedAt[index.place] = &index;
            }
            for (auto& [file, plugin] : sharers) plugin.place = sharedIndexes.find(plugin.index)->second.place;
        }

        // Stops the game when SKSE plugins are loaded that do not support plugins that share. It is the same for everybody: also when so few
        // plugins are active that the game could go on without sharing. inSaves: plugins have shared in this playthrough before
        void CheckDlls(bool inSaves) {
            const std::vector<std::string> dlls = Redirect::Unsupported();
            if (dlls.empty()) return;
            constexpr std::size_t kShown = 30;  // more do not fit on a screen
            std::string list;
            for (const std::string& dll : dlls | std::views::take(kShown)) list += (list.empty() ? "" : ", ") + dll;
            if (dlls.size() > kShown) list += std::format(" and {} more", dlls.size() - kShown);
            mayGoOn = false;
            Stop(std::format(
                "Index Mapper NG does not support {} of your SKSE plugins yet, so the game cannot start with them:\n\n{}\n\n"
                "IndexMapperNG.log has the whole list. Nothing is wrong with these mods: please do not ask their authors for support. {}",
                dlls.size(), list,
                inSaves ? "Your saves have plugins that share an index: go back to version 1.1.0 to play on, or to remove Index Mapper NG as its README says."
                        : "Remove Index Mapper NG to play with them."));
        }

        // Decides who shares and prepares everything for it. No code of the game or of another DLL is changed here
        // loaded: gets the map as it was read, for when nothing shares after all
        void Share(Shared::Map& loaded) {
            const auto path = MapPath();
            LoadMap(path);

            std::vector<Plugin> plugins;
            // How many do not share yet, by what they have: a full index, a light slot or, with SkyrimVRESL, neither
            std::uint32_t full = 0;
            std::uint32_t light = 0;
            std::uint32_t none = 0;
            for (const Node* node = Files(); node && node->file; node = node->next) {
                if (!node->file->recordFlags.all(RE::TESFile::RecordFlag::kChecked)) continue;
                plugins.push_back({node->file, Shared::Lower(node->file->fileName), node->file->IsLight()});
                // A plugin that ever shared goes on sharing: other mods may have stored its records' FormIDs
                if (!map.Index(plugins.back().name)) ++(Overlay(node->file) ? none : plugins.back().light ? light : full);
            }
            if (std::filesystem::exists(kRemove)) return Leave(plugins);
            mayGoOn = full + light + none == plugins.size() && full <= settings.maxFull && light <= settings.maxLight;
            if (mayGoOn) loaded = map;
            if (mayGoOn && !settings.always) Stop("within the limits");

            const auto begin = std::chrono::steady_clock::now();
            ReadAll(plugins);
            const std::size_t before = map.All().size();
            Planner planner{plugins, full, light};
            planner.Run();
            if (!planner.sharing) Stop("no plugin can share");
            CheckGame();  // before the map is written: with the plugins in it, they would have to share at every start
            CheckDlls(before != 0);
            if (const std::string problem = Redirect::Prepare(); !problem.empty()) Stop(problem);
            if (map.All().size() != before && !map.Save(path)) Stop(std::format("{} cannot be written.", path.string()));
            FillPlan(plugins);
            GivePlaces(planner.full);
            SKSE::log::info(
                "{} full and {} light plugins as usual; {} share {} indexes, {} of their records have another number; planned in {} ms",
                planner.full, planner.light, planner.sharing, sharedIndexes.size(), renumbered.size(),
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
        }

        // When the game gives out the first index
        void Plan() {
            Shared::Map loaded;
            try {
                Share(loaded);
                InstallRecordHooks();
                Redirect::Install();
            } catch (const NothingToShare& one) {
                map = std::move(loaded);
                namedPlugins.clear();
                SKSE::log::info("no plugin shares an index: {}", one.why);
            }
            Redirect::Release();
            mayGoOn = false;
        }

        // ---- Loading the plugin list ----

        // The game reads the header of every active plugin here, before any of them gets an index. When the list is loaded a second time,
        // as after Creations were downloaded in the main menu, everything of the first time is taken back
        struct ResolveMasters {
            static bool Call(RE::TESFile* file) {
                if (planned) {
                    API::Clear();
                    planned = false;
                    for (Node* node = Files(); node; node = node->next)
                        while (node->next && std::ranges::any_of(sharedIndexes, [&](const auto& index) {
                            return index.second.file && index.second.file == node->next->file;
                        }))
                            node->next = node->next->next;
                    // By the list and not by plan: the game may have deleted a creation that plan still has
                    for (Node* node = Files(); node; node = node->next)
                        if (const auto found = sharers.find(node->file); found != sharers.end() && found->second.light)
                            node->file->recordFlags.set(RE::TESFile::RecordFlag::kSmallFile);
                    sharedAt.fill(nullptr);
                    sharedIndexes.clear();
                    sharers.clear();
                    renumbered.clear();
                    formerIndexes.clear();
                    formerSharers.clear();
                }
                return original(file);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // Makes an entry with the game's constructor. There is no file of that name, so that it stays empty and is never opened
        RE::TESFile* Construct(const char* path, const char* name) {
            static const REL::Relocation<RE::TESFile*(void*, const char*, const char*, std::uint32_t, std::uint32_t, void*)> construct{
                game->construct.address()};
            void* room = nullptr;
#ifdef INDEXMAPPER_VERIFY
            room = Verify::Room();
#endif
            return construct(room ? room : RE::malloc(sizeof(RE::TESFile)), path, name, 0x800, 0, nullptr);
        }

        // The lists of plugins as other DLLs are to see them. In the game's own lists there is an entry for each shared index instead of
        // the plugins on it: here the plugins are in their place. Some DLLs count full plugins in one byte, so there are 254 at most, first
        // those that anything names. The others are at the end of the light ones
        struct {
            std::vector<RE::TESFile*> full;
            std::vector<RE::TESFile*> light;
            std::vector<RE::TESFile*> lights;   // light plugins only, for DLLs that take every plugin in the light list for one
            std::vector<RE::TESFile*> whole;  // full ones and all that share, however many: for DLLs that look for a record's plugin
            std::vector<RE::TESFile*> scripts;  // for SKSE's script functions: the game's own list, then plugins that share, as many as fit
            // Blocks that DLLs get instead of the TESDataHandler. Only its lists are in them, at the same offsets: the full ones at D70h,
            // the light ones at D88h, each as pointer, capacity and count. data has full and light
            std::array<std::uint8_t, 0xDC0> data{}, lightsData{}, wholeData{}, scriptsData{};
        } shown;

        // Skyrim VR: DLLs ask SkyrimVRESL's exported function for the address of its lists, and keep it. They get the address of those in
        // shown instead. Until plugins share, the same plugins are in both
        struct {
            std::uintptr_t function = 0;          // the exported one
            std::array<std::uint8_t, 11> before{};  // what was there
            void Take() {
                std::memcpy(before.data(), reinterpret_cast<const void*>(function), before.size());
                Put();
            }
            void Put() const {  // mov rax, (the lists); ret
                std::array<std::uint8_t, 11> bytes{0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xC3};
                const auto place = reinterpret_cast<std::uint64_t>(shown.data.data() + 0xD70);
                std::memcpy(bytes.data() + 2, &place, sizeof(place));
                REL::safe_write(function, bytes);
            }
            // Asks the function itself, for lists. That works once the game has its TESDataHandler
            void Ask() const {
                REL::safe_write(function, before);
                vrLists = reinterpret_cast<RE::TESFileCollection* (*)()>(function)();
                Put();
            }
        } handsOut;

        // The game gives a plugin its index
        struct AddFile {
            static void Call(RE::TESDataHandler* data, RE::TESFile* file) {
                if (REL::Module::IsVR() && !vrLists) handsOut.Ask();
                if (!planned) {
                    planned = true;
                    Plan();
                }
                if (const auto found = sharers.find(file); found != sharers.end()) {
                    file->compileIndex = sharedIndexes.find(found->second.index)->second.place;
                    file->smallFileCompileIndex = 0;  // some DLLs add it to every FormID, also for a full plugin
                    reinterpret_cast<std::uint8_t*>(file)[0x437] = file->compileIndex;  // the game keeps the index there as well
                    return;
                }
                original(data, file);
                // After the last full plugin with an index of its own come the entries of the shared indexes, also of those that only older
                // saves have records on
                auto& files = Loaded().files;
                for (std::uint32_t place = files.size(); place < sharedAt.size() && sharedAt[place] && !sharedAt[place]->file; ++place) {
                    const auto one = std::ranges::find_if(sharedIndexes, [&](const auto& index) { return index.second.place == place; });
                    one->second.file = Construct(file->path, IndexName(one->first, map.All().size()).c_str());
                    original(data, one->second.file);
                    if (files.size() != place + 1 || files[place] != one->second.file || one->second.file->compileIndex != place)
                        Stop("The game's list of plugins is not as expected.");
                }
                if (vrLists) std::memcpy(shown.data.data() + 0xD70, static_cast<const void*>(vrLists), sizeof(*vrLists));
#ifdef INDEXMAPPER_VERIFY
                if (std::ranges::all_of(sharedIndexes, [](const auto& index) { return index.second.file != nullptr; })) Verify::Watch();
#endif
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // Fills shown. lights: the light plugins that do not share. sharing: the plugins that do, in the same order at every start
        void Show(RE::TESDataHandler* data, const std::vector<RE::TESFile*>& lights, const std::vector<RE::TESFile*>& sharing) {
            shown.full.clear();
            if (sharers.empty()) return;
            auto& [files, smallFiles] = Loaded();
            shown.light = lights;
            std::vector<RE::TESFile*> marks;  // the entries of the shared indexes
            for (RE::TESFile* file : files) {
                if (StandsForIndex(file)) marks.push_back(file);
                // In Skyrim VR every index keeps its place in the list. DLLs get at SkyrimVRESL's lists in more ways than Dlls.cpp finds:
                // when one takes a plugin by its index, it must not be another plugin
                if (vrLists || !StandsForIndex(file)) shown.full.push_back(file);
            }
            const std::size_t kept = shown.full.size();
            for (RE::TESFile* file : sharing) (sharers.find(file)->second.light ? shown.light : shown.full).push_back(file);
            shown.lights = shown.light;
            shown.whole = shown.full;
            for (RE::TESFile* file : sharing)
                if (sharers.find(file)->second.light) shown.whole.push_back(file);
            // No more than the game can have. FE, the first byte of light plugins' FormIDs, must not be a place in this list
            if (shown.full.size() > 0xFE) {
                std::ranges::stable_partition(
                    shown.full.begin() + kept, shown.full.end(), [](RE::TESFile* file) { return namedPlugins.contains(file); });
                shown.light.insert(shown.light.end(), shown.full.begin() + 0xFE, shown.full.end());
                shown.full.resize(0xFE);
            }
            // Writes one list into a block. A DLL may read the count from the game's data and the list from here, or the other way around:
            // the list has at least as many entries as the game's, so that this does not lead past its end
            const auto put = [&](std::array<std::uint8_t, 0xDC0>& data, std::size_t at, std::vector<RE::TESFile*>& list,
                                 std::size_t other) {
                const auto count = static_cast<std::uint32_t>(list.size());
                if (list.size() < other) list.resize(other, marks.front());
                RE::TESFile** first = list.data();
                std::memcpy(data.data() + at, &first, sizeof(first));
                std::memcpy(data.data() + at + 0x8, &count, sizeof(count));
                std::memcpy(data.data() + at + 0x10, &count, sizeof(count));
            };
            put(shown.data, 0xD70, shown.full, files.size());
            put(shown.data, 0xD88, shown.light, smallFiles.size());
            shown.lightsData = shown.data;
            put(shown.lightsData, 0xD88, shown.lights, smallFiles.size());
            put(shown.wholeData, 0xD70, shown.whole, files.size());
            // First those that anything names: a script that goes through the list looks for a mod that it knows
            shown.scripts.assign(files.begin(), files.end());
            for (const bool named : {true, false})
                for (RE::TESFile* file : sharing)
                    if (shown.scripts.size() < 0xFE && !sharers.find(file)->second.light && namedPlugins.contains(file) == named)
                        shown.scripts.push_back(file);
            put(shown.scriptsData, 0xD70, shown.scripts, files.size());
            std::memcpy(shown.scriptsData.data() + 0xD88, static_cast<const void*>(&smallFiles), 0x18);  // the game's own light list
            std::memcpy(shown.wholeData.data() + 0xD88, shown.data.data() + 0xD88, 0x18);
            // A DLL that reads the game's own full list with a count from here finds an entry of a shared index behind its end
            files.reserve(0x100);
            std::fill(files.data() + files.size(), files.data() + files.capacity(), marks.front());
            if (!vrLists) return;
            // Skyrim VR's own list, which with SkyrimVRESL only other DLLs still read: a count, and room for 255 plugins behind it
            auto& count = REL::RelocateMember<std::uint32_t>(data, 0, 0xD70);
            for (std::size_t i = kept; i < shown.full.size() && count < 0xFE; ++i)
                (&REL::RelocateMember<RE::TESFile*>(data, 0, 0xD78))[count++] = shown.full[i];
        }

        // The game has given out all indexes. The entries of the shared indexes are added to its list of all files, where a save's plugins
        // are looked up by name. The plugins that share are added to the end of its light list, where other DLLs look for active plugins by
        // name
        struct Finish {
            static void Call(RE::TESDataHandler* data) {
                Node* tail = Files();
                while (tail->next) tail = tail->next;
                for (const auto& [number, index] : sharedIndexes) {
                    auto* node = static_cast<Node*>(RE::malloc(sizeof(Node)));
                    *node = {index.file, nullptr};
                    tail->next = node;
                    tail = node;
                }
                auto& smallFiles = Loaded().smallFiles;
                const std::vector<RE::TESFile*> lights(smallFiles.begin(), smallFiles.end());
                // By name, so that the order is the same at every start: the game compares it with the order in a save
                std::vector<RE::TESFile*> shared;
                for (const auto& [file, plugin] : sharers) shared.push_back(plugin.file);
                std::ranges::sort(shared, {}, [](const RE::TESFile* file) { return std::string_view(file->fileName); });
                for (RE::TESFile* file : shared) smallFiles.push_back(file);
                Show(data, lights, shared);
                API::Fill();
                original(data);
#ifdef INDEXMAPPER_VERIFY
                std::vector<const RE::TESFile*> files;
                for (const auto& [file, plugin] : sharers) files.push_back(file);
                Verify::Loaded(files);
#endif
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // ---- Shared indexes in saves ----

        // name: of a plugin that a save needs. When it is the entry of a shared index, it says which map the save needs. False: this map
        // does not have all of that. The game reports the entry as a missing plugin then, before it loads the save. Else name becomes that
        // of today's entry
        bool Current(char* name) {
            std::uint32_t id = 0;
            std::uint32_t number = 0;
            std::size_t count = 0;
            if (sscanf_s(name, "IndexMapperNG %x %u %zu", &id, &number, &count) != 3) return true;
            if (count > map.All().size() || name != IndexName(number, count)) {
                SKSE::log::error("The save needs another IndexMapperNG.map: {}", name);
                return false;
            }
            // The game goes on with the name in this buffer of 110h bytes, and compares it with the names of the active plugins
            strcpy_s(name, 0x104, IndexName(number, map.All().size()).c_str());
            return true;
        }
        // For removing Index Mapper NG: the entry that stands for a shared index of a save, although nothing shares any more. Null: name is
        // no such one
        RE::TESFile* FormerIndexEntry(const char* name) {
            std::uint32_t id = 0;
            std::uint32_t number = 0;
            const auto left = sscanf_s(name, "IndexMapperNG %x %u", &id, &number) == 2 ? formerIndexes.find(number) : formerIndexes.end();
            if (left == formerIndexes.end()) return nullptr;
            if (!left->second.file) {
                left->second.file = Construct(RE::TESDataHandler::GetSingleton()->files.front()->path, name);
                left->second.file->compileIndex = 0;  // active, as the game asks
            }
            return left->second.file;
        }
        // The game looks up a save's plugin by its name
        struct FindName {
            static RE::TESFile* Call(RE::TESDataHandler* data, char* name) {
                if (!Current(name)) return nullptr;
                RE::TESFile* left = FormerIndexEntry(name);
                return left ? left : original(data, name);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // Skyrim VR: SkyrimVRESL reads the names of a save's plugins with the game's function for texts, ReadText, and looks the plugins up
        // itself. It keeps them in two lists at the start of the game's BGSSaveLoadGame. While it does that (LoadNames), ReadText sees
        // every name. SkyrimVRESL calls the function by its address, so that only its entry can be changed: an entry hook, with other
        // callers going through it too. names is empty for those
        thread_local std::optional<std::vector<std::pair<std::string, RE::TESFile*>>> readNames;
        char* (*readTextBefore)(void*, char*) = nullptr;
        char* ReadText(void* buffer, char* text) {
            char* read = readTextBefore(buffer, text);
            if (!readNames) return read;
            RE::TESFile* left = Current(text) ? FormerIndexEntry(text) : nullptr;  // of another map: SkyrimVRESL does not find the name
            if (left) strcpy_s(text, 0x104, "Skyrim.esm");  // a name that it finds. LoadNames puts the right entry into the list
            readNames->emplace_back(text, left);
            return read;
        }
        // The call of SkyrimVRESL's function that fills the two lists
        struct LoadNames {
            static bool Call(RE::BGSSaveLoadGame* save, void* file, void* missing) {
                readNames.emplace();
                const bool all = original(save, file, missing);
                const auto read = std::move(*readNames);
                readNames.reset();
                auto& saved = *reinterpret_cast<RE::TESFileCollection*>(save);
                std::vector<const RE::TESFile*> found(saved.files.begin(), saved.files.end());
                found.insert(found.end(), saved.smallFiles.begin(), saved.smallFiles.end());
                // The names that were read have to give exactly the plugins that are in the lists now
                const auto fits = [](const RE::TESFile* one, const auto& wanted) {
                    const RE::TESFile* plugin = RE::TESDataHandler::GetSingleton()->LookupModByName(wanted.first);
                    return one == (plugin && plugin->compileIndex != 0xFF ? plugin : nullptr);
                };
                if (!std::ranges::equal(found, read, fits))
                    SKSE::stl::report_and_fail(
                        "Index Mapper NG stops the game before the save is loaded: SkyrimVRESL's list of the save's plugins is not as "
                        "expected.");
                for (std::uint32_t i = 0; i < saved.files.size(); ++i)
                    if (read[i].second) saved.files[i] = read[i].second;
                return all;
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // ---- FormIDs in saves ----

        // The shared index that this entry in a save's plugin list stands for, also a former one. Null: it is a plugin
        const Index* StoodForBy(const RE::TESFile* file) {
            if (const Index* index = sharedAt[file->compileIndex]; index && index->file == file) return index;
            const auto left = std::ranges::find_if(formerIndexes, [&](const auto& one) { return one.second.file == file; });
            return left == formerIndexes.end() ? nullptr : &left->second;
        }

        // The game turns a FormID of a save into the one of now. file: the plugin, or the entry of a shared index, that the save's list has
        // for the FormID's index or slot. The result is 0 when no record has the FormID any more: the game leaves out what is saved for it
        struct FromSave {
            static void Call(const RE::TESFile* file, std::uint32_t* formID) {
                *formID &= *formID >> 24 == kLightIndex ? 0xFFF : 0xFFFFFF;
                if (const Index* index = StoodForBy(file)) {
                    const Part* part = Find(*index, *formID);
                    if (!part || !part->plugin) {
                        *formID = 0;
                        return;
                    }
                    *formID = part->run.raw + (*formID - part->run.first);
                    file = part->plugin->file;
                }
                // The plugin was a full one in the save and is a light one now, where numbers have three digits: this record is not there
                // any more, and the last three digits alone could be those of another one
                const Sharer* sharer = Of(file);
                if (*formID > 0xFFF && (sharer ? sharer->light : file->IsLight())) {
                    *formID = 0;
                    return;
                }
                original(file, formID);
                // Nobody has it. The game leaves out what is saved for it only when it is 0. For kMissing it would make a new record, as
                // that begins with FF, and a free number of a shared index could be given to another plugin's record later
                if (*formID == kMissing || (sharedAt[*formID >> 24] && !Find(*formID))) *formID = 0;
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // The plugin that a pair of lists, the game's or a save's, has for a FormID's index or light slot
        RE::TESFile* In(const RE::TESFileCollection& all, std::uint32_t formID) {
            const bool light = formID >> 24 == kLightIndex;
            const auto& files = light ? all.smallFiles : all.files;
            const std::uint32_t at = light ? formID >> 12 & 0xFFF : formID >> 24;
            return at < files.size() ? files[at] : nullptr;
        }

        // Skyrim VR: the game's function that turns a FormID of a save into the one of now
        std::uint32_t Saved(std::uint32_t formID) {
            if (formID >> 24 == 0xFF) return formID;
            const RE::TESFile* file = In(*reinterpret_cast<const RE::TESFileCollection*>(RE::BGSSaveLoadGame::GetSingleton()), formID);
            if (!file) return 0;
            FromSave::Call(file, &formID);
            return formID;
        }

        // SKSE's two functions that do the same for the co-save, for itself and all plugins. SKSE's own code only exchanges indexes. These
        // go through the game's function, and so through FromSave
        bool ResolveFormID(std::uint32_t saved, std::uint32_t* formID) {
            static const REL::Relocation<std::uint32_t(RE::BGSSaveLoadGame*, std::uint32_t)> convert{game->fromSave.address()};
            const std::uint32_t now = saved >> 24 == 0xFF ? saved
                                      : vrLists              ? Saved(saved)
                                                             : convert(RE::BGSSaveLoadGame::GetSingleton(), saved);
            if (!now && saved) return false;
            *formID = now;
            return true;
        }

        bool ResolveHandle(std::uint64_t saved, std::uint64_t* handle) {
            std::uint32_t formID = 0;
            if (!ResolveFormID(static_cast<std::uint32_t>(saved), &formID)) return false;
            *handle = (saved & 0xFFFFFFFF00000000) | formID;
            return true;
        }

        // ---- Distant trees and group labels ----

        // A distant tree has only the last six digits of its reference's FormID, as they are in the plugin file. The game tries them with
        // every full index, to find the reference that the tree stands for. A reference with another number now is not found that way: its
        // tree gets the number of now before the game looks. The function that looks is not replaced here, as Engine Fixes replaces it
        bool IsTree(RE::TESForm* form) {
            const auto* ref = form ? form->AsReference() : nullptr;
            const auto* base = ref ? ref->GetBaseObject() : nullptr;
            return base && ((base->formFlags >> 6 & 1) || base->Is(RE::FormType::Tree));
        }

        // The call that updates a block of distant trees
        struct UpdateTrees {
            static void Call(RE::BGSDistantTreeBlock* block) {
#ifdef INDEXMAPPER_VERIFY
                Verify::Trees();
#endif
                // Trees that still have the number from the file: no index yet, and flag 2 is not set, which says that the game found the
                // reference. For those that the game does not find now, the file's number is put back for the next time
                std::vector<std::pair<decltype(&block->treeGroups[0]->instances[0]), std::uint32_t>> changed;
                for (auto* group : block->treeGroups)
                    for (auto& tree : group->instances) {
                        // The Creation Kit writes an index before the number. Older games keep that and leave it out in the search
                        const std::uint32_t raw = tree.id, number = game == &kNow ? raw : raw & 0xFFFFFF;
                        if (number >> 24 || reinterpret_cast<const std::uint8_t*>(&tree)[0x10] & 2) continue;
                        if (const std::uint32_t now = TreeFormID(number); now != number) {
                            tree.id = now;
                            changed.emplace_back(&tree, raw);
                        }
                    }
                original(block);
                for (const auto& [tree, raw] : changed)
                    if (!(reinterpret_cast<const std::uint8_t*>(tree)[0x10] & 2)) tree->id = raw;
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // Whether a FormID is the one in the label of a group in a plugin file. The game compares the last six digits
        bool MatchesLabel(const RE::TESForm* form, std::uint32_t label) {
            if (matchesBefore.function && !sharedAt[form->formID >> 24]) return matchesBefore.function(form, label);
            return ((Raw(form->formID) ^ label) & 0xFFFFFF) == 0;
        }

        // The label of the block (Shift 5) or sub-block (Shift 3) that a cell is in: an interior's comes from the last digits of its number
        // in the plugin file, an exterior's from its coordinates. Engine Fixes replaces this function too
        template <int Shift>
        std::uint32_t CellLabel(const RE::TESObjectCELL* cell) {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(cell);
            if (cellLabelBefore<Shift>.function && !sharedAt[cell->formID >> 24]) return cellLabelBefore<Shift>.function(cell);
            if (bytes[0x40] & 1) return Shift == 5 ? Raw(cell->formID) % 10 : Raw(cell->formID) % 100 / 10;
            const auto* at = *reinterpret_cast<const std::int32_t* const*>(bytes + game->cellData);
            const std::int32_t x = at ? at[0] >> Shift : 0;
            const std::int32_t y = at ? at[1] >> Shift : 0;
            return static_cast<std::uint32_t>(x) << 16 | static_cast<std::uint16_t>(y);
        }

        // ---- File names of voice lines and faces ---- These have the record's number in the plugin file. The game asks for the record's
        // first file, for the folder's name, and formats the text right after that. The hook at the first call keeps the record, the one at
        // the second exchanges the number

        thread_local const RE::TESForm* askedForm = nullptr;

        template <int>
        struct FirstFile {
            static RE::TESFile* Call(const RE::TESForm* form, std::int32_t place) {
                askedForm = form;
                return original(form, place);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        template <int>
        struct Format {
            static int Call(char* out, std::size_t size, const char* format, const char* name, std::uint32_t formID, std::uint32_t number) {
                // formID is only the last six digits here, or the last three for a light plugin
                if (const RE::TESForm* form = std::exchange(askedForm, nullptr); form && sharedAt[form->formID >> 24])
                    for (const std::uint32_t mask : {0xFFFFFFu, 0xFFFu})
                        if ((form->formID & mask) == formID) {
                            formID = Raw(form->formID) & mask;
                            break;
                        }
                return original(out, size, format, name, formID, number);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // Skyrim VR: SkyrimVRESL calls its own function to format the text, with the whole FormID, and that takes the index away. For a
        // plugin that shares the game's function is called instead
        template <int>
        struct Print {
            static int Call(char* out, std::size_t size, const char* format, const char* name, std::uint32_t formID, std::uint32_t number) {
                static const REL::Relocation<decltype(&Call)> print{At(0x152DC0).address()};
                return sharedAt[formID >> 24] ? print(out, size, format, name, Raw(formID), number)
                                             : original(out, size, format, name, formID, number);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // A save can have a reference that is not in memory, such as a thing that was moved to another cell. The game reads that from the
        // plugin of its index. For a shared index that is the entry, which has no records: the plugin that owns the reference is the right
        // one
        template <int>
        struct PluginOf {
            static RE::TESFile* Call(void* self, std::uint32_t formID) {
                RE::TESFile* file = original(self, formID);
                return file && StandsForIndex(file) ? Owner(formID) : file;
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // ---- Small things ----

        // The game turns a FormID that it has read from a plugin into the one of now a second time: the quest of a dialogue branch, a
        // person that a plugin takes out of a location, a cell's world. The first time was right, so this does nothing
        struct Again {
            static void Call(const void*, const void*) {}
            static inline REL::Relocation<decltype(&Call)> original;
        };
        // Whether a plugin is one of the game's or a creation, by its name. Any other one means that mods are loaded: the game says so,
        // gives no achievements and marks the save. The entry of a shared index is no mod. The plugins on it are asked for as well
        struct IsOfficial {
            static bool Call(const char* name) { return std::string_view(name).starts_with("IndexMapperNG ") || original(name); }
            static inline REL::Relocation<decltype(&Call)> original;
        };
        // Whether a save has its plugins in the game's order. If not, the game asks what to do, and "Save" writes the save's order into
        // Plugins.txt. That would be wrong here, with the plugins that share behind the light ones, and the order does not matter: which
        // plugin a FormID belongs to does not come from it when plugins share. With SKSE the game does not ask either way
        template <int>
        struct SameOrder {
            static bool Call(void* first, void* second, void* third, void* fourth) {
                return !sharers.empty() || !formerIndexes.empty() || original(first, second, third, fourth);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };
        // The game keeps two ingredients that were tried together with the larger FormID first, and does not look when it reads them from a
        // save. Which is larger can have changed: the alchemy menu would forget what was tried. This reads the second one
        struct ReadTried {
            static void Call(void* save, std::uint32_t* second) {
                original(save, second);
                std::uint32_t* first = second + (REL::Module::IsAE() ? 14 : -2);  // both are on the stack of the function that asks
                if (*first < *second) std::swap(*first, *second);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };
        // "help <word>" in the console reads the names of cells from the plugins in the full list: it gets the list with those that share
        struct ListCells {
            static void Call(const void* data, void* found, void* third, void* fourth) {
                const void* list = Shown(true);
                original(list ? list : data, found, third, fourth);
            }
            static inline REL::Relocation<decltype(&Call)> original;
        };

        // ---- Skyrim VR: the other places where it makes FormIDs ----
        // SkyrimVRESL has replaced each of them with its own code. A plugin that shares is handled here, all others are left to that code

        // For the record whose header is read. The result is the address where the game goes on: at SkyrimVRESL's code when the plugin does
        // not share, or behind it. A whole FormID below 800 is the game's own
        std::uintptr_t ReadHeader(RE::TESFile* file) {
            auto& form = file->currentform;
            const RE::TESFile* owner = OwnerIn(file, form.formID);
            const bool plugin =
                form.form == *reinterpret_cast<const std::uint32_t*>(At(0x1E6F930).address());  // the header of the plugin itself
            if (!plugin && (form.formID < 0x800 || !Of(owner))) return At(0x18EBE3).address();
            if (!plugin) ToRuntime(owner, &form.formID);
            return At(0x18EC68).address();
        }
        // For a FormID inside of a record
        void OfRecord(std::uint32_t* formID, const RE::TESFile* file) {
            if (const RE::TESFile* owner = file && *formID >= 0x800 ? OwnerIn(file, *formID) : nullptr; owner && Of(owner))
                ToRuntime(owner, formID);
            else ofRecordBefore.function(formID, file);
        }
        // For a FormID in a plugin's list of the references that it changes
        std::uint32_t OfReference(std::uint32_t formID, const RE::TESFile* file) {
            ToRuntime(OwnerIn(file, formID), &formID);
            return formID;
        }
        // For Game.GetFormFromFile, whose number gets the plugin's index before SkyrimVRESL's code
        std::uint32_t OfScript(const RE::TESFile* file, std::uint32_t number) {
            if (Of(file)) ToRuntime(file, &number);
            return number == kMissing ? 0 : number;
        }

        // ---- Installing ----

        // Lets the call at this address go to Hook::Call. What it called before is in Hook::original
        template <class Hook>
        void HookCall(std::uintptr_t at) {
            Hook::original = SKSE::GetTrampoline().write_call<5>(at, Hook::Call);
        }

        // Whether these bytes are at the address
        bool Holds(std::uintptr_t at, std::span<const std::uint8_t> bytes) {
            return std::memcmp(reinterpret_cast<const void*>(at), bytes.data(), bytes.size()) == 0;
        }
        bool Holds(std::uintptr_t at, std::initializer_list<std::uint8_t> bytes) {
            return Holds(at, std::span(bytes.begin(), bytes.size()));
        }
        bool Holds(std::uintptr_t at, const Bytes& bytes) { return Holds(at, std::span(bytes.data).first(bytes.size)); }

        // The addresses of what is in Game, and of SKSE's two functions
        struct Addresses {
            std::uintptr_t toRuntime;
            std::uintptr_t header;  // 0 when BEES has changed that place: it calls toRuntime then
            std::uintptr_t matches, block, subBlock, flags;
            std::array<std::uintptr_t, kCalls> calls;
            std::array<std::uintptr_t, 4> moved;
            std::array<std::uintptr_t, 3> loops;
            std::array<std::uintptr_t, 2> masks;
            std::array<std::uintptr_t, kLateCalls> late;
            std::uintptr_t resolveFormID, resolveHandle;
        } places;

        // Behind the code that reads a file's header. The game does that each time a file is opened, also for a DLL, and marks a light
        // plugin as light again. One that shares has a full index now and must not have that mark
        void NotLight(RE::TESFile* file) {
            if (sharers.empty() || !file->IsLight()) return;
            const auto shares = [&](const auto& one) {
                return one.second.light && (one.first == file || _stricmp(one.second.name.c_str(), file->fileName) == 0);
            };  // file can also be a copy of the entry
            if (std::ranges::any_of(sharers, shares)) file->recordFlags.reset(RE::TESFile::RecordFlag::kSmallFile);
        }

        // Skyrim VR: places that only InstallVR changes, and what is there. Those with shifts are the game's code; the others are
        // SkyrimVRESL's
        constexpr std::int32_t kAddFileVR = 0x17DFF0;     // the function that gives a plugin its index
        constexpr std::int32_t kReferenceVR = 0x180FA6;   // the FormIDs in a plugin's list of the references that it changes
        constexpr std::int32_t kCellWorldVR = 0x17C239;   // the world of a cell that is looked for by name
        constexpr std::int32_t kFormFromFileVR = 0x9ACCE7;  // Game.GetFormFromFile
        constexpr std::int32_t kFromSaveVR = 0x581711;      // a FormID of a save
        constexpr std::int32_t kReadTextVR = 0x59F1E0;      // the entry of the function that reads a text of a save
        constexpr std::pair<std::int32_t, Bytes> kExpectedVR[]{
            {kReferenceVR, {{0x8B, 0xD3, 0xC1, 0xEA, 0x18, 0xFF, 0xC2, 0x49, 0x8B, 0xCE}, 10}},
            {kCellWorldVR, {{0x8B, 0xD7, 0xC1, 0xEA, 0x18}, 5}},
            {kFormFromFileVR, {{0xE8, 0x84, 0xF7, 0x7D, 0xFF, 0x3C, 0xFF}, 7}},
            {kFromSaveVR, {{0x89, 0x94, 0x24, 0x98, 0x00, 0x00, 0x00}, 7}},
            {kReadTextVR, {{0x40, 0x57, 0x41, 0x56, 0x41, 0x57}, 6}},
            {0x1B9C97, {{0x90, 0x90, 0x90}, 3}},  // before each of the calls in moved: SkyrimVRESL has taken a shift away there
            {0x1B9EB2, {{0x90, 0x90, 0x90}, 3}},
        };

        // Whether the game's code is what the hooks need that nobody can do without: a plugin that shares would get wrong FormIDs. Calls
        // and entries that another DLL has taken over are fine
        bool AsExpected() {
            // Backported Extended ESL Support has a jump there. With it the numbers below 800 are a plugin's own, as in the game since
            // 1.6.1126, and the reader needs no change
            if (game->reserves && places.header && Holds(places.header, {0xE9}) && GetModuleHandleW(L"BackportedESLSupport.dll"))
                places.header = 0;
            const auto check = [](std::uintptr_t at, bool fine) {
                if (!fine)
                    SKSE::log::error(
                        "{:X} is not as expected: {:02X}", at - REL::Module::get().base(), *reinterpret_cast<const std::uint8_t*>(at));
                return fine;
            };
            const auto taken = [](std::uintptr_t at) { return Holds(at, {0xE9}) || Holds(at, {0xFF, 0x25}); };
            const auto entry = [&](std::uintptr_t at, std::initializer_list<std::uint8_t> bytes) { return Holds(at, bytes) || taken(at); };
            const bool vr = REL::Module::IsVR();
            bool all = check(places.toRuntime,
                vr ? taken(places.toRuntime) : entry(places.toRuntime, {0xC6, 0x42, 0x03, 0x00, 0x8B, 0x81, 0x38, 0x04, 0x00, 0x00}));
            all &= !places.header || check(places.header, Holds(places.header, game->headerCode));
            all &= check(places.matches, entry(places.matches, {0x8B, 0x41, 0x14, 0x33, 0xC2, 0xA9, 0xFF, 0xFF, 0xFF, 0x00}));
            for (const auto at : {places.block, places.subBlock}) all &= check(at, entry(at, {0xF6, 0x41, 0x40, 0x01, 0x75, 0x24}));
            all &= check(places.flags, Holds(places.flags, game->flagsCode));
            for (const auto at : {places.calls[kResolveMasters], places.calls[kFinish], places.calls[kFindName]})
                all &= check(at, Holds(at, {0xE8}));
            if (vr) {
                all &= check(At(kAddFileVR).address(), taken(At(kAddFileVR).address()));
                for (const auto& [at, bytes] : kExpectedVR) all &= check(At(at).address(), Holds(At(at).address(), bytes));
            } else {
                for (const auto at : {places.calls[kAddFile], places.calls[kFromSave]}) all &= check(at, Holds(at, {0xE8}));
            }
            all &= check(places.masks[0], Holds(places.masks[0], {0x81, 0xE5, 0xFF, 0xFF, 0xFF, 0x00})) &&
                   check(places.masks[1], Holds(places.masks[1], {0x25, 0xFF, 0xFF, 0xFF, 0x00}));
            for (const auto at : places.moved) all &= !at || check(at, Holds(at, {0xE8}));
            return all;
        }

        void CheckGame() {
            static const bool fine = AsExpected();  // once: InstallRecordHooks changes this code
            if (!fine)
                Stop(
                    "Index Mapper NG has plugins that must share an index, but another DLL has changed game code that it needs for that. "
                    "IndexMapperNG.log says where.");
        }

        // Hooks the calls from this place in calls on, one for each of Hooks: all of them, or none when another DLL has changed one. Voice
        // lines, faces or distant trees of plugins that share may not be found then, which is no reason to stop
        template <class... Hooks>
        void HookNames(std::size_t first) {
            std::size_t at = first;
            if (!places.calls[first]) return;  // this game version has no such place
            if (((sizeof(Hooks) && Holds(places.calls[at++], {0xE8})) && ...)) {
                at = first;
                (HookCall<Hooks>(places.calls[at++]), ...);
            } else {
                SKSE::log::warn(
                    "another DLL has changed {:X}: some voice lines, faces or distant trees of sharing plugins may be missing or wrong",
                    places.calls[first] - REL::Module::get().base());
            }
        }

        // Hooks one of the calls in late, unless another DLL has changed it
        template <class Hook>
        void HookLate(std::size_t i) {
            const std::uintptr_t at = places.late[i];
            if (at && Holds(at, {0xE8})) HookCall<Hook>(at);
            else if (at)
                SKSE::log::warn(
                    "another DLL has changed {:X}: something may be wrong with sharing plugins (the lines of a dialogue branch, coc to a "
                    "named cell outside, the message that mods are loaded, help for cells, or tried ingredients)",
                    at - REL::Module::get().base());
        }

        // Writes machine code over the game's: before, a call of function, after
        void Put(std::uintptr_t at, std::initializer_list<std::uint8_t> before, auto* function, std::initializer_list<std::uint8_t> after) {
            std::vector<std::uint8_t> bytes(before);
            bytes.insert(bytes.end(), 5, 0x90);
            bytes.append_range(after);
            REL::safe_write(at, bytes);
            SKSE::GetTrampoline().write_call<5>(at + before.size(), function);
        }
        // Makes a piece of code of its own with the same parts, for places that have no room for them. The result is its address, to be
        // called
        std::uintptr_t Piece(std::initializer_list<std::uint8_t> before, auto* function, const std::vector<std::uint8_t>& after) {
            std::vector<std::uint8_t> bytes(before);
            bytes.append_range(std::array<std::uint8_t, 6>{0x48, 0x83, 0xEC, 0x28, 0x48, 0xB8});  // sub rsp, 28h; mov rax, function
            bytes.append_range(std::bit_cast<std::array<std::uint8_t, 8>>(function));
            bytes.append_range(std::array<std::uint8_t, 6>{0xFF, 0xD0, 0x48, 0x83, 0xC4, 0x28});  // call rax; add rsp, 28h
            bytes.append_range(after);
            auto* room = SKSE::GetTrampoline().allocate(bytes.size());
            std::memcpy(room, bytes.data(), bytes.size());
            return reinterpret_cast<std::uintptr_t>(room);
        }

        // Skyrim VR has these hooks instead of FirstFile and Format, FromSave, FindName and FromHeader. The function's arguments are put
        // into rcx, rdx and r8 by the instructions before the call
        void InstallVR() {
            HookNames<Print<0>>(kNames);
            HookNames<Print<1>>(kNames + 1);
            HookNames<Print<2>>(kNames + 2);
            HookNames<Print<3>>(kNames + 3);
            HookNames<Print<4>>(kNames + 4);
            HookCall<LoadNames>(places.calls[kFindName]);
            // mov rcx, rbx (the file that is read); call ReadHeader; jmp rax (it says where to go on)
            Put(places.header, {0x48, 0x8B, 0xCB}, ReadHeader, {0xFF, 0xE0, 0x90, 0x90});
            // mov ecx, ebx (the FormID); mov rdx, r14 (the file); call OfReference; mov ecx, eax; jmp behind the place that SkyrimVRESL has
            // changed
            Put(At(kReferenceVR).address(), {0x8B, 0xCB, 0x49, 0x8B, 0xD6}, OfReference, {0x8B, 0xC8, 0xEB, 0x1E});
            // mov ecx, edi; jmp behind the place that SkyrimVRESL has changed: this FormID is right already, see Again
            REL::safe_write(At(kCellWorldVR).address(), std::array<std::uint8_t, 4>{0x8B, 0xCF, 0xEB, 0x28});
            // mov edx, edi (the number); call OfScript; mov edi, eax; and the instruction that was there: cmp byte ptr [rbx+478h], FFh; ret
            Put(At(kFormFromFileVR).address(), {},
                reinterpret_cast<void (*)()>(Piece({0x8B, 0xD7}, OfScript, {0x8B, 0xF8, 0x80, 0xBB, 0x78, 0x04, 0x00, 0x00, 0xFF, 0xC3})),
                {0x90, 0x90});
            // mov ecx, [rsp+3Ch] (the save's FormID); call Saved; mov edx, eax; and the instruction that was there: mov [rsp+98h], edx,
            // with 8 more for the return address; ret
            FromSave::original = reinterpret_cast<std::uintptr_t>(ToRuntime);
            Put(places.calls[kFromSave], {},
                reinterpret_cast<void (*)()>(
                    Piece({0x8B, 0x4C, 0x24, 0x3C}, Saved, {0x8B, 0xD0, 0x89, 0x94, 0x24, 0xA0, 0x00, 0x00, 0x00, 0xC3})),
                {0x90, 0x90});
            // The entry of the function that reads texts. Its first six bytes, and a jump to what follows them, are kept for readTextBefore
            const std::uintptr_t reader = At(kReadTextVR).address();
            std::array<std::uint8_t, 20> kept{0x40, 0x57, 0x41, 0x56, 0x41, 0x57, 0xFF, 0x25};
            const std::uint64_t on = reader + 6;
            std::memcpy(kept.data() + 12, &on, sizeof(on));
            auto* room = SKSE::GetTrampoline().allocate(kept.size());
            std::memcpy(room, kept.data(), kept.size());
            readTextBefore = reinterpret_cast<decltype(readTextBefore)>(room);
            SKSE::GetTrampoline().write_branch<5>(reader, ReadText);
        }

        // Places where a few bytes are enough
        void ChangeInstructions() {
            // A reference is looked for in a cell's part of a plugin file. The game compares only the last six digits of two whole FormIDs.
            // Two plugins' records can have the same, as other numbers are given out from the end of each index down: the masks become
            // FFFFFFFF
            REL::safe_write(places.masks[0] + 5, std::uint8_t{0xFF});
            REL::safe_write(places.masks[1] + 4, std::uint8_t{0xFF});
            // When a record in a list is missing, the game searches the list for its FormID, to take the entry out. The list has raw
            // FormIDs and the game searches for the converted one: when the two differ it finds nothing, starts at the same entry again,
            // and never ends. Now it searches for what the entry itself has: mov rax, [r12], mov rax, [rbx] or mov rax, [rdi], with nops
            // behind it
            if (Holds(places.loops[0], {0x8B, 0x85}) && Holds(places.loops[0] + 6, {0x48, 0x85, 0xC0}))
                REL::safe_write(places.loops[0], std::array<std::uint8_t, 6>{0x49, 0x8B, 0x04, 0x24, 0x90, 0x90});
            if (Holds(places.loops[1], {0x8B, 0x84, 0x24, 0x70, 0x02, 0x00, 0x00, 0x48, 0x85, 0xC0}))
                REL::safe_write(places.loops[1], std::array<std::uint8_t, 7>{0x48, 0x8B, 0x03, 0x0F, 0x1F, 0x40, 0x00});
            if (Holds(places.loops[2], {0x8B, 0x44, 0x24, 0x70, 0x48, 0x85, 0xC0}))
                REL::safe_write(places.loops[2], std::array<std::uint8_t, 4>{0x48, 0x8B, 0x07, 0x90});
        }

        // Calls NotLight where the game has read a file's header
        void HookFlags() {
            // push rax, rdx, r8 ... r11; mov rcx, rdi (the file); call NotLight; pop r11 ... r8, rdx, rax; and the instruction that was
            // there; ret
            std::vector<std::uint8_t> back{0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x58};
            back.append_range(std::span(game->flagsCode.data).first(game->flagsLength));
            back.push_back(0xC3);
            constexpr std::array<std::uint8_t, 2> nops{0x90, 0x90};
            SKSE::GetTrampoline().write_call<5>(
                places.flags, Piece({0x50, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x48, 0x8B, 0xCF}, NotLight, back));
            REL::safe_write(places.flags + 5, nops.data(), game->flagsLength - 5);
        }

        // Hooks at the entry of small functions, not at a call: each has several callers, and every one of them needs the change
        void ReplaceFunctions(bool vr) {
            if (vr) ofRecordBefore.Take(places.toRuntime);
            else toRuntimeBefore.Take(places.toRuntime);
            matchesBefore.Take(places.matches);
            cellLabelBefore<5>.Take(places.block);
            cellLabelBefore<3>.Take(places.subBlock);
            auto& trampoline = SKSE::GetTrampoline();
            if (vr) trampoline.write_branch<5>(places.toRuntime, OfRecord);
            else trampoline.write_branch<5>(places.toRuntime, ToRuntime);
            trampoline.write_branch<5>(places.matches, MatchesLabel);
            trampoline.write_branch<5>(places.block, CellLabel<5>);
            trampoline.write_branch<5>(places.subBlock, CellLabel<3>);
        }

        // SKSE's two functions as well: SKSE calls them itself and hands them to every plugin. Its DLL can be too far from the game's code
        // for the trampoline that the other hooks use
        void ReplaceSKSE() {
            static SKSE::Trampoline nearSKSE{"SKSE"};
            HMODULE skse = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(places.resolveFormID), &skse);
            Redirect::Near(nearSKSE, 64, skse);
            nearSKSE.write_branch<5>(places.resolveFormID, ResolveFormID);
            nearSKSE.write_branch<5>(places.resolveHandle, ResolveHandle);
        }

        // The function that reads a record's header calls FromHeader instead of its own copy of toRuntime:
        // mov rcx, (the file that owns the record); mov rdx, (the file that is read); mov rax, FromHeader; call rax; jmp behind the copy
        void HookHeader() {
            std::vector<std::uint8_t> bytes(game->headerFiles.data.begin(), game->headerFiles.data.begin() + game->headerFiles.size);
            bytes.append_range(std::array<std::uint8_t, 2>{0x48, 0xB8});
            bytes.append_range(std::bit_cast<std::array<std::uint8_t, 8>>(&FromHeader));
            bytes.append_range(std::array<std::uint8_t, 3>{0xFF, 0xD0, 0xEB});
            bytes.push_back(static_cast<std::uint8_t>(game->headerOn - (bytes.size() + 1)));
            REL::safe_write(places.header, bytes);
        }

        // Every hook but those that Install has set. Once: the game can load the list of plugins again
        void InstallRecordHooks() {
            static bool installed = false;
            if (std::exchange(installed, true)) return;
            const bool vr = REL::Module::IsVR();
            if (vr) {
                InstallVR();
            } else {
                HookNames<FirstFile<0>, Format<0>>(kNames);
                HookNames<FirstFile<1>, Format<1>>(kNames + 2);
                HookNames<FirstFile<2>, Format<2>>(kNames + 4);
                HookNames<FirstFile<3>, Format<3>>(kNames + 6);
                HookCall<FromSave>(places.calls[kFromSave]);
                HookCall<FindName>(places.calls[kFindName]);
            }
            HookNames<UpdateTrees>(kUpdateTrees);
            [&]<int... I>(std::integer_sequence<int, I...>) { ((places.moved[I] ? HookCall<PluginOf<I>>(places.moved[I]) : void()), ...); }(
                std::make_integer_sequence<int, 4>());
            ChangeInstructions();
            HookLate<Again>(kBranchQuest);
            HookLate<Again>(kCellWorld);
            HookLate<IsOfficial>(kOfficial);
            HookLate<ListCells>(kConsoleCells);
            HookLate<Again>(kUniqueNPC);
            HookLate<ReadTried>(kTriedPair);
            HookLate<SameOrder<0>>(kSameOrder);
            HookLate<SameOrder<1>>(kSameOrder + 1);
            HookFlags();
            ReplaceFunctions(vr);
            ReplaceSKSE();
            if (!vr && places.header) HookHeader();
        }
    }

    RE::TESFileCollection& Loaded() {
        return vrLists ? *vrLists : REL::RelocateMember<RE::TESFileCollection>(RE::TESDataHandler::GetSingleton(), 0xD70, 0);
    }

    // Skyrim VR: DLLs can also get SkyrimVRESL's lists through an interface, as its header for them says: they ask for it with this
    // message. The second function of each interface returns the lists: it is replaced by one that returns those in shown
    void HandOut() {
        struct {
            void* (*get)(unsigned int) = nullptr;
        } message;
        SKSE::GetMessagingInterface()->Dispatch(0xEACB2BEF, &message, sizeof(void*), "SkyrimVRESL");
        if (!message.get) return;
        constexpr auto give = +[](void*) -> const void* { return shown.data.data() + 0xD70; };
        for (const unsigned int revision : {1, 2})
            if (const void* one = message.get(revision))
                REL::safe_write(*static_cast<const std::uintptr_t*>(one) + sizeof(void*), &give, sizeof(give));
    }

    RE::TESFile* Owner(std::uint32_t formID) {
        if (sharedAt[formID >> 24]) {
            const Part* part = Find(formID);
            return part && part->plugin ? part->plugin->file : nullptr;
        }
        RE::TESFile* file = In(Loaded(), formID);
        // Behind the light plugins in that list are those that share, which no light FormID belongs to
        return formID >> 24 == kLightIndex && file && !file->IsLight() ? nullptr : file;
    }

    RE::TESFile* Shown(std::uint8_t place) {
        return !shown.full.empty() && place < *reinterpret_cast<const std::uint32_t*>(shown.data.data() + 0xD80) ? shown.full[place]
                                                                                                                 : nullptr;
    }
    const void* ShownToScripts() { return shown.full.empty() ? nullptr : shown.scriptsData.data(); }
    bool IsSharer(const RE::TESFile* file) { return Of(file) != nullptr; }
    bool Full(const void* file) {
        const auto found = sharers.find(static_cast<const RE::TESFile*>(file));
        return found != sharers.end() && !found->second.light;
    }
    const void* ShownLights() { return shown.full.empty() ? nullptr : shown.lightsData.data(); }
    const void* Shown(bool whole) { return shown.full.empty() ? nullptr : whole ? shown.wholeData.data() : shown.data.data(); }

    bool Shares(std::uint8_t index) { return sharedAt[index] != nullptr; }

    bool Owns(const RE::TESFile* file, std::uint32_t formID) {
        const Part* part = Find(formID);
        return part && part->plugin && part->plugin == Of(file);
    }

    std::uint32_t FromCoSave(std::uint32_t saved) {
        std::uint32_t now = 0;
        return ResolveFormID(saved, &now) ? now : 0;
    }

    std::uint32_t Number(const RE::TESFile* file, std::uint32_t raw) {
        if (const Sharer* plugin = Of(file)) {
            // A DLL that goes through a plugin file asks for the record that the game has just read. The game has turned that FormID into
            // the one of now already
            if (const std::uint32_t now = file->currentform.formID; raw == (now & 0xFFFFFF) && Owns(file, now)) return raw;
            // A light plugin has no such number: a setting for an older version of it, when it was a full one. The game would cut the
            // number to three digits, but a FormID that the DLL makes itself finds nothing
            if (plugin->light && raw > 0xFFF) return 0;
            if (plugin->light) raw &= 0xFFF;
            ToRuntime(file, &raw);
            raw = raw == kMissing ? 0 : raw & 0xFFFFFF;
        }
        return raw;
    }

    std::uint32_t FormID(const RE::TESFile* file, std::uint32_t raw) {
        if (REL::Module::IsVR()) {
            ToRuntime(file, &raw);
        } else {
            static const REL::Relocation<void(const RE::TESFile*, std::uint32_t*)> convert{
                REL::RelocationID(k597.toRuntime.id, kNow.toRuntime.id)};  // ToRuntime, or the game's own
            convert(file, &raw);
        }
        return raw == kMissing ? 0 : raw;
    }

    std::uint32_t Original(std::uint32_t formID) { return Raw(formID) & (formID >> 24 == kLightIndex ? 0xFFF : 0xFFFFFF); }

    bool StandsForIndex(const RE::TESFile* file) {
        const Index* index = sharedAt[file->compileIndex];
        return index && index->file == file;
    }

    void SaveMap(SKSE::SerializationInterface* save) {
        if (map.All().empty()) return;
        if (!formerIndexes.empty()) {
            RE::SendHUDMessage::ShowHUDMessage("This save does not need Index Mapper NG any more");
            SKSE::log::info("saved without the map: this save does not need Index Mapper NG any more");
            return;
        }
        const std::string text = map.Whole();
        if (!save->WriteRecord(Shared::kCoSave, 1, text.data(), static_cast<std::uint32_t>(text.size())))
            SKSE::log::error("The map could not be written into the co-save");
    }

    std::uint32_t TreeFormID(std::uint32_t formID) {
        const std::uint32_t raw = formID & 0xFFFFFF;
        const auto isTree = [](std::uint32_t id) { return IsTree(RE::TESForm::LookupByID(id)); };
        auto at = std::ranges::lower_bound(renumbered, raw, {}, &decltype(renumbered)::value_type::first);
        if (at == renumbered.end() || at->first != raw || isTree(raw) || isTree(formID)) return formID;
        for (; at != renumbered.end() && at->first == raw; ++at) {
            std::uint32_t now = raw;
            ToRuntime(at->second, &now);
            if (isTree(now)) return now;
        }
        return formID;
    }

    std::filesystem::path MapPath() {
        char path[0x104]{};
        RE::BSWin32SaveDataSystemUtility::GetSingleton()->PrepareFileSavePath("IndexMapperNG", path, false, false);
        return std::filesystem::path(path).replace_extension(".map");
    }

    const char* Install(Settings wanted, const SKSE::LoadInterface* skse) {
        settings = std::move(wanted);
        const bool vr = REL::Module::IsVR();
        const REL::Version version = REL::Module::get().version();
        if (version == REL::Version{1, 5, 97, 0}) game = &k597;
        else if (version == REL::Version{1, 6, 640, 0}) game = &k640;
        else if (version == REL::Version{1, 6, 1170, 0} || version == REL::Version{1, 6, 1179, 0} || version == REL::Version{1, 7, 104, 0})
            game = &kNow;
        else if (version == REL::Version{1, 4, 15, 0}) game = &kVR;
        else return "this game version is not supported";
        const auto* coSave =
            static_cast<SKSE::detail::SKSESerializationInterface*>(skse->QueryInterface(SKSE::LoadInterface::kSerialization));
        if (!coSave) return "SKSE has no co-save interface";
        if (vr) {
            if (const auto vresl = GetModuleHandleW(L"skyrimvresl"))
                handsOut.function = reinterpret_cast<std::uintptr_t>(GetProcAddress(vresl, "GetCompiledFileCollectionExtern"));
            if (!handsOut.function) return "it needs SkyrimVRESL in Skyrim VR, which is not installed";
        }

        const auto all = []<std::size_t Count>(const std::array<Spot, Count>& spots) {
            std::array<std::uintptr_t, Count> addresses;
            std::ranges::transform(spots, addresses.begin(), &Spot::address);
            return addresses;
        };
        places = {game->toRuntime.address(), game->header.address(), game->matches.address(), game->block.address(),
            game->subBlock.address(), game->flags.address(),
            all(game->calls), all(game->moved), all(game->loops), all(game->masks), all(game->late),
            reinterpret_cast<std::uintptr_t>(coSave->ResolveFormId), reinterpret_cast<std::uintptr_t>(coSave->ResolveHandle)};
        if (version == REL::Version{1, 7, 104, 0}) {
            places.loops[0] -= 0xF;
            places.late[kOfficial] += 3;
            places.masks[0] += 0xA;
            places.masks[1] += 0xA;
        }
        // Tested here so that a wrong game is known early. CheckGame does it again before anything shares, as another DLL may change the
        // code until
        // then
        if (!AsExpected()) return "the game's code is not as expected, or another DLL has changed it (IndexMapperNG.log says where)";

        // The game opens every plugin file in Data before it knows which are active, and keeps the active ones open. Its C runtime allows
        // 512 open files unless it is told otherwise. The game takes plugins that it could not open for missing ones
        if (const auto runtime = GetModuleHandleW(L"ucrtbase.dll"))
            if (const auto setMax = reinterpret_cast<int (*)(int)>(GetProcAddress(runtime, "_setmaxstdio")))
                if (setMax(8192) != 8192) SKSE::log::warn("the limit on open files could not be raised");

        HookCall<ResolveMasters>(places.calls[kResolveMasters]);
        HookCall<Finish>(places.calls[kFinish]);
        if (!vr) {
            HookCall<AddFile>(places.calls[kAddFile]);
        } else {
            // The game has the code of this function written out there, and SkyrimVRESL has replaced it with its own function, which goes
            // on being used for plugins that do not share. mov rcx, rdi (the TESDataHandler); mov rdx, rbx (the plugin); call; jmp behind
            // that code
            AddFile::original = At(kAddFileVR).address();
            Put(places.calls[kAddFile], {0x48, 0x8B, 0xCF, 0x48, 0x8B, 0xD3}, AddFile::Call, {0xEB, 0x16});
            handsOut.Take();
        }
        return nullptr;
    }
}
