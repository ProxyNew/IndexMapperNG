// Patches for single mods, for what the handlers in Redirect.cpp cannot do.
//
// Most DLLs need nothing here: Dlls.cpp finds how they use an index, and Redirect.cpp changes the instruction. The mods in this file do
// something of their own with it. They keep a table of plugins by index, sort plugins by it, use a FormID's first digits as a name for a
// plugin, or keep FormIDs in files or in the co-save. Each of these was read by hand, and gets handlers for exactly its code.
//
// These patches go away when the authors of the mods use the API (docs/API.md): a DLL that exports IndexMapperNG_Aware is not looked at.
//   One mod:      delete its row in Patches() at the end of this file, its handlers, and its check sums in Dlls::Reviewed.
//   All of them:  delete ModPatches.cpp and ModPatches.h, and in Redirect.cpp everything that has to do with Module::patch, and the call
//                 of CorrectSites. The compiler finds these places.
//
// To read it, begin with Place and ModPatch in ModPatches.h, then take a mod's row in Patches() and the handlers that it names. The
// handlers are in the order of the rows.
//
// What nearly all handlers have in common:
//   - They change something only for a plugin that shares its index. For any other the DLL's own instructions are run. Where a handler does
//     the work in every case, it says "Always".
//   - A DLL that uses the index as a name for a plugin gets the plugin's tag instead (Engine::Tag). That is a number that only this
//     plugin has, and larger than any index. Where the DLL makes a FormID of it, a handler takes the tag and asks the map.
//   - Numbers that go into a file, or beside a plugin's name, are the numbers in the plugin file, not those that the records have now.
#include "ModPatches.h"

#include "API.h"
#include "Engine.h"
#include "Map.h"

#include <map>
#include <mutex>
#include <unordered_map>

namespace Redirect {
    namespace {
        // ---- What the handlers are made of ----

        // Goes on elsewhere: at the place + to
        void GoTo(Registers* at, const Hook* hook, std::int32_t to) { at->next = hook->At(to); }
        // The same, with the distance from the row
        void GoOn(Registers* at, const Hook* hook) { GoTo(at, hook, hook->site.disp); }
        // The usual end of a handler. patched: it has done the work, and goes on elsewhere. Else the DLL's own instructions are run
        void Go(Registers* at, const Hook* hook, bool patched, std::int32_t to) { at->next = patched ? hook->At(to) : hook->after; }
        void Go(Registers* at, const Hook* hook, bool patched) { Go(at, hook, patched, hook->site.disp); }

        // Whether the FormID's first two digits are a shared index
        bool OnShared(std::uint32_t formID) { return Engine::Shares(static_cast<std::uint8_t>(formID >> 24)); }
        // The plugin of a FormID on a shared index. Null: the index is not shared, or no plugin has the record
        const RE::TESFile* SharingOwner(std::uint32_t formID) { return OnShared(formID) ? Engine::Owner(formID) : nullptr; }
        // For a FormID on a shared index, the number in the plugin file. Any other FormID stays as it is
        std::uint32_t InFile(std::uint32_t formID) { return OnShared(formID) ? Engine::Original(formID) & 0xFFFFFF : formID; }
        // The FormID of the form at this address
        std::uint32_t FormIDAt(std::uint64_t form) { return *reinterpret_cast<const std::uint32_t*>(form + 0x14); }

        const RE::TESFile* Named(std::string_view name) { return RE::TESDataHandler::GetSingleton()->LookupModByName(name); }
        // The plugin with this name, when it shares. Else null
        const RE::TESFile* SharingNamed(const char* name) {
            const RE::TESFile* file = name ? Named(name) : nullptr;
            return file && Engine::Shares(file->compileIndex) ? file : nullptr;
        }

        // The number that light plugins have in a DLL's table, FE000 + slot, for one that does not share. For others the index or the tag
        std::uint32_t KeyWithSlot(const RE::TESFile* file) {
            const std::uint32_t tag = Engine::Tag(file);
            return tag > 0xFF || !file->IsLight() ? tag : 0xFE000 | file->smallFileCompileIndex;
        }

        // Has any record another FormID now than in the save that is loaded?
        bool Renumbered() {
            const auto& [forms, lock] = RE::TESForm::GetAllForms();
            const RE::BSReadLockGuard guard(lock);
            return forms && std::ranges::any_of(*forms, [](const auto& form) { return Engine::FromCoSave(form.first) != form.first; });
        }

        // ---- Handlers that several mods use ----

        // The first digits of the FormID in One are a key for its plugin: they become the tag
        template <Register One>
        void KeyOfFormID(Registers* at, const Hook* hook) {
            const RE::TESFile* file = SharingOwner(at->Low(One));
            if (file) at->reg[One] = Engine::Tag(file);
            Go(at, hook, file);
        }
        // The index of the plugin in File is such a key: To gets the tag
        template <Register File, Register To>
        void KeyOfPlugin(Registers* at, const Hook* hook) {
            const auto* file = at->File(File);
            const bool shares = Engine::Shares(file->compileIndex);
            if (shares) at->reg[To] = Engine::Tag(file);
            Go(at, hook, shares);
        }
        // One: a FormID that the DLL cuts the number out of next. That gets the number in the plugin file
        template <Register One>
        void NumberInFile(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(One);
            if (OnShared(formID)) at->reg[One] = (formID & 0xFF000000) | InFile(formID);
            at->next = hook->after;
        }
        // Dlls.cpp takes the number that is cut out here for one of the game's, but it is from a file or a text: nothing is to be changed
        void AsWritten(Registers* at, const Hook* hook) { at->next = hook->after; }
        // rax gets the plugin of the FormID in ecx
        void PluginOfFormID(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rcx);
            if (OnShared(formID)) at->Point(rax, Engine::Owner(formID));
            Go(at, hook, OnShared(formID));
        }

        // The DLL looks a FormID of the co-save up in its own table of the plugins that the save had. The map does that instead. Always
        template <Register From, Register To>
        void SavedRegister(Registers* at, const Hook* hook) {
            at->reg[To] = Engine::FromCoSave(at->Low(From));
            GoOn(at, hook);
        }
        // The DLL has read FormIDs from the co-save, and takes them as they are. Each gets the FormID that the record has now. Always
        template <class... T>
        void Saved(Registers* at, const Hook* hook, T&... formIDs) {
            ((formIDs = Engine::FromCoSave(formIDs)), ...);
            at->next = hook->after;
        }
        // The same for a FormID at [Base+Offset]
        template <Register Base, std::ptrdiff_t Offset>
        void SavedAt(Registers* at, const Hook* hook) {
            Saved(at, hook, at->Memory<std::uint32_t>(Base, Offset));
        }
        // The same for FormIDs at [rsp+Offsets]
        template <std::ptrdiff_t... Offsets>
        void SavedOnStack(Registers* at, const Hook* hook) {
            Saved(at, hook, at->Stack<std::uint32_t>(Offsets)...);
        }

        // ---- Immersive Equipment Displays ----

        // A number for each plugin that shares, which no index and no slot has
        std::uint64_t TableTag(const RE::TESFile* file) { return 0x1000000ULL | static_cast<std::uint64_t>(API::Place(file)) << 8; }

        // The table is filled. movzx ecx, [rsi+478h]: rsi has the plugin, ecx gets its key
        void TableKey(Registers* at, const Hook* hook) {
            const auto* file = at->File(rsi);
            at->reg[rcx] = Engine::Shares(file->compileIndex) ? TableTag(file) : file->compileIndex;
            at->next = hook->after;
        }
        // The table is searched. shr eax, 18h: eax has a FormID and gets the key of its plugin
        void TablePlace(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rax);
            const RE::TESFile* file = SharingOwner(formID);
            at->reg[rax] = file ? TableTag(file) : formID >> 24;
            at->next = hook->after;
        }
        // The number that is written beside the plugin's name. and edx, [rsi]: edx has the mask, [rsi] the FormID
        void TableWrite(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Memory<const std::uint32_t>(rsi);
            at->reg[rdx] = at->Low(rdx) & (OnShared(formID) ? Engine::Original(formID) : formID);
            at->next = hook->after;
        }
        // The same is read. rax: the plugin's row in the table. Its index is at [rax+4]. [rax+10h] points to something that has the
        // plugin's name, a std::string, at +8. Place::number: the register with the number
        void TableRead(Registers* at, const Hook* hook) {
            const auto* row = reinterpret_cast<const std::uint8_t*>(at->reg[rax]);
            auto& number = at->reg[hook->site.to];
            if (Engine::Shares(row[4])) {
                const auto* name = reinterpret_cast<const std::string*>(*reinterpret_cast<const std::uint8_t* const*>(row + 0x10) + 8);
                if (const RE::TESFile* file = Named(name->c_str()))
                    number = Engine::Number(file, static_cast<std::uint32_t>(number) & 0xFFFFFF);
            }
            at->next = hook->after;
        }

        // ---- PapyrusUtil 3.9 ----

        // rsi: a form. rdx gets its plugin, for the name in its files. Without that the DLL takes it from the game's list by the index
        void StoragePlugin(Registers* at, const Hook* hook) {
            const RE::TESFile* file = SharingOwner(FormIDAt(at->reg[rsi]));
            if (file) at->Point(rdx, file);
            Go(at, hook, file);
        }

        // ---- SSE Display Tweaks ----

        // rsi: the plugin. To gets its place in the table. Always
        template <Register To>
        void ScreenTable(Registers* at, const Hook* hook) {
            at->reg[To] = KeyWithSlot(at->File(rsi));
            GoOn(at, hook);
        }
        // Screen: the loading screen. edx gets the place of its plugin. Always
        template <Register Screen>
        void ScreenPlugin(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Memory<const RE::TESForm>(Screen).GetFormID();
            const RE::TESFile* file = formID >> 24 == 0xFF ? nullptr : Engine::Owner(formID);
            at->reg[rdx] = file ? KeyWithSlot(file) : 0xFFFFFFFF;  // that is in no table
            GoOn(at, hook);
        }

        // ---- SmartTalk ----

        // rdx: the plugin. eax gets its tag, for the tables of the quest filter. Always
        void QuestTag(Registers* at, const Hook* hook) {
            at->reg[rax] = Engine::Tag(at->File(rdx));
            GoOn(at, hook);
        }
        // [rdi+10h]: a tag, or what the DLL has for other plugins. rax gets the plugin. Always
        void QuestPlugin(Registers* at, const Hook* hook) {
            const auto tag = at->Memory<const std::uint32_t>(rdi, 0x10);
            const RE::TESFile* file = Engine::Tagged(tag);
            auto* data = RE::TESDataHandler::GetSingleton();
            if (!file)
                file = tag >= 0xFE000 ? data->LookupLoadedLightModByIndex(static_cast<std::uint16_t>(tag & 0xFFF))
                                      : data->LookupLoadedModByIndex(static_cast<std::uint8_t>(tag));
            at->Point(rax, file);
            GoOn(at, hook);
        }
        // The FormID of a number out of a plugin file. tag: the plugin's tag, its index, or FE000 + slot
        std::uint32_t QuestFormID(std::uint32_t tag, std::uint32_t raw) {
            if (const RE::TESFile* file = Engine::Tagged(tag)) {
                const std::uint32_t formID = Engine::FormID(file, raw & 0xFFFFFF);
                return formID ? formID : 0xFFFFFFFF;  // no such record: the DLL's own answer when the plugin is not there
            }
            return tag < 0xFE000 ? tag << 24 | (raw & 0xFFFFFF) : ((tag + 0xFFF02000) | 0xFFFFE000) << 12 | (raw & 0xFFF);
        }
        // One: the tag, and gets the FormID. edx: the FormID as it is in the plugin file. Always
        template <Register One>
        void QuestJoin(Registers* at, const Hook* hook) {
            at->reg[One] = QuestFormID(at->Low(One), at->Low(rdx));
            GoOn(at, hook);
        }
        // [rax+30h]: the tag. r13d: the number. eax gets the FormID. Always
        void QuestRead(Registers* at, const Hook* hook) {
            at->reg[rax] = QuestFormID(at->Memory<const std::uint32_t>(rax, 0x30), at->Low(r13));
            GoOn(at, hook);
        }
        // r14d: a FormID, and gets the number in the plugin file. ecx gets the tag to look for. Always
        void QuestSplit(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(r14);
            at->reg[rcx] = formID < 0xFE000000 ? formID >> 24 : formID >> 12;
            if (OnShared(formID)) {
                const RE::TESFile* file = Engine::Owner(formID);
                at->reg[rcx] = file ? Engine::Tag(file) : 0xFFFFFFFF;
                at->reg[r14] = Engine::Original(formID) & 0xFFFFFF;
            }
            GoOn(at, hook);
        }

        // ---- Soaking Wet ----

        // rdi: a plugin's name, a std::string, with the number at [rdi+20h]. ecx gets the FormID, 0 when the plugin is not active. Always
        void WetFormID(Registers* at, const Hook* hook) {
            const auto* file = Named(at->Memory<const std::string>(rdi).c_str());
            at->reg[rcx] = file && file->compileIndex != 0xFF
                               ? Engine::FormID(file, at->Memory<const std::uint32_t>(rdi, 0x20) & 0xFFFFFF)
                               : 0;
            GoOn(at, hook);
        }

        // ---- Smart Harvest ----

        // The table is filled. r14: the plugin. ecx gets the first digits of its FormIDs, or its tag. Always
        void HarvestTable(Registers* at, const Hook* hook) {
            const auto* file = at->File(r14);
            const std::uint32_t tag = Engine::Tag(file);
            at->reg[rcx] = tag > 0xFF ? tag : tag << 24 | static_cast<std::uint32_t>(file->smallFileCompileIndex) << 12;
            GoOn(at, hook);
        }
        // and One, FF000000h: a FormID becomes what the table has. Always
        template <Register One>
        void HarvestKey(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(One);
            const RE::TESFile* file = SharingOwner(formID);
            at->reg[One] = file ? Engine::Tag(file) : formID & 0xFF000000;
            GoOn(at, hook);
        }

        // ---- Enhanced Console ----

        // edx: the first digits in the table, or a tag. ecx: a FormID as it is in the plugin file, and gets the one of now
        void ConsoleFormID(Registers* at, const Hook* hook) {
            const RE::TESFile* file = Engine::Tagged(at->Low(rdx));
            if (file) {
                const std::uint32_t formID = Engine::FormID(file, at->Low(rcx) & 0xFFFFFF);
                at->reg[rcx] = formID ? formID : 0xFFFFFFFF;  // with that the DLL leaves the record out
            }
            Go(at, hook, file);
        }

        // ---- SwiftPotion NG ----

        // r13: a plugin's name out of the settings. [rsp+34h]: the number beside it, and gets the FormID
        void PotionFormID(Registers* at, const Hook* hook) {
            const RE::TESFile* file = Named(reinterpret_cast<const char*>(at->reg[r13]));
            const bool shares = file && Engine::Shares(file->compileIndex);
            auto& number = at->Stack<std::uint32_t>(0x34);
            if (shares) {
                number = Engine::FormID(file, number & 0xFFFFFF);
                if (!number) number = std::uint32_t{file->compileIndex} << 24;
            }
            Go(at, hook, shares);
        }

        // ---- NFF Adventures ----

        // rdx: a form. rax gets its plugin, esi the number in the plugin file
        void AdventureForm(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[rdx]);
            if (OnShared(formID)) {
                at->Point(rax, Engine::Owner(formID));
                at->reg[rsi] = InFile(formID);
            }
            Go(at, hook, OnShared(formID));
        }

        // ---- Floating Subtitles ----

        // File: the plugin. ecx: the number of a text in it. To gets the key of the text, for which the DLL has 64 bits of room. Always
        template <Register File, Register To>
        void SubtitleKey(Registers* at, const Hook* hook) {
            at->reg[To] = std::uint64_t{KeyWithSlot(at->File(File))} << 32 | at->Low(rcx);
            GoOn(at, hook);
        }

        // ---- SKSE for Skyrim VR ----

        // It lists a plugin's weapons, books and so on. It takes the records whose first byte is the plugin's index, and finds that index
        // by counting the game's files
        thread_local const RE::TESFile* listed = nullptr;  // the plugin it was asked for
        // Instead of the whole function that finds the index. rdx: the plugin's name. al gets the index. Always
        void ListIndex(Registers* at, const Hook* hook) {
            const auto* name = reinterpret_cast<const char*>(at->reg[rdx]);
            listed = name ? Named(name) : nullptr;
            at->reg[rax] = listed ? listed->compileIndex : 0xFF;
            at->next = hook->ret;
        }
        // movzx eax, byte ptr [Form+17h]. The instruction behind it compares eax with Index. Always
        template <Register Form, Register Index>
        void ListForm(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Memory<const RE::TESForm>(Form).GetFormID();
            const std::uint32_t index = at->Low(Index);
            // 100h is no index, so that a record of another plugin is left out
            at->reg[rax] = formID >> 24 == index && Engine::Owner(formID) != listed ? 0x100 : formID >> 24;
            at->next = hook->after;
        }

        // ---- Beeing Female NG ----

        // movzx r8d, byte ptr [rbx+478h]: rbx has the plugin whose quests are looked for
        void QuestFile(Registers* at, const Hook* hook) {
            listed = at->File(rbx);
            at->next = hook->after;
        }
        // cmp byte ptr [Form+17h], r8b; jne: is this quest that plugin's? Always
        template <Register Form>
        void QuestOfFile(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[Form]);
            const bool same = formID >> 24 == (at->Low(r8) & 0xFF) && (!OnShared(formID) || Engine::Owner(formID) == listed);
            GoTo(at, hook, same ? 6 : hook->site.disp);
        }

        // ---- JContainers VR ----

        // rbx: the plugin. esi: the number, and gets the one of now. The DLL puts the index to it
        void ContainerNumber(Registers* at, const Hook* hook) {
            if (const auto* file = at->File(rbx); Engine::Shares(file->compileIndex))
                at->reg[rsi] = Engine::Number(file, at->Low(rsi) & 0xFFFFFF);
            at->next = hook->after;
        }
        // 4.1.2: [rsp+30h]: the plugin's name, a std::string_view. esi: the number. eax gets the FormID. The DLL knows an index for the
        // name here, or that there is none
        void ContainerFormID(Registers* at, const Hook* hook) {
            const std::string name(at->Stack<const char*>(0x30), at->Stack<std::size_t>(0x38));
            const RE::TESFile* file = Named(name);
            const bool shares = file && file->compileIndex != 0xFF && Engine::IsSharer(file);
            if (shares) at->reg[rax] = Engine::FormID(file, at->Low(rsi) & 0xFFFFFF);
            Go(at, hook, shares, 0x17);
        }
        // JContainers NG: [rsp+A8h]: the plugin's name, a std::string. ebx: the number. ecx gets the FormID. The replaced code has a short
        // jump, so that it cannot be run elsewhere: byte 1 of what rax points to says whether the DLL knows a full plugin's index. Always
        void ContainerNG(Registers* at, const Hook* hook) {
            const RE::TESFile* file = Named(at->Stack<std::string>(0xA8));
            const bool shares = file && file->compileIndex != 0xFF && Engine::IsSharer(file);
            if (shares) at->reg[rcx] = Engine::FormID(file, at->Low(rbx));
            GoTo(at, hook, shares ? 0x2F : at->Memory<const std::uint8_t>(rax, 1) ? 6 : 0x10);
        }

        // ---- Dynamic Form Lists ----

        // and FormID, Mask, with the result in To. rdi: the form's first file. When the record is another plugin's, To gets 0, which the
        // DLL refuses. Always
        template <Register To, Register FormID, Register Mask>
        void NumberForFile(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(FormID);
            const bool other = OnShared(formID) && reinterpret_cast<std::uint64_t>(Engine::Owner(formID)) != at->reg[rdi];
            at->reg[To] = other ? 0 : InFile(formID) & at->Low(Mask);
            at->next = hook->after;
        }

        // ---- Outfit Gallery ----

        // and Mask, [rsp+Offset]: there is the FormID. Mask gets the number in the plugin file. Always
        template <Register Mask, std::ptrdiff_t Offset>
        void NumberOnStack(Registers* at, const Hook* hook) {
            at->reg[Mask] = at->Low(Mask) & InFile(at->Stack<std::uint32_t>(Offset));
            at->next = hook->after;
        }

        // ---- Object Manipulator ----

        // The DLL tries one FormID after the other until one fits a key of its older files. Each is Tried | r8d: r13d is the plugin's index
        // in the highest byte, Tried is a part of that, and r8d the number. The whole index means the record that is looked for. [rsp+80h]:
        // the plugin. ecx gets the FormID
        template <Register Tried>
        void TryFormID(Registers* at, const Hook* hook) {
            const std::uint32_t base = at->Low(r13);
            const bool shares = at->Low(Tried) == base && OnShared(base);
            if (shares) at->reg[rcx] = Engine::FormID(at->Stack<const RE::TESFile*>(0x80), at->Low(r8) & 0xFFFFFF);
            Go(at, hook, shares);
        }

        // ---- Skyrim Outfit Equipment System NG ----

        // r13: a form. rsi gets its plugin. The DLL takes it from a list by the index: that list has plugins at other places now. Always
        void OutfitPlugin(Registers* at, const Hook* hook) {
            at->Point(rsi, Engine::Owner(FormIDAt(at->reg[r13])));
            GoOn(at, hook);
        }

        // ---- KuNeruNomu (ESDPlugin.dll) ----

        // Is the record in FormID one of EatingSleepingDrinking.esp? The DLL compares the first digits with those in Prefix. It goes on at
        // the row's to for its own records, and at Other for the rest
        template <Register FormID, Register Prefix, std::int32_t Other>
        void OwnRecord(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(FormID);
            const bool same = OnShared(formID) && (formID & 0xFF000000) == at->Low(Prefix);
            const bool own = same && Engine::Owner(formID) == Named("EatingSleepingDrinking.esp");
            Go(at, hook, same, own ? hook->site.disp : Other);
        }

        // ---- Dynamic Leveled Lists, Dynamic Container Loot, PurpleMapFix ----

        // Sorts plugins in the order they load: full ones first, as their indexes are, then light ones. The entries of shared indexes,
        // which are no plugins, are before all
        void SortPlugins(std::uint64_t begin, std::uint64_t end) {
            const auto place = [](const RE::TESFile* file) {
                const bool light = file->IsLight() && !Engine::Shares(file->compileIndex);
                return std::pair{light, light                          ? file->smallFileCompileIndex
                                        : Engine::StandsForIndex(file) ? 0
                                                                       : API::Place(file) + 1};
            };
            std::stable_sort(reinterpret_cast<const RE::TESFile**>(begin), reinterpret_cast<const RE::TESFile**>(end),
                [&](const auto* a, const auto* b) { return place(a) < place(b); });
        }
        // Instead of the call of std::sort. rcx and rdx: begin and end of the list. Always
        void Sort(Registers* at, const Hook* hook) {
            SortPlugins(at->reg[rcx], at->reg[rdx]);
            GoOn(at, hook);
        }
        // Dynamic Container Loot: rdx: a plugin. r8d: a number out of its file. eax gets the FormID, which is compared with a record's
        void LootFormID(Registers* at, const Hook* hook) {
            const auto* file = at->File(rdx);
            const bool shares = Engine::Shares(file->compileIndex);
            if (shares) at->reg[rax] = Engine::FormID(file, at->Low(r8));
            Go(at, hook, shares);
        }
        // PurpleMapFix: begin and end of the list are at [rbp-58h]. Instead of a test whether it is sorted, and std::sort. Always
        void MapSort(Registers* at, const Hook* hook) {
            const auto* ends = &at->Memory<const std::uint64_t>(rbp, -0x58);
            SortPlugins(ends[0], ends[1]);
            GoOn(at, hook);
        }

        // ---- AddItemMenu SE ----

        // Its menu has a page for each plugin, with a page number of 16 bits. Light plugins have their slot there, 0 to FFF, and full ones
        // FF00 + index. One that shares gets a number between those
        constexpr std::uint32_t kSharingPages = 0x1000;

        // rsi: the plugin. eax gets its key: the tag. Always
        void MenuKey(Registers* at, const Hook* hook) {
            at->reg[rax] = Engine::Tag(at->File(rsi));
            GoTo(at, hook, 7);
        }
        // r8: the plugin. ebx gets the page number. Always
        void MenuPage(Registers* at, const Hook* hook) {
            const auto* file = at->File(r8);
            at->reg[rbx] = Engine::IsSharer(file) ? kSharingPages + (Engine::Tag(file) & 0xFFFFF) : 0xFF00u | file->compileIndex;
            GoTo(at, hook, 0x0E);
        }
        // esi: the page number. edx gets the key again
        void MenuKeyOfPage(Registers* at, const Hook* hook) {
            const std::uint32_t page = at->reg[rsi] & 0xFFFF;
            const bool shares = page >= kSharingPages && page < 0xFF00;
            if (shares) at->reg[rdx] = 0x200000 + (page - kSharingPages);
            Go(at, hook, shares, 0x22);
        }
        // eax: the FormID of a record. [r15+8]: the plugin of the page. The DLL asks in eleven loops whether they belong together, by the
        // first digits: it goes on with a comparison of eax and ecx
        void MenuSamePlugin(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rax);
            if (!OnShared(formID)) return Go(at, hook, false, 0);
            const auto* file = at->Memory<const RE::TESFile* const>(r15, 8);
            at->reg[rax] = 1;
            at->reg[rcx] = file && file->compileIndex == formID >> 24 && Engine::Owner(formID) == file;
            GoTo(at, hook, 0x45);
        }

        // ---- DovaStash ----

        // Its table of plugins has only one row for a shared index. ebx: a FormID. rbx gets the plugin and esi the number in the plugin
        // file
        void StashPlugin(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rbx);
            const RE::TESFile* file = SharingOwner(formID);
            if (file) {
                at->Point(rbx, file);
                at->reg[rsi] = InFile(formID);
            }
            Go(at, hook, OnShared(formID), file ? hook->site.disp : 0xE5);  // no plugin has the record: the DLL's way for that
        }
        // The table's rows of light plugins, by slot. r15: a plugin of the light list, where those that share are too. They get rows behind
        // all slots. r13d gets the row. Always
        void StashSlot(Registers* at, const Hook* hook) {
            const auto* file = at->File(r15);
            at->reg[r13] = Engine::IsSharer(file) ? 0x1000 + (Engine::Tag(file) & 0xFFFFF) : file->smallFileCompileIndex;
            GoTo(at, hook, 8);
        }

        // ---- SimpleBleedoutKO ----

        // The DLL makes the FormID of a certain record of its own plugin: the index in ecx, moved up, and the number Raw. File: the plugin
        template <Register File, std::uint32_t Raw>
        void FixedFormID(Registers* at, const Hook* hook) {
            const auto* file = at->File(File);
            const bool shares = Engine::Shares(file->compileIndex);
            if (shares) at->reg[rcx] = Engine::FormID(file, Raw);
            Go(at, hook, shares);
        }
        // ecx: a FormID out of an older save. The DLL takes the digits away that are a light plugin's slot. On a shared index they are a
        // part of the number and stay
        void KeepDigits(Registers* at, const Hook* hook) { Go(at, hook, OnShared(at->Low(rcx))); }

        // ---- RoadsBetween, 3D HUD Quest Markers, Know Your Skyrim, Where Is It ----

        // These read plugin files themselves. They keep the first digits of each plugin's FormIDs, or its index, and put numbers out of the
        // files to it. For a plugin that shares they keep its tag

        // base: a plugin's first digits, or its tag. raw: a FormID as it is in the plugin file
        std::uint32_t Join(std::uint32_t base, std::uint32_t raw) {
            if (const RE::TESFile* file = Engine::Tagged(base)) return Engine::FormID(file, raw & 0xFFFFFF);
            return base | (raw & (base >> 24 == 0xFE ? 0xFFF : 0xFFFFFF));
        }
        // RoadsBetween: Base and Number as above. To gets the FormID
        template <Register Base, Register Number, Register To>
        void JoinBase(Registers* at, const Hook* hook) {
            const std::uint32_t base = at->Low(Base);
            const bool shares = Engine::Tagged(base) != nullptr;
            if (shares) at->reg[To] = Join(base, at->Low(Number));
            Go(at, hook, shares);
        }
        // Know Your Skyrim: r8 has the rows, 8 bytes each, that begin with the index or the tag. rcx: which row. edx: the number. eax gets
        // the FormID
        void JoinRow(Registers* at, const Hook* hook) {
            const std::uint64_t row = at->reg[r8] + at->reg[rcx] * 8;
            const RE::TESFile* file = Engine::Tagged(*reinterpret_cast<const std::uint32_t*>(row));
            if (file) at->reg[rax] = Engine::FormID(file, at->Low(rdx) & 0xFFFFFF);
            Go(at, hook, file);
        }
        // 3D HUD Quest Markers keeps a row for each plugin, that begins with its name. The FormID of a number in that plugin's file. 0: the
        // plugin of the number, which can be a master, does not share
        std::uint32_t MarkerFormID(std::uint64_t row, std::uint32_t raw) {
            // A lookup by name takes long, and the DLL asks for many records of one plugin in turn
            thread_local std::string last;
            thread_local const RE::TESFile* file = nullptr;
            const auto& name = *reinterpret_cast<const std::string*>(row);
            if (last != name) {
                last = name;
                file = Named(name.c_str());
            }
            const RE::TESFile* plugin = file && raw >> 24 < file->masterCount ? file->masterPtrs[raw >> 24] : file;
            if (!plugin || !Engine::Shares(plugin->compileIndex)) return 0;
            const std::uint32_t formID = Engine::FormID(plugin, raw & 0xFFFFFF);
            return formID ? formID : std::uint32_t{plugin->compileIndex} << 24;  // no record has the number 0
        }
        // Row: the plugin's row. Number: the register with the FormID as it is in the file; kInRow: it is at [rdi+20h]. To gets the FormID.
        // Rows without to: the DLL has made a FormID already, and only that is put right
        constexpr Register kInRow{-1};
        template <Register Row, Register Number, Register To>
        void MarkerRecord(Registers* at, const Hook* hook) {
            const std::uint32_t formID = MarkerFormID(
                at->reg[Row], Number == kInRow ? at->Memory<const std::uint32_t>(rdi, 0x20) : at->Low(Number == kInRow ? rax : Number));
            if (formID) at->reg[To] = formID;
            Go(at, hook, formID && hook->site.disp);
        }

        // Where Is It has rows with index and light slot. Only light plugins use the slot. One that shares gets the number of its tag
        // there, counted from 1, and another full plugin 0. File: the plugin. To gets the slot. Always
        template <Register File, Register To>
        void RowSlot(Registers* at, const Hook* hook) {
            const auto* file = at->File(File);
            const std::uint32_t tag = Engine::Tag(file);
            at->reg[To] = Engine::Tagged(tag) ? tag - 0x1FFFFF : file->IsLight() ? file->smallFileCompileIndex : 0;
            GoOn(at, hook);
        }
        // Row: a full plugin's row, with its slot at +Slot. Number: the number. To gets the FormID
        template <Register Row, Register Number, Register To, int Slot>
        void RowJoin(Registers* at, const Hook* hook) {
            const std::uint32_t own = at->Memory<const std::uint16_t>(Row, Slot);
            if (own) at->reg[To] = Join(0x1FFFFF + own, at->Low(Number));
            Go(at, hook, own);
        }
        // The entry of a shared index is no plugin file: the DLL would report that it cannot open it. File: the plugin
        template <Register File>
        void RowSkip(Registers* at, const Hook* hook) {
            Go(at, hook, Engine::StandsForIndex(at->File(File)));
        }

        // ---- STFU ----

        // It has a table of plugins by name. At +30h the row has whether the plugin is light, and at +32h the slot or the index. The DLL
        // goes through the light list, where plugins that share are too. r13 is at the slot of such a plugin, 47Ah into the TESFile
        const RE::TESFile* AtSlot(const Registers* at) { return reinterpret_cast<const RE::TESFile*>(at->reg[r13] - 0x47A); }
        // rcx: the row. dil: what the DLL has for +31h. r12w: the slot. One that shares gets the row of a full plugin. Always
        void BlockedRow(Registers* at, const Hook* hook) {
            const RE::TESFile* file = AtSlot(at);
            const bool shares = Engine::IsSharer(file);
            auto* row = reinterpret_cast<std::uint8_t*>(at->reg[rcx]);
            row[0x30] = !shares;
            row[0x31] = static_cast<std::uint8_t>(at->reg[rdi]);
            *reinterpret_cast<std::uint16_t*>(row + 0x32) = shares ? file->compileIndex : static_cast<std::uint16_t>(at->reg[r12]);
            GoTo(at, hook, 0x0D);
        }
        // Behind that the DLL keeps the name by slot: not that of one that shares. The replaced instructions are mov r8, r13 and
        // lea rdx, [rsp+40h]. Always
        void BlockedSlot(Registers* at, const Hook* hook) {
            const bool shares = Engine::IsSharer(AtSlot(at));
            at->reg[r8] = at->reg[r13];
            at->Point(rdx, &at->Stack<std::uint8_t>(0x40));
            GoTo(at, hook, shares ? hook->site.disp : 8);
        }
        // Writes a record as number and name. esi: the FormID, and gets the number in the plugin file. edi: the index. rdx gets the name, a
        // std::string, and r9d the mask for the number
        void BlockedText(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rsi);
            const bool shares = Engine::Shares(static_cast<std::uint8_t>(at->reg[rdi]));
            if (shares) {
                static std::mutex lock;
                static std::map<const RE::TESFile*, std::string> names;  // a map: the DLL has the address of a name for longer
                const RE::TESFile* file = Engine::Owner(formID);
                const std::scoped_lock locked(lock);
                at->reg[rdx] = file ? reinterpret_cast<std::uint64_t>(&names.try_emplace(file, file->fileName).first->second) : 0;
                at->reg[rsi] = InFile(formID);
                at->reg[r9] = 0xFFFFFF;
            }
            Go(at, hook, shares);
        }
        // Reads such a text. ebx: the index, and gets the FormID. [rdi+10h]: the plugin's name. [rbp-49h]: the number
        void BlockedFormID(Registers* at, const Hook* hook) {
            const bool shares = Engine::Shares(static_cast<std::uint8_t>(at->reg[rbx]));
            if (shares) {
                const RE::TESFile* file = SharingNamed(at->Memory<const std::string>(rdi, 0x10).c_str());
                at->reg[rbx] = file ? Engine::FormID(file, at->Memory<const std::uint32_t>(rbp, -0x49) & 0xFFFFFF) : 0;
            }
            Go(at, hook, shares);
        }

        // ---- EasyOutfit ----

        // rbx: the plugin's name, a std::string. The DLL has looked for the record by name and number and found nothing. Now it would try
        // the index and the number: that is left out for a plugin that shares
        void NoSecondTry(Registers* at, const Hook* hook) {
            Go(at, hook, SharingNamed(at->Memory<const std::string>(rbx).c_str()));
        }

        // ---- Dragonborn Voice Control ----

        // rdi: the plugin's name. ebx: the number. edx gets the FormID. [rsp+30h] gets the index, and 1 in the byte behind it: there is one
        void VoiceFormID(Registers* at, const Hook* hook) {
            const RE::TESFile* file = SharingNamed(reinterpret_cast<const char*>(at->reg[rdi]));
            if (file) {
                at->reg[rdx] = Engine::FormID(file, at->Low(rbx) & 0xFFFFFF);
                at->Stack<std::uint16_t>(0x30) = 0x100 | file->compileIndex;
            }
            Go(at, hook, file);
        }

        // ---- Dynamic Wetness ----

        // Reading its file. rbp: the plugin's name. ebx: the FormID from the file, and gets the one of now
        void WetnessRead(Registers* at, const Hook* hook) {
            const RE::TESFile* file = SharingNamed(reinterpret_cast<const char*>(at->reg[rbp]));
            const std::uint32_t old = at->Low(rbx);
            if (file) {
                const std::uint32_t formID = Engine::FormID(file, old & (old >> 24 == 0xFE ? 0xFFF : 0xFFFFFF));
                at->reg[rbx] = formID ? formID : std::uint32_t{file->compileIndex} << 24;
            }
            Go(at, hook, file);
        }
        // Writing it. rdi: the row, that begins with the plugin's name. r9d: the FormID, and gets the number in the plugin file. When the
        // name is not that of the record's plugin, the row is of a plugin that is not loaded, and stays as it is
        void WetnessWrite(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(r9);
            const RE::TESFile* file = SharingOwner(formID);
            if (file && file == SharingNamed(at->Memory<const std::string>(rdi).c_str()))
                at->reg[r9] = (formID & 0xFF000000) | InFile(formID);
            at->next = hook->after;
        }

        // ---- Heliosphan ----

        // esi: a FormID, and gets the number in the plugin file. rax gets the plugin
        void TextOfFormID(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rsi);
            if (OnShared(formID)) {
                at->Point(rax, Engine::Owner(formID));
                // The DLL's next step cuts the number by these two, and asks the map if there is an index left
                at->reg[rbx] = formID & 0xFF000000;
                at->reg[r14] = 0xFFF;
                at->reg[rsi] = InFile(formID);
            }
            Go(at, hook, OnShared(formID));
        }

        // ---- Faction Wardrobe ----

        // and r8d, [rdx+14h]; add rax, 58h: rdx has a form, r8d a mask. r8d gets the number in the plugin file. Always
        void WardrobeNumber(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[rdx]);
            at->reg[r8] = OnShared(formID) ? InFile(formID) : at->Low(r8) & formID;
            at->reg[rax] += 0x58;
            GoTo(at, hook, 8);
        }

        // ---- Walk With Me (Wayfarer.dll) ----

        // r14: a form. ecx gets the number in the plugin file
        void WayfarerNumber(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[r14]);
            if (OnShared(formID)) at->reg[rcx] = InFile(formID);
            Go(at, hook, OnShared(formID));
        }

        // ---- RFAB Survival Layer (_RSL_Core.dll) ----

        // rbx: a form. Is it one of RFAB_SurvivalLayer.esp? The code there has relative addresses and cannot be run elsewhere. Always
        void SurvivalRecord(Registers* at, const Hook* hook) {
            const auto* file = Named("RFAB_SurvivalLayer.esp");
            GoTo(at, hook, file && Engine::Owner(FormIDAt(at->reg[rbx])) == file ? hook->site.disp : 0x4F);
        }

        // ---- Home Sweet Home ----

        // rbx: a form, or null. rax gets the name of its plugin
        void NameOfFormPlugin(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->reg[rbx] ? FormIDAt(at->reg[rbx]) : 0;
            const RE::TESFile* file = SharingOwner(formID);
            if (OnShared(formID)) at->Point(rax, file ? file->fileName : "");
            Go(at, hook, OnShared(formID));
        }

        // ---- Gourmet AutoPatch ----

        // rax: a plugin. The DLL compares al + r12d to know which of two loads later: r12d gets the place in the load order. Always
        void GourmetPlace(Registers* at, const Hook* hook) {
            at->reg[r12] = API::Place(at->File(rax));
            at->reg[rax] = 0;
            GoOn(at, hook);
        }

        // ---- IntelEngine ----

        // The table is filled. [rsp+30h]: the plugin. eax gets its key. Always
        void PortraitTable(Registers* at, const Hook* hook) {
            at->reg[rax] = KeyWithSlot(at->Stack<const RE::TESFile*>(0x30));
            GoOn(at, hook);
        }
        // The table is searched. [rsp+A0h]: a FormID. [rsp+34h] gets the key of its plugin. Always
        void PortraitKey(Registers* at, const Hook* hook) {
            const auto formID = at->Stack<std::uint32_t>(0xA0);
            const RE::TESFile* file = formID >> 24 == 0xFF ? nullptr : Engine::Owner(formID);
            at->Stack<std::uint32_t>(0x34) = file ? KeyWithSlot(file) : 0xFFFFFFFF;
            GoOn(at, hook);
        }

        // ---- CinemaEngine ----

        // It has a table of a plugin's masters, 8 bytes each at [rbp-50h]: the first digits of the FormIDs, or the tag, and a byte that is
        // 1 for a full plugin

        // r13: a form. r15d gets the FormID as it is in the plugin file: the place of the form's plugin in the table, and the number there
        void FormIDInFile(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[r13]);
            const RE::TESFile* file = SharingOwner(formID);
            const auto isThis = [&](std::uint32_t i) {
                return file && at->Memory<const std::uint8_t>(rbp, -0x4C + static_cast<std::ptrdiff_t>(i) * 8) == 1 &&
                       at->Memory<const std::uint32_t>(rbp, -0x50 + static_cast<std::ptrdiff_t>(i) * 8) == Engine::Tag(file);
            };
            std::uint32_t i = 0;
            while (i < 0xFE && !isThis(i)) ++i;
            if (OnShared(formID) && i < 0xFE) at->reg[r15] = i << 24 | InFile(formID);
            Go(at, hook, OnShared(formID), i < 0xFE ? hook->site.disp : 0x7A9);  // it is not in the table: the DLL's way for that
        }
        // The other way. [r13+rdx*8+40h]: the entry in such a table. Number: the number. To gets the FormID
        template <Register Number, Register To>
        void FormIDInGame(Registers* at, const Hook* hook) {
            const RE::TESFile* file = Engine::Tagged(*reinterpret_cast<const std::uint32_t*>(at->reg[r13] + at->reg[rdx] * 8 + 0x40));
            if (file) at->reg[To] = Engine::FormID(file, at->Low(Number) & 0xFFFFFF);
            Go(at, hook, file);
        }

        // ---- MORWHA ----

        // r14: a form. rax: the plugin that the DLL found for it, or null. Always
        void HeadPartPlugin(Registers* at, const Hook* hook) {
            if (const RE::TESFile* file = SharingOwner(FormIDAt(at->reg[r14]))) at->Point(rax, file);
            GoTo(at, hook, at->reg[rax] ? hook->site.disp : 5);
        }
        // Of two plugins the one with the higher rank wins
        std::uint32_t Rank(const RE::TESFile* file) {
            return file->IsLight() && !Engine::Shares(file->compileIndex) ? 0xFE0000 | file->smallFileCompileIndex : API::Place(file);
        }
        // rsi: a plugin. edi gets its rank. The replaced code keeps rdi on the stack before that. Always
        void RankSavingRdi(Registers* at, const Hook* hook) {
            at->Stack<std::uint64_t>(0x38) = at->reg[rdi];
            at->reg[rdi] = Rank(at->File(rsi));
            GoOn(at, hook);
        }
        // r8: a plugin. ebx gets its rank. Always
        void RankInRbx(Registers* at, const Hook* hook) {
            at->reg[rbx] = Rank(at->File(r8));
            GoOn(at, hook);
        }

        // ---- Open Animation Replacer RE ----

        // It counts indexes up, and takes the first plugin with each of them. Engine::Shown has the list where each plugin that shares has
        // a place of its own

        // dil: the index, now a place. rax: a plugin. Is it the one at that place? Always
        void PluginAtPlace(Registers* at, const Hook* hook) {
            const auto place = static_cast<std::uint8_t>(at->reg[rdi]);
            const auto* file = at->File(rax);
            const bool same = Engine::Shown(false) ? Engine::Shown(place) == file : file->compileIndex == place;
            GoTo(at, hook, same ? hook->site.disp : -0x1E);
        }
        // movzx ecx, byte ptr [rax+D80h]: how many plugins the TESDataHandler in rax has. Always
        void PluginCount(Registers* at, const Hook* hook) {
            const auto* shown = static_cast<const std::uint8_t*>(Engine::Shown(false));
            at->reg[rcx] = (shown ? shown : reinterpret_cast<const std::uint8_t*>(at->reg[rax]))[0xD80];
            GoOn(at, hook);
        }
        // add rdx, D80h: where that count is, for the DLL's list of all plugins. Always
        void PluginCountAddress(Registers* at, const Hook* hook) {
            const void* shown = Engine::Shown(false);
            if (shown) at->Point(rdx, shown);
            at->reg[rdx] += 0xD80;
            GoOn(at, hook);
        }
        // Takes the index from the FormID in [rbp+1C8h], for its file of all records
        void NumberInPlace(Registers* at, const Hook* hook) {
            auto& number = at->Memory<std::uint32_t>(rbp, 0x1C8);
            const bool shared = OnShared(number);
            if (shared) number = InFile(number);
            Go(at, hook, shared);
        }

        // ---- NPCs Use Potions ----

        // It has an ID for each plugin: the first digits of its FormIDs. One that shares gets a number behind them, from 1 on: it is its
        // own, and small enough that the DLL does not take it for a light plugin's
        std::uint32_t IDOfSharer(const RE::TESFile* file) {
            const std::uint32_t tag = Engine::Tag(file);
            return std::uint32_t{file->compileIndex} << 24 | (tag > 0xFF ? tag - 0x1FFFFF : 0);
        }
        // The ID of a FormID's plugin
        std::uint32_t PluginID(std::uint32_t formID) {
            const RE::TESFile* file = SharingOwner(formID);
            return file ? IDOfSharer(file) : formID & 0xFF000000;
        }

        // The DLL goes through all indexes once and makes an ID for the plugin of each. For a shared index it goes through all plugins that
        // have it: turn is the one it is at, counted as tags are
        std::uint32_t turn = 0;
        // The next plugin with this index, from turn on. Null: there is no more
        RE::TESFile* Turn(std::uint8_t index) {
            while (RE::TESFile* file = Engine::Tagged(0x200000 + turn)) {
                if (file->compileIndex == index) return file;
                ++turn;
            }
            return nullptr;
        }
        // r14d: the index. rax gets its plugin. Always
        void LoopFile(Registers* at, const Hook* hook) {
            const std::uint32_t index = at->Low(r14);
            const auto shared = static_cast<std::uint8_t>(index);
            at->Point(rax, index >= 0xFE ? nullptr : Engine::Shares(shared) ? Turn(shared) : Engine::Owner(index << 24));
            GoOn(at, hook);
        }
        // rbx: the plugin's name, which is 58h into the TESFile. eax gets the ID
        void LoopID(Registers* at, const Hook* hook) {
            const auto* file = reinterpret_cast<const RE::TESFile*>(at->reg[rbx] - 0x58);
            const bool shares = Engine::Shares(file->compileIndex);
            if (shares) at->reg[rax] = IDOfSharer(file);
            Go(at, hook, shares);
        }
        // The loop's end. r14: the index. It goes back with the same index while there are more plugins with it
        void LoopNext(Registers* at, const Hook* hook) {
            const auto index = static_cast<std::uint8_t>(at->reg[r14]);
            const bool more = Engine::Shares(index) && (++turn, Turn(index));
            if (!more) turn = 0;
            Go(at, hook, more);
        }

        // edx: a FormID, whose plugin's name is asked for. It becomes the ID, and the code goes on in the function that names an ID
        void NameOfFormID(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rdx);
            if (OnShared(formID)) at->reg[rdx] = PluginID(formID);
            Go(at, hook, OnShared(formID));
        }
        // and One, FF000000h: a FormID becomes the ID of its plugin
        template <Register One>
        void IDOfFormID(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(One);
            if (OnShared(formID)) at->reg[One] = PluginID(formID);
            Go(at, hook, OnShared(formID));
        }

        // The DLL lists the forms of a plugin. eax: the ID. rax gets the plugin. IDs of light plugins are left to the DLL
        void FormsPlugin(Registers* at, const Hook* hook) {
            const std::uint32_t id = at->Low(rax);
            const bool full = id < 0xFE000000;
            if (full)
                at->Point(rax, !OnShared(id)   ? Engine::Owner(id)
                               : id & 0xFFFFFF ? Engine::Tagged(0x1FFFFF + (id & 0xFFFFFF))
                                               : nullptr);
            Go(at, hook, full);
        }
        // rcx: the plugin. esi gets what the first digits of its forms are compared with
        void FormsID(Registers* at, const Hook* hook) {
            const auto* file = at->File(rcx);
            const bool shares = Engine::Shares(file->compileIndex);
            if (shares) at->reg[rsi] = IDOfSharer(file);
            Go(at, hook, shares);
        }
        // rax: a form. ebp: the mask for its first digits. ecx gets them
        void FormsMatch(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[rax]);
            const bool shared = OnShared(formID) && at->Low(rbp) == 0xFF000000;
            if (shared) at->reg[rcx] = PluginID(formID);
            Go(at, hook, shared);
        }

        // ---- Equipment Toggle ----

        // Its file for each save has actors by FormID, and beside them a list of plugins with their indexes. An actor of a plugin that
        // shares is written as "0xFormID|number in the plugin file|plugin", and found by the last two again

        // A plugin's record now, by the number in its file. 0: the plugin is not active, or has no such record
        std::uint32_t RecordOf(const RE::TESFile* file, std::uint32_t number) {
            if (!file || file->compileIndex == 0xFF || (file->IsLight() && number > 0xFFF)) return 0;
            // The plugin is a light one since an update, and the number is from before
            if (Engine::Shares(file->compileIndex) && !Engine::Number(file, number)) return 0;
            const std::uint32_t formID = Engine::FormID(file, number);
            return OnShared(formID) && Engine::Owner(formID) != file ? 0 : formID;
        }
        // eax: the FormID to write. [rbp-39h] and [rbp-31h] get the text and its length, which the DLL uses as a format
        void ToggleWrite(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rax);
            const RE::TESFile* file = SharingOwner(formID);
            if (file) {
                thread_local std::string text;
                text = std::format("0x{:X}|{:X}|", formID, InFile(formID));
                for (const char* one = file->fileName; *one; ++one) text.append(*one == '{' || *one == '}' ? 2 : 1, *one);
                at->Memory<const char*>(rbp, -0x39) = text.c_str();
                at->Memory<std::uint64_t>(rbp, -0x31) = text.size();
            }
            Go(at, hook, file);
        }
        // [rbp+70h]: where the FormID ends in a text that was read. When there is a | the rest is as above. r14d and [rsp+20h] get the
        // FormID
        void ToggleRead(Registers* at, const Hook* hook) {
            const char* end = at->Memory<const char* const>(rbp, 0x70);
            const bool named = *end == '|';
            std::uint32_t formID = 0;
            if (named) {
                char* name = nullptr;
                const auto number = static_cast<std::uint32_t>(std::strtoul(end + 1, &name, 16));
                if (*name == '|') formID = RecordOf(Named(name + 1), number);
                at->Stack<std::uint32_t>(0x20) = formID;
                at->reg[r14] = formID;
            }
            Go(at, hook, named, formID ? hook->site.disp : 0xAD4);  // no such record: the actor is left out
        }
        // A file from before the plugin shared: the actor has the FormID of that time. [r8+14h]: what the list of plugins has for its
        // plugin now, the tag. r14d: the old FormID. [rsp+20h] gets the one of now
        void ToggleReadOld(Registers* at, const Hook* hook) {
            const RE::TESFile* file = Engine::Tagged(at->Memory<const std::uint32_t>(r8, 0x14));
            const std::uint32_t saved = at->Low(r14);
            const std::uint32_t formID = file ? RecordOf(file, saved & (saved >> 24 == 0xFE ? 0xFFF : 0xFFFFFF)) : 0;
            if (file) at->Stack<std::uint32_t>(0x20) = formID;
            Go(at, hook, file, formID ? hook->site.disp : 0xA05);
        }

        // ---- CHIM ----

        // CHIM sends the list of plugins to its server, which finds a FormID's plugin by the first digits. The game's own list has an entry
        // for each shared index, that stands for all plugins on it. CHIM gets that list, and FormIDs stay as they are: a FormID on a shared
        // index is a record of that entry for the server

        // The name of such an entry without what changes with every plugin, as the server keeps it for good: the first three words
        std::string EntryName(const RE::TESFile* entry) {
            const std::string name = entry->fileName;
            std::size_t end = 0;
            for (int word = 0; word < 3 && end != std::string::npos; ++word) end = name.find(' ', end + 1);
            return end == std::string::npos ? name : name.substr(0, end) + ".esm";
        }
        // Start and count of the game's list go to rdi and rsi. The DLL leaves the light list out when the one that it was shown is empty.
        // Then the full list that it was shown has all plugins, and is right as it is
        template <bool Light>
        void GameList(Registers* at, const Hook* hook) {
            const auto& all = Engine::Loaded();
            const void* shown = Engine::Shown(false);
            const bool shares = shown && !REL::RelocateMember<RE::TESFileCollection>(shown, 0xD70, 0xD70).smallFiles.empty();
            if (shares) {
                at->Point(rdi, Light ? all.smallFiles.data() : all.files.data());
                at->reg[rsi] = Light ? all.smallFiles.size() : all.files.size();
            }
            Go(at, hook, shares);
        }
        // rdx: a plugin. eax gets its first digits. One that shares gets its tag, which no FormID has: what the server asks by its name is
        // not found then
        void ServerDigits(Registers* at, const Hook* hook) {
            const auto* file = at->File(rdx);
            const bool shares = Engine::Shares(file->compileIndex) && !Engine::StandsForIndex(file);
            if (shares) at->reg[rax] = Engine::Tag(file);
            Go(at, hook, shares);
        }
        // r14: a plugin. rdx and r8 get its name and the length of that, for an entry of a shared index
        void ServerName(Registers* at, const Hook* hook) {
            const auto* file = at->File(r14);
            const bool entry = Engine::StandsForIndex(file);
            if (entry) {
                thread_local std::string name;
                name = EntryName(file);
                at->Point(rdx, name.c_str());
                at->reg[r8] = name.size();
            }
            Go(at, hook, entry);
        }

        // ---- CHIM 4 ----

        // File: a plugin. To gets its name. Instead of an instruction that adds 58h, where a TESFile has the name. Always
        template <Register File, Register To>
        void NameOfPlugin(Registers* at, const Hook* hook) {
            const auto* file = at->File(File);
            thread_local std::string name;
            if (Engine::StandsForIndex(file)) {
                name = EntryName(file);
                at->Point(To, name.c_str());
            } else {
                at->Point(To, file->fileName);
            }
            at->next = hook->after;
        }
        // The DLL looks for a plugin by its name, a std::string_view that View points to. A name out of EntryName becomes the whole name
        // again
        template <Register View>
        void NameInGame(Registers* at, const Hook* hook) {
            auto& name = at->Memory<std::string_view>(View);
            if (name.size() > 14 && _strnicmp(name.data(), "IndexMapperNG ", 14) == 0)
                for (const RE::TESFile* file : Engine::Loaded().files)
                    if (const std::string own = Engine::StandsForIndex(file) ? EntryName(file) : "";
                        own.size() == name.size() && _strnicmp(own.data(), name.data(), own.size()) == 0) {
                        name = file->fileName;
                        break;
                    }
            at->next = hook->after;
        }

        // The game's light list has the light plugins, and those that share behind them. The server refuses first digits that two plugins
        // have. So those that share get light slots that no FormID has, as far as there are any: their place in the list. Nothing for a
        // plugin that does not share. place: the address of the plugin's entry in the list
        std::optional<std::uint64_t> LightPlace(std::uint64_t place, const RE::TESFile* file) {
            if (!file || !Engine::Shares(file->compileIndex)) return {};
            return (place - reinterpret_cast<std::uint64_t>(Engine::Loaded().smallFiles.data())) / sizeof(file);
        }
        // mov rsi, [rbx]: rbx is at an entry of the list. When there are no more slots rsi gets null, and the DLL leaves the plugin out.
        // Always
        void LightNext(Registers* at, const Hook* hook) {
            const auto* file = at->Memory<const RE::TESFile* const>(rbx);
            at->Point(rsi, LightPlace(at->reg[rbx], file).value_or(0) > 0xFFF ? nullptr : file);
            at->next = hook->after;
        }
        // movzx edx, word ptr [rsi+47Ah]: the slot of the plugin. Always
        void LightSlot(Registers* at, const Hook* hook) {
            const auto* file = at->File(rsi);
            at->reg[rdx] = LightPlace(at->reg[rbx], file).value_or(file->smallFileCompileIndex);
            at->next = hook->after;
        }
        // r15d: a FormID out of a plugin file. rbx: the plugin's row, with its name in small letters at +10h and the first digits at +30h.
        // eax gets the FormID, 0 when there is no such record
        void ReadFormID(Registers* at, const Hook* hook) {
            const bool shares = OnShared(at->Memory<const std::uint32_t>(rbx, 0x30));
            if (shares) {
                const auto& name = at->Memory<const std::string>(rbx, 0x10);
                thread_local std::unordered_map<std::string, const RE::TESFile*> plugins;
                const auto [plugin, added] = plugins.try_emplace(name);
                if (added) plugin->second = SharingNamed(name.c_str());
                at->reg[rax] = plugin->second ? Engine::FormID(plugin->second, at->Low(r15) & 0xFFFFFF) : 0;
            }
            Go(at, hook, shares);
        }

        // ---- MARAS ----

        // rax: a faction of its own plugin. edx gets the key of the plugin. The rest is TablePlace: it makes the same of the factions that
        // are compared with it. Always
        void OwnFaction(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[rax]);
            const RE::TESFile* file = SharingOwner(formID);
            at->reg[rdx] = file ? TableTag(file) : formID >> 24;
            GoOn(at, hook);
        }

        // ---- Heart of Magic (SpellLearning.dll) ----

        // rax: a quest. Is it of the plugin whose name the DLL keeps? That name has no fixed address: an instruction D9h bytes before the
        // place, mov rbx, [name], has it
        void QuestOfPlugin(Registers* at, const Hook* hook) {
            const std::uint32_t formID = FormIDAt(at->reg[rax]);
            const std::uint8_t* load = hook->base + hook->site.at - 0xD9;
            if (load[0] != 0x48 || load[1] != 0x8B || load[2] != 0x1D) return Go(at, hook, false, 0);
            const auto* name = *reinterpret_cast<const char* const*>(load + 7 + *reinterpret_cast<const std::int32_t*>(load + 3));
            const bool own = OnShared(formID) && name && Engine::Owner(formID) == Named(name);
            Go(at, hook, OnShared(formID), own ? hook->site.disp : 0x1E8);
        }

        // ---- Sky Save System Ultra ----

        // cmp rbx, [rsp+70h]; jne: was the plugin of a save found in the load order? It counts as found while a save can have shared
        // indexes
        void NoneMissing(Registers* at, const Hook* hook) { Go(at, hook, Engine::InSaves(), 0x33); }
        // rax: the list of missing plugins, begin and end. They go to rbx and rdi: an empty list while a save can have shared indexes.
        // Always
        void NoneMissingList(Registers* at, const Hook* hook) {
            const auto* list = reinterpret_cast<const std::uint64_t*>(at->reg[rax]);
            at->reg[rbx] = list[0];
            at->reg[rdi] = list[Engine::InSaves() ? 0 : 1];
            GoTo(at, hook, 7);
        }

        // ---- Free Camera Framework ----

        // [rbx]: the plugin of the script that calls. eax gets its tag. Always
        void CallerTag(Registers* at, const Hook* hook) {
            at->reg[rax] = Engine::Tag(at->Memory<const RE::TESFile* const>(rbx));
            GoTo(at, hook, 0x0A);
        }

        // ---- RaceMenu 0.5.0 ----

        // ebx: a FormID. The DLL looks for its plugin in the game's list, with a count of one byte. rax gets the plugin
        void FaceRecordPlugin(Registers* at, const Hook* hook) {
            const RE::TESFile* file = SharingOwner(at->Low(rbx));
            if (file) at->Point(rax, file);
            Go(at, hook, file);
        }
        // edi: a FormID, and gets the number in the plugin file. r8 gets the plugin. Both go into presets
        void FacePresetPlugin(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(rdi);
            const RE::TESFile* file = SharingOwner(formID);
            if (file) {
                at->Point(r8, file);
                at->reg[rdi] = InFile(formID);
            }
            Go(at, hook, file);
        }

        // ---- JContainers-NG (JContainersNG.dll) ----

        // edi: a FormID. The DLL asks an object of its own for the name of the plugin with that index: [rbp-1] gets the text, [rbp+7] its
        // length and [rbp+0Fh] whether there is one. Goes on behind that call
        void NameForFile(Registers* at, const Hook* hook) {
            const RE::TESFile* file = SharingOwner(at->Low(rdi));
            if (file) {
                at->Memory<const char*>(rbp, -1) = file->fileName;
                at->Memory<std::uint64_t>(rbp, 7) = std::strlen(file->fileName);
                at->Memory<bool>(rbp, 0xF) = true;
            }
            Go(at, hook, file != nullptr);
        }

        // ---- OStim ----

        // The DLL has found the plugin in rax in the list of light ones, and it is a full one that shares. ecx: the number. The FormID goes
        // to the stack. Always
        void SceneFormID(Registers* at, const Hook* hook) {
            const auto* file = at->File(rax);
            at->Stack<std::uint32_t>(0x40) = std::uint32_t{file->compileIndex} << 24 | Engine::Number(file, at->Low(rcx));
            GoTo(at, hook, 0x1E);
        }
        // The same with the number in edi, that gets the FormID. Always
        void SceneFormIDInRdi(Registers* at, const Hook* hook) {
            const auto* file = at->File(rax);
            at->reg[rdi] = std::uint32_t{file->compileIndex} << 24 | Engine::Number(file, at->Low(rdi));
            GoTo(at, hook, 0x20);
        }

        // ---- OMilkEconomy ----

        // It keeps the progress of actors in a file beside each save, under their FormIDs as text, and writes that all the time. After a
        // change of FormIDs the save has the old ones until the game is saved again. The file has to keep them as long
        bool saveIsOlder = false;
        // The file is read
        void MilkLoad(Registers* at, const Hook* hook) {
            saveIsOlder = Renumbered();
            at->next = hook->after;
        }
        // eax: a FormID from the file
        void MilkFormID(Registers* at, const Hook* hook) {
            at->reg[rax] = Engine::FromCoSave(at->Low(rax));
            at->next = hook->after;
        }
        // or al, bl; jne: is there something to write? mov rcx, [rbp-40h] is the instruction behind these. Always
        void MilkWrite(Registers* at, const Hook* hook) {
            at->reg[rcx] = at->Memory<const std::uint64_t>(rbp, -0x40);
            GoTo(at, hook, !saveIsOlder && static_cast<std::uint8_t>(at->reg[rax] | at->reg[rbx]) ? 0x14 : 8);
        }
        // The game was saved. When the save had a name, whose length is at [rbp-9], the DLL goes on with the file of the new save
        void MilkGameSaved(Registers* at, const Hook* hook) {
            if (at->Memory<const std::uint64_t>(rbp, -9)) saveIsOlder = false;
            at->next = hook->after;
        }

        // ---- SunHelm Individual Follower Needs ----

        // It keeps a follower's FormID in two global variables of 16 bits each, which are in the save. ecx and ebx: the two halves. rsi is
        // behind the two variables. They get the FormID of now at once, as the game can be saved before the DLL writes them again. Always
        void NeedsFormID(Registers* at, const Hook* hook) {
            const std::uint32_t saved = at->Low(rcx) << 16 | at->Low(rbx);
            const std::uint32_t formID = Engine::refused ? saved : Engine::FromCoSave(saved);
            at->reg[rcx] = formID;
            const auto write = [&](std::int32_t slot, std::uint32_t half) {
                auto* global = at->Memory<RE::TESGlobal* const>(rsi, slot);
                if (global->value == static_cast<float>(half)) return;
                global->value = static_cast<float>(half);
                global->AddChange(1);
            };
            write(-0x18, formID & 0xFFFF);
            write(-0x10, formID >> 16);
            if (formID) at->Memory<std::uint32_t>(rbp, 0x6F) = formID;
            GoTo(at, hook, formID ? 0x0E : 0x9E);  // 0: the follower is gone
        }

        // ---- Inventory Injector Improved ----

        // It keeps names and icons in the co-save by FormID, and makes them anew after a change of its settings: cmp [rbp-41h], rax; jne. A
        // change of FormIDs counts as one too. Always
        void IconsCurrent(Registers* at, const Hook* hook) {
            GoTo(at, hook, at->Memory<const std::uint64_t>(rbp, -0x41) == at->reg[rax] && !Renumbered() ? 6 : 0xE);
        }

        // ---- True Faction System ----

        // Who has seen the player: a FormID at [rsp+40h] and one at [rbp-60h]
        void SavedWitness(Registers* at, const Hook* hook) {
            Saved(at, hook, at->Stack<std::uint32_t>(0x40), at->Memory<std::uint32_t>(rbp, -0x60));
        }

        // ---- SkyrimNet (SkyrimNet.dll) ----

        // r12d: a FormID. The DLL takes the plugin at that index from a list into rbx, for its name, and leaves when there is none. Goes on
        // behind that
        void PluginForMark(Registers* at, const Hook* hook) {
            const std::uint32_t formID = at->Low(r12);
            if (OnShared(formID)) at->Point(rbx, Engine::Owner(formID));
            Go(at, hook, OnShared(formID));
        }

        // ---- Follower Forage, Easy Distribution Framework, Modex ----

        // File: a plugin file. The FormID of its current record, at 290h there, is the game's already. The DLL takes it for one with a place
        // among the masters and calls a function for that. eax gets it as it is. Always goes on behind that call
        template <Register File>
        void CurrentRecord(Registers* at, const Hook* hook) {
            at->reg[rax] = at->Memory<const std::uint32_t>(File, 0x290);
            GoOn(at, hook);
        }

        // ---- Faster Objects (SkyrimPrecombines.dll) ----

        // The DLL asks for the FormID of a plugin's number 0 once, and counts on from there. A jump on whether it has a table of plugins is
        // left out: without a table it asks for each number. Always
        void AskForEach(Registers* at, const Hook* hook) { GoTo(at, hook, 6); }

        // ---- Community Shaders ----

        // rax: a plugin, and [rbp+17h] a record's number in it. ebx gets the FormID. Always
        void SettingsFormID(Registers* at, const Hook* hook) {
            at->reg[rbx] = Engine::FormID(at->File(rax), at->Memory<const std::uint32_t>(rbp, 0x17));
            GoOn(at, hook);
        }

        // ---- Undaunted, Mundusform ----

        // rcx: a plugin, or a light one, and esi a record's number in it. esi gets the FormID, when the plugin shares
        void AddedFormID(Registers* at, const Hook* hook) {
            const auto* file = at->File(rcx);
            const bool shares = file && Engine::Shares(file->compileIndex);
            if (shares) at->reg[rsi] = Engine::FormID(file, at->Low(rsi) & 0xFFFFFF);
            Go(at, hook, shares);
        }

        // ---- Costume Expansion Framework ----

        // The DLL keeps the FormID of a plugin's number 0 and adds the number, edi. rbx: the plugin's name, a std::string. eax gets the
        // FormID. Always
        void CostumeFormID(Registers* at, const Hook* hook) {
            const auto* file = Named(at->Memory<const std::string>(rbx).c_str());
            at->reg[rax] = file && file->compileIndex != 0xFF ? Engine::FormID(file, at->Low(rdi)) : 0;
            GoTo(at, hook, 5);
        }

        // ---- The patches ----

        const std::vector<ModPatch>& Patches() {
            static const std::vector<ModPatch> patches{
                // -- Mods that Dlls.cpp stops for, known by the functions that it does not understand --

                // Immersive Equipment Displays. It keeps a table of plugins by index, and finds a record's plugin there to write the
                // plugin's name into its files. Without the patch the name is that of another plugin on the index.
                {
                    .functions = {0x5B7F0BD6},
                    .places = {
                        {.handler = TableKey, .skip = 7, .length = 7,
                            .code = "0F B6 8E 78 04 00 00 80 F9 FF 0F 84 ?? ?? ?? ?? 48 8D 46 58"},
                        {.handler = TablePlace, .skip = 3, .length = 8,
                            .code = "C1 E8 18 3D FF 00 00 00 0F 84 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 41 C1 EE 0C"},
                        {.handler = TablePlace, .skip = 3, .length = 5,
                            .code = "C1 E8 18 85 D2 0F 84 ?? ?? ?? ?? 3D FF 00 00 00"},
                        {.handler = TableWrite, .skip = 2, .length = 7,
                            .code = "23 16 48 8D 4C 24 20 E8 ?? ?? ?? ?? 90"},
                        {.handler = TableRead, .length = 6, .number = rdi,
                            .code = "8B 40 04 C1 E0 18 81 E7 FF FF FF 00 0B C7"},
                        {.handler = TableRead, .length = 9, .number = rcx,
                            .code = "8B 40 04 81 E1 FF FF FF 00 C1 E0 18 0B C1"},
                    },
                },
                // PapyrusUtil. It finds out what a FormID of the co-save is now by its own table of the indexes in the save. Without the
                // patch what scripts have stored for a record belongs to another one after a load.
                {
                    .functions = {Dlls::kStorage},
                    .places = {
                        {.handler = SavedRegister<rcx, rax>, .length = 5, .to = 0xEA,
                            .code = "44 8B C1 85 C9 0F 84 DD 00 00 00 C1 E9 18 41 8B C0 81 F9 FF 00 00 00 0F 84 CD 00 00 00 C1 E8 0C"},
                    },
                },
                // PapyrusUtil 3.9: the same. It also writes files with a form's plugin, which it takes from the game's list by the index.
                {
                    .functions = {0x06A814BA, 0x4D5657C2, 0x919BBB34},
                    .places = {
                        // The table of the save's indexes
                        {.handler = SavedRegister<r11, r11>, .length = 9, .to = 0x54,
                            .code = "C1 E9 18 81 F9 FF 00 00 00 74 49 81 F9 FE 00 00 00 75 06 41 8B CB C1 E9 0C"},
                        {.handler = SavedRegister<r11, r11>, .length = 9, .to = 0x59,
                            .code = "C1 E9 18 81 F9 FF 00 00 00 74 4E 81 F9 FE 00 00 00 75 06 41 8B CB C1 E9 0C E8 ?? ?? ?? ?? 8B D0 "
                                    "3D FF 00 00 00 73 14 C1"},
                        {.handler = SavedRegister<r11, r11>, .length = 9, .to = 0x59,
                            .code = "C1 E9 18 81 F9 FF 00 00 00 74 4E 81 F9 FE 00 00 00 75 06 41 8B CB C1 E9 0C E8 ?? ?? ?? ?? 8B D0 "
                                    "3D FF 00 00 00 73 14 41"},
                        {.handler = SavedRegister<r11, r11>, .length = 9, .to = 0x40,
                            .code = "C1 E9 18 81 F9 FF 00 00 00 74 35 81 F9 FE 00 00 00 75 06 41 8B CB C1 E9 0C"},
                        {.handler = SavedRegister<r11, r11>, .length = 9, .to = 0x48,
                            .code = "C1 E9 18 81 F9 FF 00 00 00 74 3D 81 F9 FE 00 00 00 75 06 41 8B CB C1 E9 0C"},
                        // A form's plugin, for its files
                        {.handler = StoragePlugin, .length = 13, .to = 0xD,
                            .code = "8B D1 48 8B 80 70 0D 00 00 48 8B 14 D0 48 83 C2 58"},
                    },
                },
                // SexLabUtil: the same as PapyrusUtil.
                {
                    .functions = {Dlls::kSexLab},
                    .places = {
                        {.handler = SavedRegister<rcx, rcx>, .length = 10, .to = 0x37,
                            .code = "44 8B C1 41 81 E0 FF FF FF 00 C1 E9 18 3A 0D ?? ?? ?? ?? 73 09 0F B6 C1 0F B6 14 18"},
                    },
                },
                // SSE Display Tweaks. It allows or blocks loading screens by their plugin's name, with a table of plugins by index. Without
                // the patch what is set for a plugin counts for another one on the index.
                {
                    .functions = {Dlls::kFilter},
                    .places = {
                        {.handler = ScreenTable<rdi>, .length = 6, .to = 0x1E,
                            .code = "8B 86 38 04 00 00 C1 E8 09 A8 01 75 04 8B F9 EB 0D 0F B7 BE 7A 04 00 00 81 CF 00 E0 0F 00 4D 8B "
                                    "2C 24"},
                        {.handler = ScreenPlugin<rbx>, .length = 10, .to = 0x1E,
                            .code = "0F B6 53 17 81 FA FF 00 00 00 0F 84 ?? ?? ?? ?? 81 FA FE 00 00 00 75 06 8B 53 14 C1 EA 0C 4D 8B "
                                    "50 08"},
                    },
                },
                // The same mod, in the version 0.5.26 that somebody else has built
                {
                    .functions = {0x1EE29264},
                    .places = {
                        {.handler = ScreenTable<rbx>, .length = 6, .to = 0x25, .code = "8B 86 38 04 00 00 C1 E8 09 A8 01 75 0B"},
                        {.handler = ScreenPlugin<r15>, .length = 5, .to = 0x39, .code = "41 0F B6 47 17 3C FF 0F 84"},
                    },
                },
                // SmartTalk. Its quest filter names plugins by their index, in tables and in FormIDs that it reads out of plugin files.
                // Without the patch it finds records of other plugins.
                {
                    .functions = {Dlls::kQuests},
                    .places = {
                        {.handler = QuestTag, .length = 7, .to = 0x7,
                            .code = "0F B6 82 78 04 00 00 EB 0C 0F B7 82 7A 04 00 00 0D 00 E0 0F 00 89 44 24"},
                        {.handler = QuestPlugin, .length = 8, .to = 0x8,
                            .code = "8B 4F 10 E8 ?? ?? ?? ?? 48 85 C0 0F 84 ?? ?? ?? ?? 48 8D 50 58"},
                        {.handler = QuestJoin<rcx>, .length = 6, .to = 0x2A,
                            .code = "81 F9 00 E0 0F 00 72 17 81 C1 00 20 F0 FF 81 C9 00 E0 FF FF C1 E1 0C 81 E2 FF 0F 00 00 EB 09 C1 "
                                    "E1 18 81 E2 FF FF FF 00 0B CA"},
                        {.handler = QuestJoin<rax>, .length = 5, .to = 0x27,
                            .code = "3D 00 E0 0F 00 72 15 05 00 20 F0 FF 0D 00 E0 FF FF C1 E0 0C 81 E2 FF 0F 00 00 EB 09 C1 E0 18 81 "
                                    "E2 FF FF FF 00 0B C2"},
                        {.handler = QuestSplit, .length = 6, .to = 0x16,
                            .code = "41 8B C6 C1 E8 18 41 8B CE C1 E9 0C 41 81 FE 00 00 00 FE 0F 42 C8"},
                        {.handler = QuestRead, .length = 8, .to = 0x1A,
                            .code = "8B 40 30 3D FE 00 00 00 73 05 C1 E0 18 EB 08 0D 00 E0 FF FF C1 E0 0C 41 0B C5"},
                    },
                },
                // Soaking Wet. Its settings name records by plugin and number. It makes FormIDs of them with a table of plugins and their
                // indexes. Without the patch these are records of other plugins.
                {
                    .functions = {Dlls::kWet},
                    .places = {
                        {.handler = WetFormID, .length = 8, .to = 0x6E,
                            .code = "48 8B D7 E8 ?? ?? ?? ?? 4C 8B C8 4C 8B C7 48 8D 54 24 30 48 8D 4C 24 68"},
                    },
                },
                // Smart Harvest. It compares records with plugins by the first digits of their FormIDs, and finds a save's records by a
                // table of the plugins that the save had. Without the patch records of all plugins on the index count as one plugin's.
                {
                    .functions = {Dlls::kHarvest},
                    .places = {
                        {.handler = HarvestTable, .length = 8, .to = 0x18,
                            .code = "41 0F B6 8E 78 04 00 00 C1 E1 18 41 0F B7 86 7A 04 00 00 C1 E0 0C 03 C8 89 4C 24"},
                        {.handler = HarvestKey<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF 3B F0 40 0F 94 C6"},
                        {.handler = HarvestKey<rdi>, .length = 6, .to = 0x6,
                            .code = "81 E7 00 00 00 FF 3B D7 0F 94 C3"},
                        // Records of a save, by the table of its plugins. The code goes on as when nothing has changed since, with the
                        // FormID of now
                        {.handler = SavedRegister<rsi, rsi>, .length = 8, .to = 0x240,
                            .code = "41 80 BE 08 01 00 00 00 0F 84 32 02 00 00 8B FE 81 E7 00 00 00 FE"},
                        {.handler = SavedRegister<rbx, rbx>, .length = 7, .to = 0x58,
                            .code = "80 BF 08 01 00 00 00 74 4F"},
                    },
                },
                // Enhanced Console. It reads EditorIDs and quests out of plugin files, with a table of the first digits of each plugin's
                // FormIDs. Without the patch its search shows one mod's EditorIDs and quest stages at another's records.
                {
                    .functions = {0x21A1797B},
                    .places = {
                        {.handler = KeyOfPlugin<rsi, r14>, .length = 8, .to = 0xC,
                            .code = "44 0F B6 B6 78 04 00 00 41 C1 E6 18 48 8D 4E 58 49 8B C4 48 FF C0"},
                        {.handler = KeyOfPlugin<rdi, rsi>, .length = 7, .to = 0x10,
                            .code = "0F B7 B7 7A 04 00 00 81 CE 00 E0 FF FF C1 E6 0C 48 8D 4F 58"},
                        {.handler = ConsoleFormID, .length = 7, .to = 0x1E,
                            .code = "8B C2 25 00 00 00 FF 3D 00 00 00 FE 75 08 81 E1 FF 0F 00 00"},
                    },
                },
                // SwiftPotion NG. Its blacklist names effects by plugin and number. Without the patch the hotkey passes by a harmless
                // effect of another mod, or takes a potion with a blacklisted one.
                {
                    .functions = {0x64DD270D},
                    .places = {
                        {.handler = PotionFormID, .length = 5, .to = 0xC,
                            .code = "0F B6 44 24 30 C1 E0 18 01 44 24 34 4C 8D 44 24 34 48 8D 94 24 B0 01 00 00"},
                    },
                },
                // NFF Adventures. It keeps records by plugin and number. Without the patch it remembers a follower or a place as another
                // mod's record.
                {
                    .functions = {0x14C7226F},
                    .places = {
                        {.handler = AdventureForm, .length = 5, .to = 0x66,
                            .code = "8B 72 14 8B DE C1 EB 18 81 FB FF 00 00 00 75 09 B1 01 E8 ?? ?? ?? ??"},
                    },
                },
                // Floating Subtitles. It reads the texts of a second language out of all plugins' string files, and makes one key of a
                // plugin's index and a text's number. Without the patch the second language is a line of another mod.
                {
                    .functions = {0x486CE9E7, 0x274917FD},
                    .places = {
                        {.handler = SubtitleKey<rsi, r9>, .length = 7, .to = 0x1F,
                            .code = "0F B6 96 78 04 00 00 3B D1 72 0A 8D 42 01 0F AF C2 03 C1 EB 07"},
                    },
                },
                // Floating Subtitles for Skyrim VR: the same, with other registers.
                {
                    .functions = {0xEE8DBF32},
                    .places = {
                        {.handler = SubtitleKey<r15, r10>, .length = 8, .to = 0x20,
                            .code = "41 0F B6 97 78 04 00 00 3B D1 72 0A 8D 42 01 0F AF C2 03 C1 EB 07"},
                    },
                },
                // SKSE 2.0.12 for Skyrim VR: the nine lists of a plugin's records. Without the patch they have the records of all plugins
                // on the index.
                {
                    .functions = {0x6B8C7662},
                    .places = {
                        // The function that finds the index
                        {.handler = ListIndex, .length = 5,
                            .code = "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 33 FF 48 8D 99 60 0D 00 00"},
                        // The nine lists
                        {.handler = ListForm<rsi, rdx>, .skip = 4, .length = 6,
                            .code = "0F B6 46 17 3B C2 0F 85 03 02 00 00"},
                        {.handler = ListForm<rsi, rdx>, .skip = 4, .length = 6,
                            .code = "0F B6 46 17 3B C2 0F 85 9C 01 00 00"},
                        {.handler = ListForm<r15, r12>, .skip = 5, .length = 8,
                            .code = "41 0F B6 47 17 41 3B C4"},
                        {.handler = ListForm<rbp, r12>, .skip = 4, .length = 7,
                            .code = "0F B6 45 17 41 3B C4 0F 85 7B 01 00 00"},
                        {.handler = ListForm<rbp, r12>, .skip = 4, .length = 7,
                            .code = "0F B6 45 17 41 3B C4 0F 85 5A 01 00 00"},
                        {.handler = ListForm<rbp, r12>, .skip = 4, .length = 7,
                            .code = "0F B6 45 17 41 3B C4 0F 85 04 01 00 00 48 8B 84 24 A8 00 00 00 48 85 C0 74 7F 83 78 10 00 76 79 "
                                    "48 8B 05 A7"},
                        {.handler = ListForm<rbp, r12>, .skip = 4, .length = 7,
                            .code = "0F B6 45 17 41 3B C4 0F 85 04 01 00 00 48 8B 84 24 A8 00 00 00 48 85 C0 74 7F 83 78 10 00 76 79 "
                                    "48 8B 05 C7"},
                        {.handler = ListForm<rbp, r12>, .skip = 4, .length = 7,
                            .code = "0F B6 45 17 41 3B C4 0F 85 04 01 00 00 48 8B 84 24 A8 00 00 00 48 85 C0 74 7F 83 78 10 00 76 79 "
                                    "48 8B 05 E7"},
                        {.handler = ListForm<rbp, r12>, .skip = 4, .length = 7,
                            .code = "0F B6 45 17 41 3B C4 0F 85 04 01 00 00 48 8B 84 24 A8 00 00 00 48 85 C0 74 7F 83 78 10 00 76 79 "
                                    "48 8B 05 07"},
                    },
                },
                // JContainers VR. It makes FormIDs from a plugin's name and a number, for its files. Without the patch a stored form is
                // another plugin's record.
                {
                    .functions = {0x20262877},
                    .places = {
                        {.handler = ContainerNumber, .length = 9,
                            .code = "C1 E0 18 81 E6 FF FF FF 00 EB 15 0F B7 83 7A 04 00 00"},
                    },
                },
                // JContainers VR 4.1.2: the same.
                {
                    .functions = {0x3F4A66F1},
                    .places = {
                        {.handler = ContainerFormID, .length = 5,
                            .code = "44 38 64 24 21 74 14 0F B6 44 24 20 C1 E0 18 81 E6 FF FF FF 00"},
                    },
                },
                // JContainers NG, for Skyrim VR: the same. It asks the game by name and number first and tries this when nothing was found.
                {
                    .functions = {0xBE6ECFFA},
                    .places = {
                        {.handler = ContainerNG, .length = 6,
                            .code = "80 78 01 00 74 0A 0F B6 08 C1 E1 18 0B CB EB 1F 80 78 04 00"},
                    },
                },
                // Dynamic Form Lists. It writes a plugin file from form lists. Without the patch that names a wrong record, or a missing
                // one, for each record whose number has changed.
                {
                    .functions = {0x6A72851B},
                    .places = {
                        {.handler = NumberForFile<rbx, rbx, r8>, .skip = 3, .length = 10,
                            .code = "41 23 D8 48 81 F9 FE 00 00 00 0F 83 ?? ?? ?? ?? 85 DB 0F 84"},
                        {.handler = NumberForFile<rax, rsi, rdx>, .skip = 4, .length = 11,
                            .code = "8B C2 23 C6 48 81 FB FE 00 00 00 0F 83 ?? ?? ?? ?? 85 C0 0F 84"},
                    },
                },
                // Outfit Distributor. It finds an outfit's plugin in a table by index. Without the patch outfits are listed under another
                // plugin, and filters by plugin take the wrong ones.
                {
                    .functions = {0x603E8934},
                    .places = {
                        {.handler = PluginOfFormID, .length = 9, .to = 0x9,
                            .code = "48 C1 E9 18 48 8B 44 CD 60 48 89 44 24 38 48 85 C0 0F 84"},
                    },
                },
                // Outfit Gallery. It saves outfits as plugins' names and numbers. Without the patch a piece whose number has changed is not
                // saved, or with a number that the plugin file does not have.
                {
                    .functions = {0x0A370F68},
                    .places = {
                        {.handler = NumberOnStack<rdx, 0x40>, .skip = 4, .length = 11,
                            .code = "23 54 24 40 4C 8D 85 C0 00 00 00"},
                        {.handler = NumberOnStack<rcx, 0x40>, .skip = 4, .length = 10,
                            .code = "23 4C 24 40 89 8D 30 01 00 00"},
                        {.handler = NumberOnStack<rdx, 0x60>, .skip = 4, .length = 8,
                            .code = "23 54 24 60 4C 8D 45 20 48 8B 5C 24 48"},
                        {.handler = NumberOnStack<rcx, 0x60>, .skip = 4, .length = 10,
                            .code = "23 4C 24 60 89 8D 30 01 00 00"},
                    },
                },
                // Object Manipulator. It turns the keys in its older files into new ones. Without the patch what an older version has saved
                // for a record is not used when the record's number has changed.
                {
                    .functions = {0x447F799C, 0x35818607, 0xC40B8627},
                    .places = {
                        {.handler = TryFormID<rbx>, .length = 5, .to = 0x5,
                            .code = "8B CB 41 0B C8 E8 ?? ?? ?? ?? 48 8B F0 48 85 C0 74 5A"},
                        {.handler = TryFormID<r14>, .length = 6, .to = 0x6,
                            .code = "41 8B CE 41 0B C8 E8 ?? ?? ?? ?? 48 8B F0 48 85 C0 0F 84"},
                        {.handler = TryFormID<rsi>, .length = 5, .to = 0x5,
                            .code = "8B CE 41 0B C8 E8 ?? ?? ?? ?? 48 8B D8 48 85 C0 74 6A"},
                    },
                },
                // Auto Equip Gear (ScriptedGearDetector.dll). When most items of a plugin are of one category, the rest of them get it too.
                // Without the patch all plugins on the index count as one, and items get a category from another mod.
                {
                    .functions = {0xE4DBDCE7},
                    .places = {
                        {.handler = KeyOfFormID<rdx>, .length = 8, .to = 0x23,
                            .code = "8B CA 81 E1 00 00 00 FF 8B C2 25 00 F0 FF 00 0D 00 00 00 FE 81 E2 00 00 00 FF 81 F9 00 00 00 FE "
                                    "0F 44 D0 89 54 24 60 4C 8D 44 24 60"},
                        {.handler = KeyOfFormID<r8>, .length = 9, .to = 0x27,
                            .code = "41 8B C8 81 E1 00 00 00 FF 41 8B C0 25 00 F0 FF 00 0D 00 00 00 FE 41 81 E0 00 00 00 FF 81 F9 00 "
                                    "00 00 FE 44 0F 44 C0"},
                    },
                },
                // Skyrim Outfit Equipment System NG. It writes records as number and plugin. Without the patch a piece of an outfit comes
                // back as another record, or not at all.
                {
                    .functions = {0x894A9A6D, 0xDCFCC56F, 0xC04017A7},
                    .places = {
                        {.handler = OutfitPlugin, .length = 6, .to = 0x6,
                            .code = "8B C3 48 8B 34 C1 48 85 F6 75 76 E8 ?? ?? ?? ?? 84 C0 74 C2"},
                    },
                },
                // KuNeruNomu (ESDPlugin.dll). It knows its own food by the first digits of the FormID. Without the patch it takes another
                // mod's food on the index for its own.
                {
                    .functions = {0xEF54775D, 0x0CA619D8, 0x86595946, 0x52EB2BF2, 0x5DD080AA},
                    .places = {
                        {.handler = OwnRecord<rcx, rsi, 0x15>, .length = 7, .to = 0x35,
                            .code = "8B C1 25 00 00 00 FF 3B C6 74 2A 81 E1 00 F0 FF FF"},
                        {.handler = OwnRecord<rdi, rax, 0x57>, .length = 8, .to = 0x18,
                            .code = "8B CF 81 E1 00 00 00 FF 3B C8 74 0C 8B CF 81 E1 00 F0 FF FF"},
                    },
                },
                // Dynamic Leveled Lists. It sorts plugins by their index, for their order. Without the patch plugins on one index are in
                // any order, and it goes by the wrong plugin where several change a record.
                {
                    .functions = {0x4F5791BF, 0xB4AAA0E8, 0x7C8B3A02, 0x21D6B650, 0x2844A7F7},
                    .places = {
                        // The call of std::sort
                        {.handler = Sort, .length = 9, .to = 0x9,
                            .code = "49 C1 F8 03 E8 ?? ?? ?? ?? 48 89 1F 48 8B C7"},
                    },
                },
                // Dynamic Container Loot: the same. It also makes FormIDs of numbers out of plugin files.
                {
                    .functions = {0x0DF3E80E, 0xEC1EBEB9, 0xEE4D18A3, 0x5D57013D, 0x49EE6C88},
                    .places = {
                        // The call of std::sort
                        {.handler = Sort, .length = 11, .to = 0xB,
                            .code = "44 0F B6 4C 24 48 E8 ?? ?? ?? ?? 90 48 8D 4D 00 E8 ?? ?? ?? ??"},
                        {.handler = LootFormID, .length = 7, .to = 0xD,
                            .code = "0F B6 82 78 04 00 00 C1 E0 18 41 0B C0 41 3B C4"},
                    },
                },
                // AddItemMenu SE. It has a page for each plugin, by the index. Without the patch plugins on one index have one page with
                // the items of all of them.
                {
                    .functions = {0xCDF9D185, 0x3AEA6805, 0xB371E02C, 0x6451E266},
                    .places = {
                        {.handler = MenuKey, .length = 7,
                            .code = "0F B6 86 78 04 00 00 89 44 24 40 48 8B 15"},
                        {.handler = MenuPage, .length = 8,
                            .code = "41 0F B6 98 78 04 00 00 81 CB 00 FF 00 00"},
                        {.handler = MenuKeyOfPage, .length = 7,
                            .code = "8B C6 25 00 FF 00 00 3D 00 FF 00 00 75 06 40 0F B6 D6 EB 0E"},
                        // The eleven loops
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 2A 49 8B 57 30"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 2A 49 8B 57 48"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 2A 49 8B 57 60"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 2D 49 8B 57 78"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 33 49 8B 97 90 00 00 00"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 33 49 8B 97 A8 00 00 00"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 2B 49 8B 54 2F 08"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 33 49 8B 97 08 01 00 00"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 2B 4B 8B 54 3E 08"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 33 49 8B 97 20 01 00 00"},
                        {.handler = MenuSamePlugin, .length = 7,
                            .code = "8B C8 25 00 F0 FF 00 0D FF 0F 00 FE C1 E9 18 C1 E8 0C 81 F9 FE 00 00 00 0F 44 C8 49 8B 47 08 48 "
                                    "85 C0 74 21 F7 80 38 04 00 00 00 02 00 00 74 0E 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 EB 07 0F B6 "
                                    "80 78 04 00 00 3B C8 75 33 49 8B 97 38 01 00 00"},
                    },
                },
                // DovaStash. It writes records as plugin and number, with a table of plugins by index. Without the patch an entry has
                // another plugin's name and is lost, or found as another record.
                {
                    .functions = {0x79656B94, 0x8424AAAD},
                    .places = {
                        {.handler = StashPlugin, .length = 10, .to = 0xA0,
                            .code = "48 8D 0C B6 81 E3 FF FF FF 00 4C 39 34 C8 4C 8D 04 C8 4D 0F 44 C6 4D 85 C0 74 2B"},
                        {.handler = StashSlot, .length = 8,
                            .code = "45 0F B7 AF 7A 04 00 00 48 8B CB 49 2B CA"},
                    },
                },
                // SimpleBleedoutKO. It finds records of its own plugin by index and number, and has FormIDs out of saves. Without the patch
                // these are records of another plugin.
                {
                    .functions = {0xB5F27934, 0x616CA2FD},
                    .places = {
                        {.handler = FixedFormID<rax, 0x804>, .length = 5, .to = 0xB,
                            .code = "8B CA C1 E1 18 81 C9 04 08 00 00"},
                        {.handler = FixedFormID<rax, 0x81E>, .length = 5, .to = 0xB,
                            .code = "8B CA C1 E1 18 81 C9 1E 08 00 00"},
                        {.handler = KeepDigits, .length = 6, .to = 0xC6,
                            .code = "F7 C1 00 F0 FF 00 0F 84 ?? ?? ?? ?? 8B D9 81 E3 FF 0F 00 FF"},
                    },
                },
                // QUI. Its plugin explorer has a list of plugins by index. Without the patch only the first plugin of a shared index is in
                // it, with the items of all of them.
                {
                    .functions = {0x18B5FAB6, 0xA7A6F057},
                    .places = {
                        {.handler = KeyOfPlugin<r15, rdi>, .length = 10, .to = 0xA,
                            .code = "41 0F B7 BF 7A 04 00 00 03 F8 48 89 74 24 20"},
                        {.handler = KeyOfPlugin<r14, rdx>, .length = 10, .to = 0xA,
                            .code = "41 0F B7 96 7A 04 00 00 03 D0 49 8B 40 08"},
                    },
                },
                // The same mod, in the version 0.4.1 that somebody else has built
                {
                    .functions = {0x262CC3D6, 0x08ACC9DD},
                    .places = {
                        {.handler = KeyOfPlugin<r13, rdi>, .length = 10, .to = 0xA, .code = "41 0F B7 BD 7A 04 00 00 03 F8"},
                        {.handler = KeyOfPlugin<r13, rdx>, .length = 10, .to = 0xA, .code = "41 0F B7 95 7A 04 00 00 03 D0"},
                    },
                },
                // Community Shaders, as some others build it. A plugin and a number of its settings become a FormID. Without the patch that
                // is another record's.
                {
                    .functions = {0xC1DB9F2E, 0xA1AD18C4},
                    .places = {
                        {.handler = SettingsFormID, .length = 5, .to = 0x11,
                            .code = "8B D9 C1 E3 0C 41 0F B7 06 0B D8 C1 E3 0C 0B 5D 17 89 5D 6F"},
                    },
                },
                // Undaunted 1.4.1 and Mundusform, for 1.5.97: their script function that gets a record of a plugin. Without the patch it
                // gives another plugin's record, or none.
                {
                    .functions = {0x0097D34D},
                    .places = {
                        {.handler = AddedFormID, .length = 8, .to = 0x42,
                            .code = "44 0F B6 81 78 04 00 00 41 8B C0 C1 E0 18 03 F0"},
                    },
                },
                // Beeing Female NG: its script functions that find and count a plugin's quests, for its add-ons. Without the patch those of
                // the plugins that share its index are among them.
                {
                    .functions = {0x4396EE7C, 0x715A70EF},
                    .places = {
                        {.handler = QuestFile, .length = 8, .code = "44 0F B6 83 78 04 00 00 8B 50 10 85 D2 74 2F"},
                        {.handler = QuestOfFile<rbx>, .length = 6, .to = 0xC, .code = "44 38 43 17 75 06 85 FF 7E 3E FF CF"},
                        {.handler = QuestFile, .length = 8, .code = "44 0F B6 83 78 04 00 00 8B 50 10 85 D2 74 2B"},
                        {.handler = QuestOfFile<rax>, .length = 6, .to = 8, .code = "44 38 40 17 75 02 FF C7"},
                    },
                },
                // RoadsBetween. It reads worlds and navmeshes out of plugin files. Without the patch roads and doors are attached to other
                // records, or left out.
                {
                    .functions = {0x793C554F},
                    .places = {
                        // Two places where the first digits are kept
                        {.handler = KeyOfPlugin<rsi, r12>, .length = 7, .to = 0x7,
                            .code = "44 8B E1 41 C1 E4 18 44 89 64 24 58 8B 86 60 04 00 00"},
                        {.handler = KeyOfPlugin<r8, rax>, .length = 5, .to = 0x5,
                            .code = "8B C1 C1 E0 18 EB 05 B8 FF FF FF FF"},
                        // Five where they are used
                        {.handler = JoinBase<r8, rdx, rcx>, .length = 8, .to = 0x1B,
                            .code = "41 8B C0 B9 FF FF FF 00 25 00 00 00 FF 3D 00 00 00 FE 41 0F 44 CA 23 CA 41 0B C8"},
                        {.handler = JoinBase<r8, rdx, rcx>, .length = 8, .to = 0x1F,
                            .code = "41 8B C0 B9 FF FF FF 00 25 00 00 00 FF 3D 00 00 00 FE B8 FF 0F 00 00 0F 44 C8 23 CA 41 0B C8"},
                        {.handler = JoinBase<r10, r8, rcx>, .length = 8, .to = 0x1B,
                            .code = "41 8B C2 25 00 00 00 FF B9 FF FF FF 00 3D 00 00 00 FE 0F 44 CE 41 23 C8 41 0B CA"},
                        {.handler = JoinBase<rdx, r14, rcx>, .length = 7, .to = 0x1E,
                            .code = "8B C2 25 00 00 00 FF B9 FF FF FF 00 3D 00 00 00 FE B8 FF 0F 00 00 0F 44 C8 41 23 CE 0B CA"},
                        {.handler = JoinBase<rcx, rdx, r8>, .length = 7, .to = 0x21,
                            .code = "8B C1 25 00 00 00 FF 41 B8 FF FF FF 00 3D 00 00 00 FE B8 FF 0F 00 00 44 0F 44 C0 44 23 C2 44 0B "
                                    "C1"},
                    },
                },
                // Know Your Skyrim. It reads texts and quests out of plugin files. Without the patch descriptions and links are those of
                // other records.
                {
                    .functions = {0x80CAB050},
                    .places = {
                        // Two places where the index is kept
                        {.handler = KeyOfPlugin<rcx, rdx>, .length = 7, .to = 0x7,
                            .code = "0F B6 91 78 04 00 00 89 54 24 2C 88 44 24 30"},
                        {.handler = KeyOfPlugin<rdi, rcx>, .length = 7, .to = 0x7,
                            .code = "0F B6 8F 78 04 00 00 EB 0D 0F B7 8F 7A 04 00 00"},
                        // The function where it is used
                        {.handler = JoinRow, .length = 6, .to = 0x23,
                            .code = "41 80 7C C8 04 00 41 8B 04 C8 74 0C C1 E0 0C 81 E2 FF 0F 00 00 0B C2 C3"},
                    },
                },
                // STFU. It writes the lines that it blocks as number and plugin, with tables of plugins by index and by slot. Without the
                // patch it blocks another line, or does not find a saved one.
                {
                    .functions = {0xC032717C},
                    .places = {
                        {.handler = BlockedRow, .length = 13,
                            .code = "C6 41 30 01 40 88 79 31 66 44 89 61 32"},
                        {.handler = BlockedSlot, .length = 8, .to = 0x94,
                            .code = "4D 8B C5 48 8D 54 24 40 48 8D 0D"},
                        {.handler = BlockedText, .length = 6, .to = 0xF,
                            .code = "8B D7 48 C1 E2 05 49 03 D0 41 B9 FF FF FF 00"},
                        {.handler = BlockedFormID, .length = 9, .to = 0x12,
                            .code = "8B 4D B7 81 E1 FF FF FF 00 8B C3 C1 E0 18 8B D9 0B D8 EB 03"},
                    },
                },
                // Which Plugin. It says which plugin a record is from. Without the patch it names another plugin.
                {
                    .functions = {0x6604C56E, 0x7A3F507B, 0xAD69C98A, 0xD303912E},
                    .places = {
                        {.handler = PluginOfFormID, .length = 5, .to = 0xC,
                            .code = "8B C1 C1 E9 18 80 F9 FF 75 03 33 C0 C3 80 F9 FE 75 10"},
                    },
                },
                // EasyOutfit. It finds a piece of an outfit by name and number, and tries index and number when that found nothing. Without
                // the patch it puts on another mod's armor when the piece is not in its mod any more.
                {
                    .functions = {0x32469B8E},
                    .places = {
                        {.handler = NoSecondTry, .length = 7, .to = 0xDB,
                            .code = "48 8B C3 49 83 3F 0F 76 03 48 8B 03 48 89 44 24 20 48 8B 43 10"},
                    },
                },
                // Dragonborn Voice Control. It makes FormIDs of names and numbers. Without the patch a voice command uses another mod's
                // spell, shout or item.
                {
                    .functions = {0x52BA2E82},
                    .places = {
                        {.handler = VoiceFormID, .length = 5, .to = 0x75,
                            .code = "48 89 7C 24 60 4C 89 7C 24 68 4C 8D 44 24 60 48 8D 54 24 30 49 8B CE E8 ?? ?? ?? ?? 80 7C 24 31 "
                                    "00"},
                    },
                },
                // Dynamic Wetness. Its file has an actor's plugin and whole FormID. Without the patch an actor's settings are used for
                // another mod's actor.
                {
                    .functions = {0x1A84F70B},
                    .places = {
                        {.handler = WetnessRead, .length = 7, .to = 0x83,
                            .code = "8B C3 48 89 6C 24 20 25 00 00 00 FF 4C 89 7C 24 28 8B F3 4C 8D 44 24 20"},
                        {.handler = WetnessWrite, .length = 5,
                            .code = "BA 0B 00 00 00 48 8D 8D 28 02 00 00 E8 ?? ?? ?? ?? 33 C0 89 85 20 02 00 00"},
                    },
                },
                // Heliosphan. It writes records as number and plugin. Without the patch the text names a record that the plugin does not
                // have, or another plugin.
                {
                    .functions = {0x6029A202},
                    .places = {
                        {.handler = TextOfFormID, .length = 8, .to = 0x7B,
                            .code = "8B DE 81 E3 00 00 00 FF 8B D3 0F CA 41 BE FF 0F 00 00 81 FB 00 00 00 FE"},
                    },
                },
                // Faction Wardrobe. It keeps records as number and plugin. Without the patch the number is not that of the plugin file.
                {
                    .functions = {0x240C1C80},
                    .places = {
                        {.handler = WardrobeNumber, .length = 8,
                            .code = "44 23 42 14 48 83 C0 58 48 89 45 C0"},
                    },
                },
                // Walk With Me (Wayfarer.dll). It writes records as plugin and number. Without the patch the text names a record that the
                // plugin does not have.
                {
                    .functions = {0x4416DF06},
                    .places = {
                        {.handler = WayfarerNumber, .length = 7, .to = 0x25,
                            .code = "41 8B 4E 14 48 85 FF 74 11 F7 87 38 04 00 00 00 02 00 00 B8 FF 0F 00 00"},
                    },
                },
                // RFAB Survival Layer (_RSL_Core.dll). It knows its own records by the index. Without the patch it takes another mod's
                // food, effect or spell for its own.
                {
                    .functions = {0x737311D3},
                    .places = {
                        {.handler = SurvivalRecord, .length = 10, .to = 0x42,
                            .code = "8B 53 14 80 3D ?? ?? ?? ?? 00 74 0D 8B CA C1 E9 18 3A 0D ?? ?? ?? ??"},
                    },
                },
                // Home Sweet Home. It compares the name of a form's plugin with ZazAnimationPack.esm. Without the patch the scene for that
                // mod's furniture does not start.
                {
                    .functions = {0x11B12CD2},
                    .places = {
                        {.handler = NameOfFormPlugin, .length = 5, .to = 0xA,
                            .code = "48 83 78 18 0F 76 03 48 8B 00 48 8D 15 ?? ?? ?? ?? 48 8B C8 FF 15 ?? ?? ?? ?? 8B D8 48 8B 55 FF "
                                    "48 83 FA 0F"},
                    },
                },
                // Gourmet AutoPatch. It compares its plugins' indexes, so that the values of the one that loads later count. Without the
                // patch the earlier one can win.
                {
                    .functions = {0xB439E062},
                    .places = {
                        {.handler = GourmetPlace, .length = 7, .to = 0x7,
                            .code = "0F B6 80 78 04 00 00 88 44 24 20 0F 57 C0 0F 11 45 C0 48 C7 45 D0 00 00 00 00"},
                    },
                },
                // IntelEngine. The files with portraits are named by plugin and number, with a table of names by index. Without the patch a
                // portrait is missing, or is another character's.
                {
                    .functions = {0x7704EBC0, 0x6176D203, 0xC26A1A20, 0xE21CF7BD},
                    .places = {
                        {.handler = PortraitTable, .length = 10, .to = 0xA,
                            .code = "48 8B 4C 24 30 E8 ?? ?? ?? ?? 89 44 24 20 48 8D 44 24 50 48 8D 4C 24 38"},
                        {.handler = PortraitKey, .length = 8, .to = 0x8,
                            .code = "8B 44 24 2C 89 44 24 34 4C 8D 44 24 34 48 8D 54 24 40"},
                    },
                },
                // CinemaEngine. It finds dialogue records in plugin files, and theirs in the game, with a table of each plugin's masters.
                // Without the patch it finds lines or records of another plugin.
                {
                    .functions = {0x7CCBCBDF, 0x3CFF7788},
                    .places = {
                        {.handler = KeyOfPlugin<rax, rax>, .length = 5, .to = 0x5,
                            .code = "8B C1 C1 E0 18 89 44 D4 30 C6 44 D4 34 01 66 89 74 D4 35"},
                        {.handler = KeyOfPlugin<rbx, rcx>, .length = 5, .to = 0x5,
                            .code = "8B C8 C1 E1 18 42 89 4C CC 30 0F B7 4C 24 25"},
                        {.handler = FormIDInFile, .length = 7, .to = 0xBA,
                            .code = "45 8B 7D 14 41 8B C7 C1 E8 18 3C FE 75 71 45 8B C7 41 81 E0 00 F0 FF FF"},
                        {.handler = FormIDInGame<rcx, r15>, .length = 10, .to = 0xF,
                            .code = "44 8B F9 41 81 E7 FF FF FF 00 45 0B 7C D5 40 44 89 7C 24 48"},
                        {.handler = FormIDInGame<rax, rax>, .length = 5, .to = 0xA,
                            .code = "25 FF FF FF 00 41 0B 44 D5 40 89 85 B4 00 00 00"},
                    },
                },
                // MORWHA. It names head parts and textures by plugin and number, and takes a record from the last plugin that has it.
                // Without the patch a face part is missing or taken from another plugin.
                {
                    .functions = {0xAFBFBA94, 0xB307E0B7, 0x3CAA73DA, 0xE4D675A2},
                    .places = {
                        {.handler = HeadPartPlugin, .length = 5, .to = 0x62,
                            .code = "48 85 C0 75 5D 49 8B 46 08 48 85 C0"},
                        {.handler = RankSavingRdi, .length = 12, .to = 0x24,
                            .code = "0F B6 86 78 04 00 00 48 89 7C 24 38 3C FE 75 0F 0F B7 BE 7A 04 00 00 81 CF 00 00 FE 00"},
                        {.handler = RankInRbx, .length = 8, .to = 0x21,
                            .code = "41 0F B6 80 78 04 00 00 3C FE 75 10 41 0F B7 98 7A 04 00 00 81 CB 00 00 FE 00"},
                    },
                },
                // PurpleMapFix. It sorts plugins by their index and goes by the last one that has a record. Without the patch the world
                // map's camera and borders can come from the wrong plugin.
                {
                    .functions = {0x87D2B25D, 0xF5E9F642, 0xEDD7198B, 0xE673EF67, 0x40E094DD, 0xBA8E03EC},
                    .places = {
                        {.handler = MapSort, .length = 6, .to = 0x3A,
                            .code = "44 0F B6 44 24 50 33 D2 48 8D 8D F0 00 00 00 E8 ?? ?? ?? ?? 84 C0 75 22 48 8D 0D ?? ?? ?? ??"},
                    },
                },
                // 3D HUD Quest Markers. It reads plugin files and makes FormIDs of the numbers in them. Without the patch these are other
                // plugins' records.
                {
                    .functions = {0x5F27D60A},
                    .places = {
                        // Instead of the DLL's code
                        {.handler = MarkerRecord<rcx, rdx, rax>, .length = 8, .to = 0x38,
                            .code = "4C 8B 51 28 48 8B 41 30 49 2B C2 44 8B C2 48 C1 F8 03 49 C1 E8 18 4C 3B C0 44 8B CA"},
                        {.handler = MarkerRecord<rsi, rbx, rbx>, .length = 8, .to = 0x52,
                            .code = "48 8B 84 24 A0 00 00 00 48 8B 10 8B C3 48 C1 E8 18 48 8B 4E 30 48 2B CA"},
                        {.handler = MarkerRecord<rsi, r9, r9>, .length = 8, .to = 0x4D,
                            .code = "48 8B 84 24 A0 00 00 00 48 8B 10 49 8B C9 48 C1 E9 18 48 8B 46 30 48 2B C2"},
                        // Behind it, to put its result right
                        {.handler = MarkerRecord<rdi, rsi, rax>, .length = 5,
                            .code = "48 8B 4C 24 78 4C 8D 44 24 68 48 83 C1 58 89 44 24 68 48 8D 54 24 28"},
                        {.handler = MarkerRecord<rsi, r9, rax>, .length = 11,
                            .code = "89 44 24 38 49 FF 82 60 01 00 00 41 F6 C0 20 74 16 49 8D 8A 98 00 00 00"},
                        {.handler = MarkerRecord<rbx, rdi, rax>, .length = 5,
                            .code = "48 8B 4C 24 78 4C 8D 44 24 68 48 83 C1 18 89 44 24 68 48 8D 54 24 30"},
                        // Instead of the DLL's code
                        {.handler = MarkerRecord<rbx, kInRow, rbx>, .length = 7, .to = 0x4C,
                            .code = "8B 4F 20 4C 8B 43 28 8B D1 48 C1 EA 18 48 8B 43 30 49 2B C0"},
                        {.handler = MarkerRecord<rbp, r10, r8>, .length = 7, .to = 0x47,
                            .code = "48 8B 45 28 41 8B D2 48 8B 4D 30 41 B8 FF 0F 00 00 48 2B C8"},
                    },
                },
                // Open Animation Replacer RE. It goes through the plugins by index. Without the patch it sees only one plugin of each
                // shared index and takes the others for not loaded.
                {
                    .functions = {0x3C3382E3},
                    .places = {
                        {.handler = PluginAtPlace, .length = 7, .to = 0x12E,
                            .code = "40 38 B8 78 04 00 00 75 D9 E9 20 01 00 00"},
                        {.handler = PluginCount, .length = 7, .to = 0x7,
                            .code = "0F B6 88 80 0D 00 00"},
                        {.handler = PluginCountAddress, .length = 7, .to = 0x7,
                            .code = "48 81 C2 80 0D 00 00"},
                        {.handler = NumberInPlace, .length = 6, .to = 0x1D,
                            .code = "8B 88 78 04 00 00 C1 E1 18 0F B7 80 7A 04 00 00 C1 E0 0C 09 C8 F7 D0 21 85 C8 01 00 00"},
                    },
                },
                // NPCs Use Potions. It has an ID for each plugin, which is made of the index. Its settings name plugins. Without the patch
                // what is set for a plugin counts for another one on the index.
                {
                    .functions = {0xA503127D, 0xAEAB9066, 0x6C075983},
                    .places = {
                        // The loop over all plugins, then the light ones
                        {.handler = LoopFile, .length = 7, .to = 0xC,
                            .code = "41 0F B6 D6 49 8B CF E8 ?? ?? ?? ??"},
                        {.handler = LoopID, .length = 6, .to = 0x6,
                            .code = "41 8B C6 C1 E0 18 89 44 24 40 4C 8D 4C 24 40 4C 8B C7"},
                        {.handler = LoopNext, .length = 10, .to = -0x132,
                            .code = "41 FF C6 41 81 FE FE 00 00 00 0F 8E BE FE FF FF"},
                        {.handler = LoopID, .length = 8, .to = 0xB,
                            .code = "41 8B C6 0D 00 E0 FF FF C1 E0 0C 89 44 24 40 4C 8D 4C 24 40 4C 8B C6 48 8D 54 24 50 48 8D 0D A2 "
                                    "20 1D 00"},
                        // The name of a FormID's plugin
                        {.handler = NameOfFormID, .length = 8, .to = 0x1A0,
                            .code = "40 53 48 83 EC 30 8B C2 45 33 DB C1 E8 18"},
                        // The eleven places where a FormID becomes the ID of its plugin
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF C3 C1 E8 0C 25 FF 0F 00 00"},
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF 81 F9 FE 00 00 00 0F 45 F8"},
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF 41 89 46 48 E9 ?? ?? ?? ??"},
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF EB 08 C1 E8 0C 25 FF 0F 00 00 41 89 46 48"},
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF 81 F9 FE 00 00 00 44 0F 45 C0"},
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF 44 8B D1 41 C1 EA 0C"},
                        {.handler = IDOfFormID<rax>, .length = 5, .to = 0x5,
                            .code = "25 00 00 00 FF EB 08 C1 E8 0C 25 FF 0F 00 00 89 44 24 38"},
                        {.handler = IDOfFormID<rdx>, .length = 6, .to = 0x6,
                            .code = "81 E2 00 00 00 FF EB 09 C1 EA 0C 81 E2 FF 0F 00 00"},
                        {.handler = IDOfFormID<r8>, .length = 7, .to = 0x7,
                            .code = "41 81 E0 00 00 00 FF EB 0B 41 C1 E8 0C"},
                        {.handler = IDOfFormID<rbx>, .length = 6, .to = 0x6,
                            .code = "81 E3 00 00 00 FF EB 09 C1 EB 0C 81 E3 FF 0F 00 00 89 5D A8"},
                        {.handler = IDOfFormID<rbx>, .length = 6, .to = 0x6,
                            .code = "81 E3 00 00 00 FF EB 09 C1 EB 0C 81 E3 FF 0F 00 00 89 9C 24 D8 00 00 00"},
                        // The forms of a plugin
                        {.handler = FormsPlugin, .length = 8, .to = 0x27,
                            .code = "48 8B CB A9 00 F0 FF 00 74 12 C1 E8 0C"},
                        {.handler = FormsID, .length = 10, .to = 0xA,
                            .code = "0F B6 B1 78 04 00 00 C1 E6 18 0F 57 C0"},
                        {.handler = FormsMatch, .length = 5, .to = 0x5,
                            .code = "8B 48 14 23 CD 3B CE 75 0D 49 8B CE"},
                    },
                },
                // Equipment Toggle. It has a file for each save, with actors by FormID and a list of plugins with their indexes. Without
                // the patch what is set for an actor is another actor's after a load.
                {
                    .functions = {0x6E2E7D2E, 0xB166EABE, 0x75B92BE6, 0x92A99336},
                    .places = {
                        {.handler = ToggleWrite, .length = 12, .to = 0xC,
                            .code = "48 89 75 C7 48 C7 45 CF 06 00 00 00 4C 8D 45 87 48 8D 55 C7 48 8D 4D E7 E8 ?? ?? ?? ??"},
                        {.handler = ToggleRead, .length = 5, .to = 0x106,
                            .code = "8B D0 C1 EA 18 89 95 80 00 00 00 81 FA FF 00 00 00 0F 84 ?? ?? ?? ?? 81 FA FE 00 00 00 75 18"},
                        {.handler = KeyOfPlugin<rcx, rax>, .length = 7, .to = 0x15,
                            .code = "0F B6 81 78 04 00 00 EB 0C 0F B7 81 7A 04 00 00 0D 00 E0 0F 00 89 44 24 28 4C 8D 45 48"},
                        {.handler = ToggleReadOld, .length = 10, .to = 0x37,
                            .code = "41 8B 48 14 81 F9 FF 00 00 00 73 14 41 81 E6 FF FF FF 00 C1 E1 18 44 0B F1 44 89 74 24 20"},
                    },
                },
                // DCMF. Its menus to pick a form have a list of plugins by index, and the forms of the one that is picked. Without the
                // patch only the first plugin of a shared index is in the list, with the forms of all of them.
                {
                    .functions = {0xA7D266FB, 0x801372A4, 0x478473DE},
                    .places = {
                        {.handler = KeyOfPlugin<rcx, rax>, .length = 7, .to = 0x198,
                            .code = "0F B6 81 78 04 00 00 E9 ?? ?? ?? ?? 48 8D 4C 24 20 E8 ?? ?? ?? ?? 48 8B 54 24 28"},
                        {.handler = KeyOfPlugin<rcx, rax>, .length = 7, .to = 0x1B,
                            .code = "0F B6 81 78 04 00 00 EB 12 0F B7 81 7A 04 00 00 48 0D 00 E0 0F 00 EB 03"},
                        {.handler = KeyOfPlugin<r14, rax>, .length = 8, .to = 0x1E,
                            .code = "41 0F B6 86 78 04 00 00 EB 14 41 0F B7 86 7A 04 00 00 0D 00 E0 0F 00 EB 05"},
                    },
                },
                // CHIM (AIAgent.dll). Its server gets the list of plugins and finds a FormID's plugin by the first digits. Without the
                // patch it takes plugins on one index for each other.
                {
                    .functions = {0x6EA34C41, 0x671AED89, 0x011EC7E6},
                    .places = {
                        {.handler = GameList<false>, .length = 6, .to = 0x6,
                            .code = "0F B6 F0 0F 1F 00 48 8B 1F 48 8D 45 07 48 89 45 C7 4C 89 7D"},
                        {.handler = GameList<true>, .length = 8, .to = 0x8,
                            .code = "0F B7 F0 0F 1F 44 00 00 48 8B 1F 48 8D 45 07 48 89 45 C7 4C 89 7D 0F 48"},
                        {.handler = ServerDigits, .length = 7, .to = 0x7,
                            .code = "0F B6 82 78 04 00 00 89 45 E8 48 B8 00 00 00 00 00 00 00 20"},
                        {.handler = ServerName, .length = 7, .to = 0x7,
                            .code = "4C 8B C0 49 8D 56 58 48 8D 8D B0 00 00 00 E8 ?? ?? ?? ??"},
                    },
                },
                // CHIM 4. It finds a FormID's plugin by the first digits, as its server does, and both compare what they have found. So all
                // of it goes by the entries of shared indexes and the numbers that records have now, but for what has the name of a file.
                // CorrectSites has a part of this patch.
                {
                    .functions = {0x489C329A, 0x9C7897F7, 0x3CD6AC14, 0x1C2BB1DD},
                    .places = {
                        {.handler = NameOfPlugin<rax, rbx>, .skip = 4, .length = 7,
                            .code = "48 8D 58 58 48 8B CB E8 ?? ?? ?? ?? 0F 57 C0 48 8D 4C 24 60 0F 57 C9 4C 8B C0 48 8B D3"},
                        {.handler = NameOfPlugin<rcx, rcx>, .skip = 4, .length = 7,
                            .code = "48 83 C1 58 48 8B DA 48 89 0A E8 ?? ?? ?? ?? 48 89 43 08"},
                        {.handler = NameInGame<r8>, .length = 9,
                            .code = "41 0F 10 00 0F 29 44 24 20 48 8D 99 60 0D 00 00 4C 39 7B 08"},
                        {.handler = NameInGame<r8>, .length = 9,
                            .code = "41 0F 10 00 0F 29 44 24 20 48 8D 99 60 0D 00 00 48 39 6B 08"},
                        {.handler = NameInGame<rdx>, .length = 6,
                            .code = "4C 8B FA 48 8B D9 E8 ?? ?? ?? ?? 48 8B CB 44 0F B6 F0 E8"},
                        {.handler = LightNext, .skip = 3, .length = 6,
                            .code = "48 8B 33 48 85 F6 0F 84 EA 02 00 00 48 8D 45 98"},
                        {.handler = LightSlot, .skip = 7, .length = 7,
                            .code = "0F B7 96 7A 04 00 00 48 8D 4D E0"},
                        {.handler = ReadFormID, .length = 6, .to = 0xE,
                            .code = "8B 43 34 41 23 C7 25 FF FF FF 00 0B 43 30 41 89 45 00"},
                    },
                },
                // Where Is It (ItemFinder.dll). It reads the world's items and the quests out of plugin files, with a row for each plugin.
                // Without the patch items are shown in the wrong place, or are missing.
                {
                    .functions = {0xE4A63D97, 0x6454B546, 0xE6E18879},
                    .places = {
                        // The rows of items, and those of quests
                        {.handler = RowSlot<rsi, rax>, .length = 7, .to = 0x7,
                            .code = "0F B7 86 7A 04 00 00 66 89 45 E2 48 8B 54 24 40"},
                        {.handler = RowSlot<rsi, rcx>, .length = 7, .to = 0x7,
                            .code = "0F B7 8E 7A 04 00 00 66 89 8D B2 01 00 00"},
                        // The 14 places that use a row of items
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 89 44 24 60"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 41 89 41 18"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 41 89 41 1C"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 89 85 10 05 00 00"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 89 85 14 05 00 00"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 89 85 18 05 00 00"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 41 89 00"},
                        {.handler = RowJoin<rax, rdx, rcx, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 48 41 C1 E1 18 81 E2 FF FF FF 00"},
                        {.handler = RowJoin<rax, rdx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E2 FF FF FF 00 0B C2 EB 03 41 8B C7 89 85 F4 04 00 00"},
                        {.handler = RowJoin<rax, rdx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E2 FF FF FF 00 0B C2 EB 03 41 8B C7 89 85 F8 04 00 00"},
                        {.handler = RowJoin<rax, rcx, rbx, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 58 41 C1 E3 18 81 E1 FF FF FF 00"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 89 85 64 05 00 00"},
                        {.handler = RowJoin<rax, rcx, rax, 0x42>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 41 C1 E0 18 81 E1 FF FF FF 00 0B C1 89 85 68 05 00 00"},
                        {.handler = RowJoin<rax, r8, rax, 0x42>, .length = 7, .to = 0x11,
                            .code = "0F B6 40 41 C1 E0 18 41 81 E0 FF FF FF 00"},
                        // The 20 places that use a row of quests
                        {.handler = RowJoin<rax, rdx, rax, 0x22>, .length = 10, .to = 0xF,
                            .code = "0F B6 40 21 81 E2 FF FF FF 00 C1 E0 18"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 41 89 41 28"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 41 89 41 30"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 41 89 41 34"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 41 89 41 38"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 03 41 8B C7 41 89 41 3C"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 89 46 D0"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 89 46 D8"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 41 89 00"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 41 89 40 10"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 41 89 40 1C"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 41 89 40 08"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 89 06"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 89 46 04"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 41 89 47 D0"},
                        {.handler = RowJoin<rax, rcx, rax, 0x22>, .length = 7, .to = 0xF,
                            .code = "0F B6 40 21 C1 E0 18 81 E1 FF FF FF 00 0B C1 EB 02 33 C0 41 89 40 40"},
                        {.handler = RowJoin<rbx, rax, rbx, 0x22>, .length = 7, .to = 0xE,
                            .code = "0F B6 5B 21 C1 E3 18 25 FF FF FF 00"},
                        {.handler = RowJoin<rcx, rdx, rax, 0x22>, .length = 10, .to = 0xF,
                            .code = "0F B6 41 21 81 E2 FF FF FF 00 C1 E0 18"},
                        {.handler = RowJoin<rdx, r8, rdx, 0x22>, .length = 11, .to = 0x11,
                            .code = "0F B6 52 21 41 81 E0 FF FF FF 00 C1 E2 18 41 0B D0 EB 02"},
                        {.handler = RowJoin<rdx, r8, rdx, 0x22>, .length = 11, .to = 0x11,
                            .code = "0F B6 52 21 41 81 E0 FF FF FF 00 C1 E2 18 41 0B D0 E9 ?? ?? ?? ??"},
                        // Not needed for the right result: this keeps lines about files that cannot be opened out of its log
                        {.handler = RowSkip<rsi>, .length = 7, .to = 0x2CA,
                            .code = "0F B6 8E 78 04 00 00 0F BA E0 09 72 0B 80 F9 FF 0F 84 ?? ?? ?? ?? EB 09 80 F9 FE 0F 85 ?? ?? ?? "
                                    "?? 0F 57 C0 0F 11 45 A0"},
                        {.handler = RowSkip<rsi>, .length = 7, .to = 0x145,
                            .code = "0F B6 8E 78 04 00 00 0F BA E0 09 72 0B 80 F9 FF 0F 84 ?? ?? ?? ?? EB 09 80 F9 FE 0F 85 ?? ?? ?? "
                                    "?? 0F 57 C0 0F 11 85 90 01 00 00"},
                    },
                },
                // MARAS. It passes by the factions of its own plugin, which it knows by the first byte of one of them. Without the patch it
                // passes by the factions of all plugins on the index.
                {
                    .functions = {0x6007425C},
                    .places = {
                        {.handler = OwnFaction, .length = 6, .to = 0xB,
                            .code = "0F B6 50 17 EB 05 BA FE 00 00 00 8B 87 80 00 00 00"},
                        {.handler = TablePlace, .skip = 3, .length = 5,
                            .code = "C1 E8 18 3B C2 0F 84 ?? ?? ?? ?? E8 ?? ?? ?? ?? 4C 8B E0"},
                    },
                },
                // Heart of Magic. It goes through the quests of a plugin and registers their aliases for scripts. Without the patch it does
                // that for the quests of all plugins on the index.
                {
                    .functions = {0x53EB9548},
                    .places = {
                        {.handler = QuestOfPlugin, .length = 5, .to = 0x2C,
                            .code = "8B 48 14 8B D1 C1 EA 18 80 FA FE 75 16 44 3A C2 0F 85 ?? ?? ?? ??"},
                    },
                },
                // Sky Save System Ultra. When a plugin of a save is not in the load order it starts a program that changes the save. That
                // program knows nothing of shared indexes. While a save can have some, no plugin is missing for the DLL. Before a load it
                // only hands over the list of missing plugins, and that is empty then.
                {
                    .functions = {0x87091B3E},
                    .places = {
                        {.handler = NoneMissing, .length = 5,
                            .code = "48 3B 5C 24 70 75 2C 49 8B 45 18 49 3B 45 20 74 12"},
                        {.handler = NoneMissingList, .length = 7,
                            .code = "48 8B 78 08 48 8B 18 48 3B DF 74 41 66 66 0F"},
                    },
                },
                // Free Camera Framework. It has a number for each mod whose script calls, made of the index. Without the patch two mods on
                // one index can change each other's timelines.
                {
                    .functions = {0x3DF1B1CF},
                    .places = {
                        {.handler = CallerTag, .length = 10,
                            .code = "48 8B 03 0F B6 80 78 04 00 00 EB 6B"},
                    },
                },
                // RaceMenu 0.5.0. It names records in presets by plugin and number, and goes through the game's list of plugins for the
                // plugin. Without the patch a preset names another plugin.
                {
                    .functions = {0x4C7AA3E3, 0x6D7AB388},
                    .places = {
                        {.handler = FaceRecordPlugin, .length = 15, .to = -0x8,
                            .code = "44 0F B6 92 80 0D 00 00 48 8B 88 70 0D 00 00 41 8B C1 45 84 D2"},
                        {.handler = FacePresetPlugin, .length = 21, .to = 0x37,
                            .code = "41 0F B6 90 80 0D 00 00 81 E7 FF FF FF 00 48 8B 80 70 0D 00 00 33 C9"},
                    },
                },

                // -- Mods where Dlls.cpp finds no such function, known by the names of their files --

                // OStim. It makes FormIDs of plugins and numbers out of its files, in two places. Without the patch it looks a plugin that
                // shares up in the light list and takes it for a light one, and the record is not found or another plugin's.
                {
                    .files = {"ostim.dll"}, .mustFit = true,
                    .places = {
                        {.handler = SceneFormID, .length = 7,
                            .code = "0F B6 80 78 04 00 00 EB 0C 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 C1 E0 0C 03 C1 89 44 24 40"},
                        {.handler = SceneFormIDInRdi, .length = 7,
                            .code = "0F B6 80 78 04 00 00 EB 0C 0F B7 80 7A 04 00 00 0D 00 E0 0F 00 C1 E0 0C 81 C7 00 00 00 FE 03 F8"},
                    },
                },
                // JContainers-NG. It writes a form into a text or a JSON file as plugin and number, and takes the plugin's name from the list
                // by the first byte. Without the patch that is another plugin's name.
                {
                    .files = {"jcontainersng.dll"}, .mustFit = true,
                    .places = {
                        {.handler = NameForFile, .length = 13, .to = 13,
                            .code = "48 8B 01 44 8A C3 48 8D 55 FF FF 50 08 41 BF FF FF FF 00"},
                    },
                },
                // OMilkEconomy. It keeps the progress of actors in a file beside each save, by FormID. Without the patch it is another
                // actor's after a change of FormIDs.
                {
                    .files = {"omilkeconomy.dll"},
                    .places = {
                        {.handler = MilkLoad, .length = 8,
                            .code = "45 33 E4 44 89 64 24 30 48 8D 4D 70 E8 ?? ?? ?? ?? 90 0F B6 85 90 00 00 00"},
                        {.handler = MilkFormID, .length = 6,
                            .code = "89 44 24 30 85 C0 74 35 48 8B D7 48 8D 8D B0 02 00 00"},
                        {.handler = MilkFormID, .length = 6,
                            .code = "8B D8 89 44 24 30 48 8D 8D F0 01 00 00"},
                        {.handler = MilkFormID, .length = 6,
                            .code = "8B F8 89 44 24 30 48 8D 8D 58 01 00 00"},
                        {.handler = MilkWrite, .length = 8,
                            .code = "0A C3 75 10 48 8B 4D C0 E8 ?? ?? ?? ?? 32 DB E9"},
                        {.handler = MilkGameSaved, .length = 8,
                            .code = "48 8B 55 FF 48 83 FA 0F 76 31 48 FF C2 48 8B 4D E7 48 81 FA 00 10 00 00 72 1C 48 8B 41 F8 48 2B "
                                    "C8 48 83 E9 08 48 83 F9 1F 0F 87 65 01 00 00"},
                    },
                },
                // SunHelm Individual Follower Needs. It keeps a follower's FormID in two global variables. Without the patch that is
                // another record after a change of FormIDs.
                {
                    .files = {"sunhelmfollowerneeds.dll"},
                    .places = {
                        {.handler = NeedsFormID, .length = 5,
                            .code = "C1 E1 10 0B CB 89 4D 6F 0F 84 90 00 00 00 48 8B 06 48 8B 56 F8"},
                    },
                },
                // True Faction System. Its co-save has FormIDs. Without the patch they are other records after a change of FormIDs.
                {
                    .files = {"truefactionsystem.dll"},
                    .places = {
                        // Who has seen the player
                        {.handler = SavedWitness, .length = 7,
                            .code = "0F 10 75 A0 8B 5D B0 4C 8D 44 24 40 48 8D 55 E0"},
                        // Keywords of armor, which the DLL has two ways to add
                        {.handler = SavedOnStack<0x60, 0x64>, .length = 5,
                            .code = "48 8B 44 24 60 48 89 02 48 83 05"},
                        {.handler = SavedOnStack<0x60, 0x64>, .length = 5,
                            .code = "4C 8D 44 24 60 E8 ?? ?? ?? ?? FF C3 89 5C 24 30 3B 5C 24 34"},
                        // The player's disguises
                        {.handler = SavedAt<rbp, 0x88>, .length = 6,
                            .code = "8B 8D 88 00 00 00 E8 ?? ?? ?? ?? 48 85 C0 74 43 80 78 1A 0B"},
                    },
                },
                // Object Impact Framework: the same, for how often a rule was used, by source and target.
                {
                    .files = {"objectimpactframework.dll"},
                    .places = {
                        {.handler = SavedOnStack<0x28, 0x2C>, .length = 7,
                            .code = "8B BC 24 88 00 00 00 4C 8D 44 24 28 48 8D 54 24 38 48 8B CD E8 ?? ?? ?? ?? FF C3 48 8B 08 89 79 "
                                    "28 3B 5C 24 78"},
                    },
                },
                // Inventory Injector Improved. It keeps names and icons in the co-save by FormID. Without the patch items have those of
                // others after a change of FormIDs.
                {
                    .files = {"inventoryinjectorimproved.dll"},
                    .places = {
                        {.handler = IconsCurrent, .length = 6,
                            .code = "48 39 45 BF 75 08 41 B7 01 E9"},
                    },
                },
                // QuickLoot IE DD: FormIDs in the co-save, for when a container's trap went off last.
                {
                    .files = {"quicklootiedd.dll"},
                    .places = {
                        {.handler = SavedAt<rbp, 0x17>, .length = 5,
                            .code = "8B 55 17 85 D2 0F 84 ?? ?? ?? ?? 48 8B 1D"},
                    },
                },
                // Object Manipulation Overhaul: a FormID in the co-save, for the object that was held.
                {
                    .files = {"objectmanipulationoverhaul.dll"},
                    .places = {
                        {.handler = SavedOnStack<0x140>, .length = 7,
                            .code = "8B 8C 24 40 01 00 00 85 C9 0F 84"},
                    },
                },
                // Global Rules: FormIDs in the co-save, for the global variables that get the values which the save has for them.
                {
                    .files = {"globalrules.dll"},
                    .places = {
                        {.handler = SavedAt<rbp, -0x58>, .length = 6,
                            .code = "48 89 F1 4C 89 E2 41 B8 04 00 00 00 E8 ?? ?? ?? ?? 83 F8 04 0F 85 ?? ?? ?? ?? 8B 4D A8"},
                    },
                },
                // Spell Hotbar and Spell Hotbar 2: FormIDs in the co-save, for the spells that cool down.
                {
                    .files = {"spellhotbar.dll", "spellhotbar2.dll"},
                    .places = {
                        {.handler = SavedAt<rbp, 0x7F>, .length = 6,
                            .code = "41 B8 04 00 00 00 48 8D 55 77 48 8B CF E8"},
                    },
                },
                // Dismembering Framework: FormIDs in the co-save, for the limbs that a dead actor has lost.
                {
                    .files = {"dismemberingframework.dll"},
                    .places = {
                        {.handler = SavedAt<rbp, 0x6F>, .length = 6,
                            .code = "41 B8 04 00 00 00 48 8D 55 A7 48 8B CE E8"},
                    },
                },
                // Follower Forage. It reads records with the game's functions, which give the FormIDs of now, and then changes these once
                // more by the plugin's masters. Without the patch they are other records.
                {
                    .files = {"followerforage.dll"},
                    .places = {
                        {.handler = CurrentRecord<rcx>, .length = 11, .to = 11,
                            .code = "8B 91 90 02 00 00 E8 ?? ?? ?? ?? 44 8B E0"},
                    },
                },
                // Next-Gen Decapitations: FormIDs in the co-save, for the actors that lost their heads and for these heads.
                {
                    .files = {"nextgendecapitations.dll"},
                    .places = {
                        {.handler = SavedOnStack<0x34, 0x30>, .length = 7, .code = "8B 44 24 30 89 45 AF"},
                    },
                },
                // OSL Aroused: FormIDs in the co-save, for armor and the keywords that the player gave it. It asks SKSE what the armor's is now,
                // and goes on with the old one.
                {
                    .files = {"oslaroused.dll"},
                    .places = {
                        {.handler = SavedAt<rbp, 0x77>, .length = 5, .code = "4C 89 6C 24 30 4C 89 6C 24 38 B9 20 00 00 00"},
                        {.handler = SavedAt<rbp, 0x7F>, .length = 5, .code = "4C 8B 74 24 30 49 8B 46 08 49 8B CE 8B 55 7F"},
                    },
                },
                // PAPER: the same, for changes of an inventory that wait for their scripts when the game is saved.
                {
                    .files = {"paper.dll"}, .minor = true,
                    .places = {
                        {.handler = SavedOnStack<0x58>, .length = 6, .code = "41 B8 08 00 00 00 48 8D 55 B8 48 8B CE"},
                        {.handler = SavedOnStack<0x30, 0x218>, .length = 6, .code = "41 B8 04 00 00 00 48 8D 55 90"},
                        {.handler = SavedOnStack<0x5C>, .length = 6, .code = "41 B8 08 00 00 00 48 8D 55 C0 48 8B CE"},
                        {.handler = SavedOnStack<0x38, 0x34>, .length = 6, .code = "41 B8 04 00 00 00 48 8D 55 94"},
                    },
                },
                // Complete Perk Points Control: a FormID in the co-save, for the level of a custom skill. Without the patch the player gets the
                // perk points of that skill once more.
                {
                    .files = {"customskillpoints.dll"},
                    .places = {
                        {.handler = SavedOnStack<0x2C>, .length = 6, .code = "41 B8 08 00 00 00 48 8D 54 24 38"},
                    },
                },
                // Base Object Swapper 3.4. The number that a reference has now decides what it is swapped for by chance. Tools that make
                // distant objects go by the one in the plugin file.
                {
                    .files = {"po3_baseobjectswapper.dll", "po3_baseobjectswappervr.dll"}, .minor = true,
                    .places = {
                        {.handler = NumberInFile<r9>, .length = 7,
                            .code = "41 81 F9 00 00 00 FF 72 0A 41 8B C1 48 83 C4 40 41 5E C3"},
                    },
                },
                // RaceSwapper. The number that an NPC has now decides about its random look, when a light plugin changes the NPC last.
                {
                    .files = {"raceswapper.dll"}, .minor = true,
                    .places = {
                        {.handler = NumberInFile<rax>, .length = 5, .code = "25 FF 0F 00 00 4C 8D 75 25 31 DB"},
                    },
                },
                // SexLab P+ 2.17.1 for 1.7.104 and 2.19.0 for VR. How an item is stripped is written with the number that the record has now,
                // and is not found again at the next start.
                {
                    .files = {"sexlabutil.dll"}, .minor = true,
                    .places = {
                        {.handler = NumberInFile<rcx>, .length = 6, .code = "81 E1 FF FF FF 00 0F 10 02 41 0F 11 06"},
                    },
                },
                // ShowRaceMenuNPC and RaceMenu Portraits. The numbers in presets are those of plugin files.
                {
                    .files = {"showracemenunpc.dll"}, .minor = true,
                    .places = {
                        {.handler = AsWritten, .length = 6, .code = "23 D0 48 8D 4D BF"},
                        {.handler = AsWritten, .length = 7, .code = "41 81 E3 FF FF FF 00 4C 8B 12"},
                        {.handler = AsWritten, .length = 7, .code = "41 81 E0 FF FF FF 00 C1 E8 18 8B C8"},
                    },
                },
                {
                    .files = {"racemenuportraits.dll"}, .minor = true,
                    .places = {
                        {.handler = AsWritten, .length = 6, .code = "81 E3 FF FF FF 00 89 9D 10 01 00 00"},
                        {.handler = AsWritten, .length = 5, .code = "23 D0 89 55 50 48 8B C7"},
                        {.handler = AsWritten, .length = 6, .code = "81 E6 FF 0F 00 00 89 75 48"},
                    },
                },
                // Headpart Whitelist. Its log names a plugin by the index.
                {
                    .files = {"po3_headpartwhitelist.dll"}, .minor = true,
                    .places = {
                        {.handler = KeyOfPlugin<rsi, rbx>, .length = 7, .to = 0x16,
                            .code = "0F B6 9E 78 04 00 00 EB 0D 0F B7 9E 7A 04 00 00 81 CB 00 E0 0F 00"},
                    },
                },
                // SkyrimNet. It keeps a marked place, and records that its dashboard sends, as plugin and number. Functions of its own give the
                // list and its length. Without the patch that is another plugin's name.
                {
                    .files = {"skyrimnet.dll"},
                    .places = {
                        {.handler = PluginForMark, .length = 5, .to = 5, .code = "49 8B 5C DD 00 48 85 DB 0F 84 ?? ?? ?? ?? C5 F9 EF C0"},
                    },
                },
                // Easy Distribution Framework and Modex. They do the same with the cells they list. Without the patch a cell of a plugin that
                // shares can be listed under one of its masters.
                {
                    .files = {"edf.dll", "modex.dll"},
                    .places = {
                        {.handler = CurrentRecord<rbx>, .length = 9, .to = 14,
                            .code = "8B 93 90 02 00 00 48 8B CB E8 ?? ?? ?? ?? 89"},
                    },
                },
                // Modex 3.0.2
                {
                    .files = {"modex.dll"},
                    .places = {
                        {.handler = CurrentRecord<rdi>, .length = 9, .to = 14,
                            .code = "8B 97 90 02 00 00 48 8B CF E8 ?? ?? ?? ?? 89"},
                    },
                },
                // Faster Objects. It counts FormIDs on from the one of a plugin's number 0. Without the patch it has the wrong FormID for
                // each record whose number has changed.
                {
                    .files = {"skyrimprecombines.dll"},
                    .places = {
                        {.handler = AskForEach, .length = 6,
                            .code = "0F 85 ?? ?? 00 00 48 85 C0 0F 84 ?? ?? 00 00 48 8D 75 B7"},
                    },
                },
                // Costume Expansion Framework. It adds a record's number to the FormID of the plugin's number 0. Without the patch it has
                // the wrong FormID for each record whose number has changed.
                {
                    .files = {"costumeexpansionfw.dll"}, .mustFit = true,
                    .places = {
                        {.handler = CostumeFormID, .length = 5,
                            .code = "8B 45 A7 03 C7 EB D8"},
                    },
                },
                // Eternal Buffs NG: FormIDs in the co-save, for the spells and effects that do not end.
                {
                    .files = {"eternalbuffsng.dll"},
                    .places = {
                        {.handler = SavedOnStack<0xF4>, .length = 11,
                            .code = "C7 84 24 B0 02 00 00 A0 00 00 00 C7 84 24 B4 02 00 00 22 00 00 00"},
                        {.handler = SavedOnStack<0x174>, .length = 8,
                            .code = "48 8D 94 24 74 01 00 00 48 8D 8C 24 38 01 00 00"},
                    },
                },
            };
            return patches;
        }
    }

    const ModPatch* PatchFor(std::uint32_t function) {
        const auto& all = Patches();
        const auto one = std::ranges::find_if(all, [&](const ModPatch& patch) { return std::ranges::contains(patch.functions, function); });
        return one == all.end() ? nullptr : &*one;
    }
    std::vector<const ModPatch*> PatchesFor(std::string_view file) {
        std::vector<const ModPatch*> those;
        for (const ModPatch& patch : Patches())
            if (std::ranges::contains(patch.files, file)) those.push_back(&patch);
        return those;
    }

    void CorrectSites(std::span<const std::uint8_t> image, const std::string& name, std::vector<Dlls::Site>& sites) {
        using Dlls::Use;
        const std::string file = Shared::Lower(name);

        // Neuro Skyrim Integration: nothing can be changed for that, so the game stops when plugins share
        if (file == "neuro-skyrim-integration.dll") {
            sites.push_back({Use::kUnknown});
            sites.back().text = "has FormIDs of plugins with their place in one load order written into it";
        }

        // The others have uses that are right as they are. These leave the list, so that nothing is changed there

        // moreHUD Inventory Edition: its ids of items are compared with those that scripts and its own menu make. These are made of the
        // number that a record has now
        if (file == "ahzmorehudinventory.dll") std::erase_if(sites, [](const Dlls::Site& site) { return site.use == Use::kOriginal; });

        // Mod Doctor looks for the plugins of a save in the list. The game's own list has the entries of shared indexes too, as the save
        // has
        if (file == "agh_moddoctor.dll") std::erase_if(sites, [](const Dlls::Site& site) { return site.use == Use::kShown; });

        // Community Shaders makes its files of distant water anew when a sum over the names in the list of plugins changes. The entries of
        // shared indexes have to be in that sum: their names change with the map. That code has 1000001B3h in it, a constant of the sum
        if (file == "communityshaders.dll")
            std::erase_if(sites, [&](const Dlls::Site& site) {
                if (site.use != Use::kShown) return false;
                const std::size_t from = site.at - std::min(site.at, 0x400U);
                const auto around = image.subspan(from, std::min<std::size_t>(0x800, image.size() - from));
                return !std::ranges::search(around, std::array<std::uint8_t, 8>{0xB3, 1, 0, 0, 0, 1, 0, 0}).empty();
            });

        // CHIM 4 goes by the game's own list of plugins, with the entries of shared indexes: see its patch
        if (file == "chim.dll")
            std::erase_if(sites, [](const Dlls::Site& site) {
                return site.use == Use::kShown || site.use == Use::kByIndex || (site.use == Use::kOriginal && !site.files);
            });
    }
}
