#pragma once

// What the scan in Dlls.cpp cannot say about single DLLs: the patch for SKSE, mods that keep FormIDs, and uses that are right as they are

#include "Handler.h"

#include <span>
#include <string_view>
#include <vector>

namespace Redirect {
    // One place in SKSE that is changed.
    //
    // The place is where code is. The DLL's instructions there, length bytes of them, are replaced by a jump that leads to the handler. The
    // handler reads and writes the registers and memory and then says where the code goes on:
    //   behind it   at->next = hook->after. The replaced instructions that come after the first skip bytes are run, and then what follows
    //               them in the DLL. The first skip bytes are NOT run: the handler is there instead of them and has to do what they did.
    //               With skip = 0 all replaced instructions are run after the handler
    //   elsewhere   none of the replaced instructions is run then: the handler has to do what all of them did
    //
    // skip and length have to end where an instruction ends. length is 5 at least, as the jump needs that much. An instruction that is run
    // must not have a relative address in it, as a call or a jump has: it runs at another address
    struct Place {
        Handler* handler;
        std::uint8_t skip = 0;
        std::uint8_t length;
        // The bytes of the DLL at the place, and as many behind it as it takes to find them nowhere else in the DLL. ??: any byte
        std::string_view code;
    };

    // The check sum of the function in SKSE 2.0.12 for Skyrim VR that lists a plugin's records. Dlls::Reviewed has it too
    inline constexpr std::uint32_t kListsOfSKSEVR = 0x6B8C7662;
    // The places to change in the DLL with this function, or null. All of them have to be in it, each of them once
    const std::vector<Place>* PatchFor(std::uint32_t function);

    // Whether this DLL, its name in small letters, is known to go wrong with plugins that share in a way that its code does not show: it
    // keeps FormIDs in the co-save or in files, or has them written into it
    bool KeepsFormIDs(std::string_view file);

    // Corrects what Dlls.cpp has found in a DLL, for mods whose use of an index is right as it is
    void CorrectSites(std::span<const std::uint8_t> image, const std::string& name, std::vector<Dlls::Site>& sites);
}
