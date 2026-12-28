#pragma once

// How the code of other DLLs uses a plugin's index: Analyse finds the places, Redirect.cpp changes them. Dlls.cpp says how it works.
// No types of the game here, so that test/dlls_test.cpp can be built without it.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Dlls {
    // Where a value is while an instruction runs
    struct Place {
        enum Kind : std::uint8_t { kNone, kRegister, kStack } kind = kNone;
        std::uint8_t reg = 0;       // numbered as in machine code: rax 0, rcx 1, ... r15
        std::int32_t offset = 0;    // kStack: from the stack pointer at that instruction
        bool form = false;          // it is a pointer to a form, or to something else that has the FormID at inner
        std::int32_t inner = 0x14;  // TESForm::formID
        explicit operator bool() const { return kind != kNone; }
    };

    // What an instruction does with an index. kPlain, kList and kUnknown are never changed, and kNumber only where Changes says so
    enum class Use : std::uint8_t {
        kOwner,     // compares a plugin's index with the first byte of a FormID: does the record belong to the plugin?
        kByIndex,   // calls a function that finds a plugin by its index, with the first byte of a FormID or a loop's counter
        kPosition,  // reads the entry of the game's list of plugins that the first byte of a FormID says
        kNumber,    // reads a plugin's index to put it together with a record's number
        kJoin,      // puts the two together. file: the plugin; formID: the number; to: the register with the index << 18h
        kOriginal,  // takes the number out of a record's FormID, to keep or show it with the plugin's name
        kPlain,     // harmless: compares the index with a constant, or does nothing with it that matters
        kList,      // goes through plugins by their index, without a FormID. Harmless too
        kShown,     // reads where a list of plugins is, or how many are in it. file: the game's data (TESDataHandler)
        kPair,      // compares the first bytes of two FormIDs: are they of one plugin? The FormIDs are formID and copies24[0], and
                    // their first bytes in the registers to and position
        kHand,      // before a call that passes the first byte of a FormID: keeps the FormID for the kPosition in the function called
        kUnknown    // not understood: the game stops, if plugins share an index
    };

    // One place in the code of a DLL that uses an index. Redirect.cpp replaces the instructions there with a jump to new code, which does
    // the same for plugins with an index of their own, and the right thing for those that share one. Addresses are from the start of the
    // DLL's image. A value is "at hand" when it is in a register or on the stack while an instruction runs.
    struct Site {
        // What is replaced
        Use use;
        std::uint32_t at = 0;     // the first instruction that is replaced
        std::uint8_t length = 0;  // how many bytes are, five or more. 0: there is no room for a change
        std::uint8_t to = 0;      // the register that the instruction writes, or compares the index with. kByIndex: the one with the index

        // The comparison and the read of an index
        bool compares = false;  // kOwner: it is cmp byte ptr [file + 478h], reg itself, and not a read of the index before the comparison
        bool swapped = false;   // compares: the operands are the other way round, cmp reg, byte ptr [file + 478h]
        bool byte = false;      // only the lowest byte of `to` is written. kPair: it compares bytes. kShown: the count is read as a byte
        bool high = false;      // that register is ah, ch, dh or bh

        // Where the plugin and the FormID are
        Place file{};           // the plugin's TESFile. kPosition and kShown: the game's data
        std::int32_t disp = 0;  // the offset from file that the instruction has. kOriginal: the mask. kShown with chooses: see there
        Place formID{};         // the record's FormID. kNumber and kJoin: its number
        // When what is needed is not at hand at `at`: an earlier instruction, where it is. formID is meant there then, for kJoin file, for
        // kPair both FormIDs. The value is remembered there, and beforeLength bytes can be moved to make room for that. 0: not needed
        std::uint32_t before = 0;
        std::uint8_t beforeLength = 0;

        std::uint32_t function = 0;  // the check sum of the function it is in, for Reviewed. Set when something in the function is kUnknown

        // kPosition: how the list of plugins is read
        bool copies = false;        // file is where the list is, not the game's data. The moved instructions read a changed copy of that
        bool sum = false;           // the address of the list is file + the register `offset`, not file + disp
        std::uint8_t offset = 0;    // sum: that register
        std::uint8_t position = 0;  // the register with the place in the list. kPair: the register with the second first byte

        // kJoin
        bool fixed = false;          // the number is a constant. The instruction, skip long, runs first: `to` has the FormID then
        std::int32_t rise = 0;       // (any use with before) how much higher the stack pointer is at before than at `at`
        bool mixes = false;          // (kPair) `to` has one FormID xor the other, and the change comes after the instruction that makes it
        std::uint8_t sumLength = 0;  // the instruction's length, when the number is needed after it as it was: it is put back then
        bool once = false;           // another way leads here that does not go through before: what was kept there is used only one time
        bool alone = false;          // at an instruction before the sum, which takes the FormID's first byte away: `to` has no index there

        std::vector<Place> copies24{};  // kNumber: more places that have the same number. kPair: the second FormID

        // The bytes around the instruction
        std::uint8_t lead = 0;  // `at` is so many bytes before the instruction, as there was no room behind it
        std::uint8_t skip = 0;  // the instruction is so long. The others among the length bytes are moved and still run

        // kOriginal
        std::uint8_t mask = 0xFF;  // the register with the mask for the number. FFh: disp is the mask
        bool inverse = false;      // the register has the bits that go
        // The number loses all but three digits because its plugin, file, was found in the light list. A full plugin that shares can be in
        // it too, and keeps six. `to` has the number, or gets the mask when mask is 0
        bool cuts = false;
        bool files = false;  // the mask is made of a plugin's index, for the number beside the name of the record's plugin

        // kByIndex
        std::uint32_t target = 0;  // the function that finds the plugin. kShown with given: the function called
        bool counted = false;      // with a loop's counter and no FormID: the loop goes through all plugins

        // The replaced bytes end with a jump, which the new code makes itself
        std::uint32_t then = 0;  // where it goes. 0: there is none
        std::uint8_t tail = 0;   // how long it is
        bool calls = false;      // it is a call, and comes back to the instruction after it
        std::uint8_t when = 0;   // it has a condition: its opcode in the short form. 0: it has none

        // kShown: the register with the game's data gets a copy with the lists that this DLL is to see
        bool whole = false;     // the DLL looks for a record's plugin: it needs every one that shares, also beyond the 254th
        bool scripts = false;   // the list for scripts of SKSE or Skyrim Platform: every index of the game's keeps its plugin
        bool lights = false;    // the light list has to be without full plugins: the DLL takes any that it finds there for a light one
        bool restores = false;  // the game's data is needed in that register afterwards: it is put back
        bool given = false;     // it is a call of target, which adds the list's offset to the game's data in rcx
        bool chooses = false;   // the instruction makes the list's offset, disp, in rax. It gets another, that leads to the copy
        bool after = false;     // the instruction has no room: this is behind it, and the register `to` has what it read

        bool gives = false;  // the index goes on to other functions of the DLL, or is kept by the plugin's name
        // kNumber: the index is only shifted by 0Ch, like a light plugin's slot. A full plugin that shares can be among the light ones that
        // the DLL sees. Its index is given shifted by 0Ch already
        bool wide = false;
        bool handed = false;   // kPosition: the place in the list comes from the caller, where a kHand has kept the FormID
        bool entry = false;    // kPosition: the instruction reads the entry itself, as Skyrim VR has the list inside its data
        bool address = false;  // kNumber: the instruction takes the address of the index, which is read later
        bool missed = false;   // kNumber: the number is at hand neither here nor where the two are put together. Then it stays as it is
        bool vectors = false;  // the function uses 256-bit registers, which the new code has to keep
        std::string text{};    // kUnknown: what is there, for the log
    };

    // Functions of single mods, by their check sums, that Reviewed knows and that are changed by hand (see Redirect.cpp).
    // PapyrusUtil and SexLabUtil: a table of which index each plugin had in a save. The DLL's lookup in it is replaced
    inline constexpr std::uint32_t kStorage = 0x25587FDC, kSexLab = 0x81AF6C94;
    // SSE Display Tweaks: a table of plugins by index, for which loading screens to show. Each plugin gets its own place in it
    inline constexpr std::uint32_t kFilter = 0x58221811;
    // SmartTalk: its quest filter names plugins by their index, in tables and FormIDs of its own. Each plugin gets a name of its own
    inline constexpr std::uint32_t kQuests = 0x987C3B28;
    // Smart Harvest: compares records with plugins by the first digits of their FormIDs. Each plugin gets digits of its own
    inline constexpr std::uint32_t kHarvest = 0x73559F77;
    // Soaking Wet: finds the records of its settings by a table of plugins and their indexes. The map is asked for the plugin instead
    inline constexpr std::uint32_t kWet = 0x5B0F6FE1;

    // The game is Skyrim VR, which has its list of plugins in another form. Set this before the first DLL is looked at
    inline bool vr = false;

    // Every place in a DLL that uses an index. image: the DLL as it is in memory; name: of its file
    std::vector<Site> Analyse(std::span<const std::uint8_t> image, std::string_view name);
    // Whether something is changed at a site
    bool Changes(const Site& site);
    // For a kUnknown in a function that somebody has read and that is right with shared indexes: what the function does with the index.
    // Null for all others. function: its check sum
    const char* Reviewed(std::uint32_t function, std::string_view dll);
    // The address of a change that needs some of the same bytes as another one, so that not both can be made. 0: there is none
    std::uint32_t Overlap(const std::vector<Site>& sites);
}
