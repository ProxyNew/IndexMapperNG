#pragma once

// The game's side: which plugins share an index, which record has which FormID, and the hooks in the game

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace Engine {
    struct Settings {
        std::vector<std::string> trust;  // lower-case names of DLLs to go on with although their use of indexes is not understood
        bool always = true;             // full plugins share also below the limits
        std::uint32_t maxFull = 254;    // full plugin indexes in use, 00 to FD
        std::uint32_t maxLight = 4096;  // light plugin slots in use
        std::vector<std::string> keep;  // lower-case names of plugins that never share
    };

    // At the start: hooks the function that loads the plugin list. Null: that is done. Else the reason why nothing was changed
    const char* Install(Settings settings, const SKSE::LoadInterface* skse);

    // A distant tree's FormID with the number that the tree has now. Only the last six digits of formID count
    std::uint32_t TreeFormID(std::uint32_t formID);

    RE::TESFileCollection& Loaded();  // the game's lists of plugins; in Skyrim VR SkyrimVRESL's
    void HandOut();  // Skyrim VR, once SkyrimVRESL answers messages: DLLs that ask it for its lists get those that Shown has

    // The plugin that a record belongs to, by its FormID: also right when several plugins share the index. Null: no plugin has it
    RE::TESFile* Owner(std::uint32_t formID);
    bool Shares(std::uint8_t index);                           // whether this is a shared index
    bool Owns(const RE::TESFile* file, std::uint32_t formID);  // whether file has this record. Only for a FormID of a shared index
    bool IsSharer(const RE::TESFile* file);
    bool Full(const void* file);                   // whether this is a full plugin that shares. The pointer may be one to anything
    bool StandsForIndex(const RE::TESFile* file);  // whether this is no plugin, but the entry that stands for a shared index
    // For DLLs that keep an index as a name for a plugin: a number that only this plugin has, above every index. For a plugin that does not
    // share it is the index
    std::uint32_t Tag(const RE::TESFile* file);
    RE::TESFile* Tagged(std::uint32_t tag);  // the plugin with that tag. Null when none that shares has it

    // The number that a plugin's record has now, by the one in the plugin file (raw). Mostly it is the same. 0, which no record on a shared
    // index has, when the plugin has no such record and another plugin's has that number. cut: the DLL that asks uses only the last three
    // digits for a light plugin, so the others do not count
    std::uint32_t Number(const RE::TESFile* file, std::uint32_t raw, bool cut = false);
    std::uint32_t FormID(const RE::TESFile* file, std::uint32_t raw);  // the same as a whole FormID, and 0 in the same case
    std::uint32_t Original(std::uint32_t formID);                      // the other way: the number in the plugin file

    // Blocks for other DLLs that read the lists of plugins out of the TESDataHandler. The lists are at the same offsets there, and have the
    // plugins that share too. Null when nothing shares
    const void* Shown(bool whole = false);   // whole: the full list has every plugin that shares, and can have more than 255
    const void* ShownLights();               // the light list has light plugins only
    const void* ShownToScripts();            // the full list has every index in its place, and then plugins that share: 254 at most
    RE::TESFile* Shown(std::uint8_t place);  // the plugin at that place of Shown's full list. Null: nothing shares, or the list is shorter

    // Turns a FormID in the save that is being loaded into the one of now. 0: its plugin or its record is gone
    std::uint32_t FromCoSave(std::uint32_t saved);
    // The last load of a save failed and the game went on as it was. FromCoSave would still go by the plugins of the save that failed
    inline bool refused = false;
    bool InSaves();  // whether a save of this session, old or new, can have entries of shared indexes

    // Writes the map into the co-save as its first record, when it is needed
    void SaveMap(SKSE::SerializationInterface* save);

    // The map's file. It is in the folder of the saves that need it, which is known once the game has read its settings
    std::filesystem::path MapPath();
}
