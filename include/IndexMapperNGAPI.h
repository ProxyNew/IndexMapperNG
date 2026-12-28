#pragma once

// This file alone, unlike the rest of Index Mapper NG, is under the MIT license: use it in a project of any license.
// SPDX-License-Identifier: MIT
//
// The guide with examples is docs/API.md in the repository.

// For SKSE plugins that want to know which plugin a record belongs to, also when more plugins are active than the game has
// indexes for. With Index Mapper NG several plugins can have the same index: the first two digits of a FormID do not say whose
// record it is then, and a record can have another number than in its plugin file. Copy this header into your project.
//
//     const IndexMapperNG::API* map = IndexMapperNG::Get();  // from kDataLoaded on; null without Index Mapper NG: do it as usual
//     std::uint32_t formID = map->FormID("MyMod.esp", 0x801);
//
// Index Mapper NG changes the code of DLLs that work with plugin indexes, in memory. That stays right for a DLL that asks the map
// for some things only. One that asks it for everything can say so, and its code is left alone:
//
//     extern "C" __declspec(dllexport) bool IndexMapperNG_Aware = true;
//
// Everything is, when Get() is not null: no first byte of a FormID, no TESFile::compileIndex or smallFileCompileIndex, no
// TESDataHandler::compiledFileCollection, and none of the CommonLib functions that use them: TESForm::GetLocalFormID,
// TESFile::IsFormInMod, GetFormID, GetRuntimeFormID, GetPartialIndex, GetCombinedIndex, GetCompileIndex and GetSmallFileCompileIndex,
// and of TESDataHandler LookupForm and all other Lookup... but LookupModByName, GetModIndex, and all of GetLoaded.... IndexMapperNG.log says how many such
// places it sees in the DLL; those that run without Index Mapper NG only are fine.
//
// A DLL that gives new records FormIDs of a full plugin while the game runs says which, "A.esp|B.esp" for more. It works with or without the
// rest of this header, and the plugin gets an index that no other plugin has, as without Index Mapper NG:
//
//     extern "C" __declspec(dllexport) const char* IndexMapperNG_OwnIndex = "MyMod.esp";
//
// What to use for what:
//   a table or a sort by plugin       Place, not the index: it is different for every plugin, and a full plugin is not always below 254
//   a FormID in a co-save             SKSE's ResolveFormID and ResolveHandle, as always: they know the map of the save
//   a FormID in a file of your own    the plugin's name and Number; FormID makes it a FormID again
//   a FormID on the screen            the one the record has now, which is the one the console takes
//   which plugin a record is of       Owner; for all records of one plugin, compare it for each of them
//   records made in the game (FF)     nothing changes: Owner gives null for them, as they are no plugin's
//   records made in a plugin's range  IndexMapperNG_OwnIndex, above

#include <cstdint>

#include <windows.h>

namespace RE {
    class TESFile;
}

namespace IndexMapperNG {
    struct API {
        std::uint32_t version;  // 1. Later versions only add to the end

        // The FormID a record has now. number: as in the plugin file. Only its last six digits count, for a light plugin mask it with FFF.
        // 0: the plugin is not active, or has no record of that number and could not have one
        std::uint32_t (*FormID)(const char* plugin, std::uint32_t number);

        // The plugin that a record belongs to. Null for records made in the game (FF......) and unknown ones
        const RE::TESFile* (*Owner)(std::uint32_t formID);

        // The number a record has in its plugin file: what to write into a file, with the plugin's name
        std::uint32_t (*Number)(std::uint32_t formID);

        // Active plugins, full and light ones, in load order: 0 to Count() - 1, instead of the game's own lists. The place in this list is different for every
        // plugin, unlike its index, and stays the same until the game is closed or loads its plugins again (Creations in the main menu)
        std::uint32_t (*Count)();
        const RE::TESFile* (*Plugin)(std::uint32_t place);
        std::uint32_t (*Place)(const RE::TESFile* plugin);  // FFFFFFFF: not active
    };

    inline const API* Get() {
        using Function = const API*();
        const HMODULE module = GetModuleHandleW(L"IndexMapperNG.dll");
        const auto function = module ? reinterpret_cast<Function*>(GetProcAddress(module, "IndexMapperNG_GetAPI")) : nullptr;
        return function ? function() : nullptr;
    }
}
