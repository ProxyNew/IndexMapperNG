// What the scan in Dlls.cpp cannot say about single DLLs. ModPatches.h says what is here.
//
// No mod's code is changed by this file. The one patch in it is for SKSE itself, which has no other way to ask the map.
#include "ModPatches.h"

#include "Engine.h"
#include "Map.h"

namespace Redirect {
    namespace {
        // ---- SKSE for Skyrim VR ----

        // It lists a plugin's weapons, books and so on. It takes the records whose first byte is the plugin's index, and finds that index
        // by counting the game's files. Without this the nine lists have the records of all plugins on the index
        thread_local const RE::TESFile* listed = nullptr;  // the plugin it was asked for
        // Instead of the whole function that finds the index. rdx: the plugin's name. al gets the index. Always
        void ListIndex(Registers* at, const Hook* hook) {
            const auto* name = reinterpret_cast<const char*>(at->reg[rdx]);
            listed = name ? RE::TESDataHandler::GetSingleton()->LookupModByName(name) : nullptr;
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

        // 2.0.12
        const std::vector<Place>& ListPlaces() {
            static const std::vector<Place> places{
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
            };
            return places;
        }
    }

    const std::vector<Place>* PatchFor(std::uint32_t function) { return function == kListsOfSKSEVR ? &ListPlaces() : nullptr; }

    bool KeepsFormIDs(std::string_view file) {
        static constexpr std::string_view kNames[] = {
            "costumeexpansionfw.dll",
            "customskillpoints.dll",
            "dismemberingframework.dll",
            "dynamicanimationreplacer.dll",
            "edf.dll",
            "eternalbuffsng.dll",
            "followerforage.dll",
            "globalrules.dll",
            "inventoryinjectorimproved.dll",
            "jcontainersng.dll",
            "modex.dll",
            "neuro-skyrim-integration.dll",
            "nextgendecapitations.dll",
            "objectimpactframework.dll",
            "objectmanipulationoverhaul.dll",
            "omilkeconomy.dll",
            "oslaroused.dll",
            "ostim.dll",
            "paper.dll",
            "po3_baseobjectswapper.dll",
            "po3_baseobjectswappervr.dll",
            "quicklootiedd.dll",
            "racemenuportraits.dll",
            "raceswapper.dll",
            "sexlabutil.dll",
            "showracemenunpc.dll",
            "skyrimnet.dll",
            "skyrimprecombines.dll",
            "smoothcam.dll",
            "spellhotbar.dll",
            "spellhotbar2.dll",
            "sunhelmfollowerneeds.dll",
            "truefactionsystem.dll",
        };
        return std::ranges::contains(kNames, file);
    }

    void CorrectSites(std::span<const std::uint8_t> image, const std::string& name, std::vector<Dlls::Site>& sites) {
        using Dlls::Use;
        const std::string file = Shared::Lower(name);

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
    }
}
