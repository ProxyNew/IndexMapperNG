#pragma once

// Which records other mods ask for by the name of a plugin and a number, in settings, scripts and DLLs. These keep their number

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace Named {
    // What the files say about one plugin
    struct Plugin {
        std::set<std::string> dlls;  // DLLs that name it, in small letters. Which numbers they have in their code is not known
        bool rule = false;           // a rule for all of its records names it (SPID, KID, FLM and others)
        bool set = false;            // settings or a script name it
        bool alone = false;          // a script that names it compares indexes: it needs one of its own
        bool spelledOut = false;     // settings have a whole light FormID of it
        std::vector<std::shared_ptr<const std::vector<std::uint32_t>>> numbers;  // those beside its name, one sorted list for each file
        // Whether a file has this number beside the name, hexadecimal or decimal
        bool Has(std::uint32_t raw) const;
    };
    // Reads all settings, scripts and DLLs in Data, also those in archives, and searches them for these plugins. The names are in small
    // letters
    std::map<std::string, Plugin, std::less<>> Find(const std::set<std::string, std::less<>>& plugins);
}
