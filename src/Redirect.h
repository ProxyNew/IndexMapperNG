#pragma once

// Finds the DLLs that cannot be used with plugins that share an index, and changes SKSE's code so that it asks the map

#include <set>
#include <string>
#include <vector>

namespace SKSE {
    class Trampoline;
}

namespace Redirect {
    // Once all DLLs are loaded: takes free addresses near each of them, for Near. Release gives back those that were not needed
    void Reserve();
    void Release();
    // Gives room memory for new code: a jump from any part of the module reaches it, and a jump from there reaches all of the module
    void Near(SKSE::Trampoline& room, std::size_t size, const void* module);

    // Once all DLLs are loaded: starts to look at their code on other threads, while the game goes on starting. When it is called again, it
    // looks only at DLLs that have changed their own code since
    void LookAhead();
    // The names of the loaded SKSE plugins that cannot be used with plugins that share, by the alphabet. The log says why for each
    std::vector<std::string> Unsupported();
    // Gets the memory for the changes in SKSE. No code is changed yet. The text says why that is not possible; empty: it is
    std::string Prepare();
    // Changes the code
    void Install();

    // Plugins, in small letters, that a DLL asks an index of their own for, with the export IndexMapperNG_OwnIndex. See docs/API.md
    std::set<std::string> OwnIndexes();
}
