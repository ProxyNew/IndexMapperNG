#pragma once

// The checks of the test build (build.ps1 -Verify): nothing of this is in a release. They know the plugins that test/make_plugins.py makes,
// and write their results to the log.
namespace Verify {
    // Counts the results of one kind of check. The line in the log is written when this goes out of scope
    struct Tally {
        const char* what;
        std::uint32_t right = 0;
        std::uint32_t wrong = 0;
        std::string first;  // the first that was wrong
        void operator()(bool ok, const std::string& detail) {
            ++(ok ? right : wrong);
            if (!ok && first.empty()) first = detail;
        }
        ~Tally() { SKSE::log::info("verify {}: {} right, {} wrong{}{}", what, right, wrong, first.empty() ? "" : "; first: ", first); }
    };
    RE::TESFile* Active(std::string_view name);  // an active plugin by its file's name, or null

    void Loaded(const std::vector<const RE::TESFile*>& moved);  // the plugins and their records are read. moved: those that share
    void Graph();                                               // Graph.cpp: writes check sums of all links between records
    void Playthrough(const RE::TESObjectCELL* cell);            // Kept.cpp: the player is in this cell
    void KeptLoaded();                                          // Kept.cpp: a save is loaded
    void* Room();                                               // Watch.cpp: memory for an entry of a shared index; null: as usual
    void Watch();                                               // Watch.cpp: from now on every read of these entries is noted
    void Trees();                                               // a block of distant trees is updated
    void Listen();                                              // at the start of the game
    // A message of SKSE's. alone: the game runs as it is, without any change of Index Mapper NG's
    void Heard(SKSE::MessagingInterface::Message* message, bool alone);
}
