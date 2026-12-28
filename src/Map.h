#pragma once

// Which plugins share an index, and which record has which number there. No game types here: test/map_test.cpp builds it alone.

#include <bitset>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Shared {
    // What is needed of a plugin file: the names of its masters, and the raw FormID of every record. The first byte of that is the place of
    // the record's plugin among the masters, or a higher number for the file itself
    struct Contents {
        struct Record {
            std::uint32_t formID;
            bool placed;  // in a cell or part of a topic: hardly ever asked for by number
        };
        std::vector<std::string> masters;
        std::vector<Record> records;
    };
    bool Read(const std::filesystem::path& path, Contents& out);

    // The numbers first to first + size - 1 of a shared index belong to a plugin's records raw to raw + size - 1. Mostly first is raw
    struct Run {
        std::uint32_t first = 0;
        std::uint32_t size = 0;
        std::uint32_t raw = 0;
    };
    // Numbers that one plugin got on one index
    struct Claim {
        std::string name;  // the plugin's, in small letters
        std::uint32_t index = 0;
        std::vector<Run> runs;
    };

    // Every number that was ever given out. Saves depend on it, so claims are only added, and no number is ever given to another record. A
    // plugin's last claim says which index it is on now: all its records have a number there. The shared indexes are counted from 0 here.
    // Which of the game's indexes each of them is can differ from one start to the next.
    class Map {
    public:
        std::optional<std::uint32_t> Index(const std::string& name) const;  // the shared index that the plugin is on
        // How many of the plugin's records would need another number on this index
        std::size_t Clashes(const std::string& name, std::uint32_t index, const std::vector<std::uint32_t>& raws) const;
        // Gives a plugin's records, sorted by raw FormID, numbers on this index. A record that has one there keeps it. Others get their raw
        // number when it is free, else one from the end of the index. close: small gaps between the records are claimed as well, which
        // keeps the map short. False when the index is full: the map cannot be used any more then
        bool Add(const std::string& name, std::uint32_t index, const std::vector<std::uint32_t>& raws, bool close);
        // The number that a record has on the index that the plugin is on now; 0: none
        std::uint32_t Number(const std::string& name, std::uint32_t raw) const;
        const std::vector<Claim>& All() const { return all_; }
        std::uint32_t Id() const { return id_; }
        void Clear(std::uint32_t id);
        // The check sum of the first claims. A save has how many claims there were when it was made, and their sum. Its FormIDs mean the
        // same in every map that begins with those claims. They mean nothing in an older map, or in one that got other claims since
        std::uint64_t Sum(std::size_t count) const { return sums_[count]; }
        bool Load(const std::filesystem::path& path);
        // Reads the map from a co-save (.skse). False when there is none in it, not a whole one, or one whose text is not longer than that
        bool LoadCoSave(const std::filesystem::path& path, std::size_t longer = 0);
        // Takes the longest map that the newest ten co-saves of a folder have, of those that go on from this map. When this map is not
        // whole, it is the longest of all co-saves that goes on from the newest one: the files' dates may be new, from a copy. False when
        // there is none. unread: set when a co-save cannot be read
        bool Restore(const std::filesystem::path& folder, bool whole, bool& unread);
        // True when this map has every claim of the other, in the same order, and more
        bool Extends(const Map& other) const { return all_.size() > other.all_.size() && Sum(other.all_.size()) == other.sums_.back(); }
        std::string Whole() const;  // the text that the file and the co-save have
        bool Save(const std::filesystem::path& path) const;

    private:
        using Raws = std::map<std::uint32_t, Run>;  // a plugin's runs on one index, by the first raw FormID
        // Which numbers of an index are taken
        struct Used {
            std::unordered_map<std::uint32_t, std::bitset<0x1000>> pages;
            std::uint32_t top = 0x1000000;                // everything from here on is taken
            bool operator[](std::uint32_t number) const;  // whether it is not free
            bool Has(std::uint32_t number) const;         // whether it was given out
            void Set(std::uint32_t number) { pages[number >> 12][number & 0xFFF] = true; }
        };
        bool Parse(std::istream& file);
        bool Take(Claim claim);
        const Raws* Of(const std::string& name, std::uint32_t index) const;
        static std::uint32_t In(const Raws* raws, std::uint32_t raw);
        static std::string Text(const Claim& claim);

        std::uint32_t id_ = 0;
        std::vector<Claim> all_;
        std::vector<std::uint64_t> sums_{0};                          // the check sum of none, one, two ... claims
        std::unordered_map<std::string, std::uint32_t> now_;          // the index that each plugin is on
        std::map<std::pair<std::string, std::uint32_t>, Raws> raws_;  // by plugin and index
        std::map<std::uint32_t, Used> used_;                          // by index
    };

    constexpr std::uint32_t kCoSave = 'IMNG';  // Index Mapper NG's part of a co-save, and the type of the one record in it

    std::string Lower(std::string text);  // in small letters
}
