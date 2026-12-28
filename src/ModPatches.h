#pragma once

// Patches for single mods. ModPatches.cpp says what they are for and how to take them out again

#include "Handler.h"

#include <span>
#include <string_view>
#include <vector>

namespace Redirect {
    // One place in a mod's DLL that is changed.
    //
    // The place is where code is. The DLL's instructions there, length bytes of them, are replaced by a jump that leads to the handler. The
    // handler reads and writes the registers and memory and then says where the code goes on:
    //   behind it   at->next = hook->after. The replaced instructions that come after the first skip bytes are run, and then what follows
    //               them in the DLL. The first skip bytes are NOT run: the handler is there instead of them and has to do what they did.
    //               With skip = 0 all replaced instructions are run after the handler
    //   elsewhere   at the place + to, mostly. None of the replaced instructions is run then: the handler has to do what all of them did,
    //               as far as the code there needs it
    //
    // skip and length have to end where an instruction ends. length is 5 at least, as the jump needs that much. An instruction that is run
    // must not have a relative address in it, as a call or a jump has: it runs at another address
    struct Place {
        Handler* handler;
        std::uint8_t skip = 0;
        std::uint8_t length;
        Register number = rax;  // TableRead only: the register with the record's number
        std::int32_t to = 0;    // where the handler goes on, from the place, when it goes elsewhere. 0: it does not, or knows that itself
        // The bytes of the DLL at the place, and as many behind it as it takes to find them nowhere else in the DLL. ??: any byte
        std::string_view code;
    };

    // The patch for one mod. All its places have to be in the DLL, each of them once: else it is another version and nothing is patched
    struct ModPatch {
        // How the DLL is known. functions: the check sums of functions in it that use an index in a way that Dlls.cpp does not understand.
        // Dlls::Reviewed has the same sums, with the DLL's name: without the patch the game stops for these.
        // files: the DLL's names, in small letters, for mods where Dlls.cpp finds no such function
        std::vector<std::uint32_t> functions{};
        std::vector<std::string_view> files{};
        // With files: the game stops when the patch does not fit and the DLL does not use the API. Without this there is only a line in the log
        bool mustFit = false;
        bool minor = false;  // not even that: little is lost without the patch
        std::vector<Place> places;
    };

    // The patch with this check sum among its functions, or null
    const ModPatch* PatchFor(std::uint32_t function);
    // The patches for a DLL of this name, in small letters: one for each of its versions that differ
    std::vector<const ModPatch*> PatchesFor(std::string_view file);

    // Corrects what Dlls.cpp has found in a DLL, for mods where a use of an index has to be treated in another way
    void CorrectSites(std::span<const std::uint8_t> image, const std::string& name, std::vector<Dlls::Site>& sites);
}
