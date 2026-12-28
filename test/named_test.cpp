// The search for plugins and record numbers that other mods name, on a small Data folder made in the folder given
#include "Named.h"

#include <cstdio>
#include <filesystem>
#include <fstream>

int main(int, char** argv) {
    namespace fs = std::filesystem;
    const fs::path top = argv[1];
    fs::remove_all(top);
    const auto file = [&](const char* name, const std::string& text) {
        const fs::path path = top / "Data" / name;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    };
    file("SKSE/Plugins/SkyPatcher/leveledList/Weapons.ini", "filterByLLs=More Weapons.esp|0086D:addToLLs=Other.esp|03802~1~1");
    file("Rules_KID.ini", "Keyword = Word|Weapon|Whole.esp");
    file("SKSE/Plugins/Maker.dll", std::string("\0M\0a\0d\0e\0.\0e\0s\0p\0\0Narrow.esm\0", 29));
    file("Scripts/Prefix.pex", std::string("\0\x0c" "Prefixed.esp\0\x0cGetModByName\0\x0aget_prefix", 40));
    file("Scripts/Compare.pex", std::string("\0\x0b" "Scripted.esl\0\x0cGetModByName\0\x09GetFormID\3\0\0\x08\x12", 44));
    file("SKSE/Plugins/Cache.json", R"({"More Weapons.esp":[2049,2050],"Other.esp":[2051],"0x805~Nobody.esp":1})");
    file("SKSE/Plugins/List.txt", "Listed.esp, Too.esp\n0x901\n0x902");
    fs::current_path(top);
    const auto found = Named::Find({"more weapons.esp", "weapons.esp", "other.esp", "whole.esp", "made.esp", "narrow.esm", "scripted.esl", "prefixed.esp", "nobody.esp", "absent.esp", "listed.esp", "too.esp"});
    int wrong = 0;
    const auto check = [&](bool right, const char* what) { if (!right) std::printf("WRONG: %s\n", what), ++wrong; };
    const auto& at = [&](const char* name) -> const Named::Plugin& { return found.find(name)->second; };
    check(at("more weapons.esp").set && at("more weapons.esp").Has(0x86D), "a record in settings keeps its number");
    check(at("other.esp").Has(0x3802), "a second plugin in the same line");
    check(at("whole.esp").rule, "a rule for a whole plugin");
    check(at("made.esp").dlls.contains("maker.dll") && at("narrow.esm").dlls.contains("maker.dll"), "a DLL's names, in wide and narrow characters");
    check(at("scripted.esl").alone && at("scripted.esl").Has(0x812), "a script that compares indexes, and a number in it");
    check(at("prefixed.esp").alone, "a script that compares an index from another script's get_prefix");
    check(!at("absent.esp").set && at("absent.esp").dlls.empty(), "a plugin that nothing names");
    check(at("more weapons.esp").Has(2050) && !at("more weapons.esp").Has(2051) && at("other.esp").Has(2051), "a list of many plugins' records");
    check(at("nobody.esp").Has(0x805), "a number before the name");
    check(at("listed.esp").Has(0x902) && at("too.esp").Has(0x902), "names in a row, then numbers");
    std::puts(wrong ? "names: WRONG" : "names: all right");
    return wrong;
}
