#pragma once

// Changes other DLLs' code in memory, so that they ask the map about plugins that share an index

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
    // Has the result for every loaded SKSE plugin, and gets the memory for the changes. No code is changed yet. The text says why plugins
    // cannot share an index beside these DLLs; empty: they can. trust: names of DLLs, in small letters, to go on with although they are not
    // understood. share: false when no plugin shares anyway, so that no DLL can take one for another
    std::string Prepare(const std::vector<std::string>& trust, bool share = true);
    // Changes the code
    void Install();

    // DLLs, in small letters, that ask for a plugin's index by its name and keep it, to make records there
    std::set<std::string> TakesIndexes();
    // Plugins, in small letters, that a DLL asks an index of their own for, with the export IndexMapperNG_OwnIndex. See docs/API.md
    std::set<std::string> OwnIndexes();
    // DLLs that put an index and a record's number together in a place where the map cannot be asked. Not those in trust
    std::set<std::string> JoinsUnasked(const std::vector<std::string>& trust);
}
