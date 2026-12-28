// Reads plugin files, and keeps the map: which numbers each plugin's records have in the shared index that it is on. The map is a list of
// claims, to which more are only added. It is written to a file beside the saves, and into every co-save. The rules are in Map.h.
#include "Map.h"

#include <functional>
#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <ranges>
#include <sstream>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace Shared {
    namespace {
        // A read-only view of a whole file
        class View {
        public:
            explicit View(const std::filesystem::path& path) {
                file_ = CreateFileW(
                    path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
                LARGE_INTEGER size{};
                if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &size) || !size.QuadPart) return;
                mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
                if (mapping_) data_ = static_cast<const std::uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
                if (data_) size_ = static_cast<std::uint64_t>(size.QuadPart);
            }
            ~View() {
                if (data_) UnmapViewOfFile(data_);
                if (mapping_) CloseHandle(mapping_);
                if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
            }
            View(const View&) = delete;
            View& operator=(const View&) = delete;

            std::uint64_t Size() const { return size_; }
            const char* At(std::uint64_t offset) const { return reinterpret_cast<const char*>(data_ + offset); }
            template <class T>
            T Get(std::uint64_t offset) const {
                T value;
                std::memcpy(&value, data_ + offset, sizeof(T));
                return value;
            }

        private:
            HANDLE file_ = INVALID_HANDLE_VALUE;
            HANDLE mapping_ = nullptr;
            const std::uint8_t* data_ = nullptr;
            std::uint64_t size_ = 0;
        };

        constexpr std::uint64_t kHeader = 24;  // the size of a record's or group's header in a plugin file
        constexpr std::string_view kMagic = "IndexMapperNG map 2 ";
    }

    bool Read(const std::filesystem::path& path, Contents& out) {
        const View file(path);
        // The file's own record: only the names of the masters are of interest
        if (file.Size() < kHeader || std::memcmp(file.At(0), "TES4", 4) != 0) return false;
        const std::uint64_t head = kHeader + file.Get<std::uint32_t>(4);
        if (head > file.Size()) return false;
        std::uint64_t large = 0;  // the size of the next subrecord, from a subrecord XXXX before it, when 16 bits are not enough
        for (std::uint64_t at = kHeader; at + 6 <= head;) {
            const std::uint64_t size = large ? large : file.Get<std::uint16_t>(at + 4);
            if (at + 6 + size > head) return false;
            large = std::memcmp(file.At(at), "XXXX", 4) == 0 && size == 4 ? file.Get<std::uint32_t>(at + 6) : 0;
            if (std::memcmp(file.At(at), "MAST", 4) == 0) out.masters.emplace_back(file.At(at + 6), strnlen(file.At(at + 6), size));
            at += 6 + size;
        }
        // Then groups and records. A group's header is stepped over, so that all records come one after the other
        bool world = false;  // in the top group of cells, worldspaces or topics
        for (std::uint64_t at = head; at + kHeader <= file.Size();) {
            if (std::memcmp(file.At(at), "GRUP", 4) == 0) {
                if (file.Get<std::uint32_t>(at + 12) == 0)
                    world = std::string_view("CELL WRLD DIAL").contains(std::string_view(file.At(at + 8), 4));
                at += kHeader;
                continue;
            }
            const std::string_view type(file.At(at), 4);
            out.records.push_back({file.Get<std::uint32_t>(at + 12), world && type != "CELL" && type != "WRLD" && type != "DIAL"});
            at += kHeader + file.Get<std::uint32_t>(at + 4);
        }
        return true;
    }

    bool Map::Used::operator[](std::uint32_t number) const {
        return number >= top || !number || Has(number);  // 0 is never free: a record with that number, as patchers make, gets another
    }

    bool Map::Used::Has(std::uint32_t number) const {
        const auto page = pages.find(number >> 12);
        return page != pages.end() && page->second[number & 0xFFF];
    }

    // The number that a record has by these runs; 0: none
    std::uint32_t Map::In(const Raws* raws, std::uint32_t raw) {
        if (!raws) return 0;
        auto at = raws->upper_bound(raw);
        if (at == raws->begin()) return 0;
        const Run& run = std::prev(at)->second;
        return raw - run.raw < run.size ? run.first + (raw - run.raw) : 0;
    }

    const Map::Raws* Map::Of(const std::string& name, std::uint32_t index) const {
        const auto found = raws_.find({name, index});
        return found == raws_.end() ? nullptr : &found->second;
    }

    std::optional<std::uint32_t> Map::Index(const std::string& name) const {
        const auto found = now_.find(name);
        return found == now_.end() ? std::nullopt : std::optional(found->second);
    }

    std::uint32_t Map::Number(const std::string& name, std::uint32_t raw) const {
        const auto index = Index(name);
        return index ? In(Of(name, *index), raw) : 0;
    }

    std::size_t Map::Clashes(const std::string& name, std::uint32_t index, const std::vector<std::uint32_t>& raws) const {
        const auto used = used_.find(index);
        if (used == used_.end()) return 0;
        const Raws* own = Of(name, index);
        return std::ranges::count_if(raws, [&](std::uint32_t raw) {
            const std::uint32_t number = In(own, raw);
            return raw && (number ? number != raw : used->second[raw]);  // record 0 has another number in every index
        });
    }

    // The check sum goes on over this text (FNV-1a)
    static std::uint64_t Next(std::uint64_t sum, std::string_view text) {
        for (const char c : text) sum = (sum ^ static_cast<std::uint8_t>(c)) * 0x100000001B3;
        return sum;
    }

    // The file is text. The first line has kMagic and the id. Each claim has a line with its index and the plugin's name, and one line for
    // each of its runs: the first number, the size and, when it is not the same as the first number, the first raw FormID. The last line
    // has the check sum
    std::string Map::Text(const Claim& claim) {
        std::string text = std::format("claim {} {}\n", claim.index, claim.name);
        for (const Run& run : claim.runs)
            text += run.first == run.raw ? std::format("{:X} {:X}\n", run.first, run.size)
                                         : std::format("{:X} {:X} {:X}\n", run.first, run.size, run.raw);
        return text;
    }

    void Map::Clear(std::uint32_t id) {
        *this = {};
        id_ = id;
        sums_ = {Next(0xCBF29CE484222325, std::format("{}{:08X}\n", kMagic, id_))};
    }

    // Adds a claim. False when it is not a possible one: the map is damaged then
    bool Map::Take(Claim claim) {
        if (claim.index > 0xFF) return false;
        Used& used = used_[claim.index];
        Raws& raws = raws_[{claim.name, claim.index}];
        for (const Run& run : claim.runs) {
            if (!run.size || !run.first || run.first > 0xFFFFFF || run.raw > 0xFFFFFF ||
                run.size > 0x1000000 - std::max(run.first, run.raw))
                return false;
            const auto next = raws.lower_bound(run.raw);
            if (next != raws.end() && next->first < run.raw + run.size) return false;
            if (next != raws.begin() && std::prev(next)->first + std::prev(next)->second.size > run.raw) return false;
            for (std::uint32_t number = run.first; number < run.first + run.size; ++number)
                if (used.Has(number)) return false;
            for (std::uint32_t number = run.first; number < run.first + run.size; ++number) used.Set(number);
            raws.emplace(run.raw, run);
        }
        while (used.top > 1 && used.Has(used.top - 1)) --used.top;
        now_[claim.name] = claim.index;
        sums_.push_back(Next(sums_.back(), Text(claim)));
        all_.push_back(std::move(claim));
        return true;
    }

    bool Map::Add(const std::string& name, std::uint32_t index, const std::vector<std::uint32_t>& raws, bool close) {
        // First the records that can have their raw number. Neighbours go into one run
        Claim claim{name, index, {}};
        const Raws* own = Of(name, index);
        Used& used = used_[index];
        std::vector<std::uint32_t> others;  // those whose number is taken
        for (const std::uint32_t raw : raws) {
            if (In(own, raw)) continue;
            if (used[raw]) {
                others.push_back(raw);
                continue;
            }
            if (!claim.runs.empty()) {
                Run& last = claim.runs.back();
                const std::uint32_t end = last.first + last.size;
                bool on = raw == end || (close && raw - end <= 0x10);
                for (std::uint32_t gap = end; on && gap < raw; ++gap) on = !used[gap] && !In(own, gap);
                if (on) {
                    last.size = raw + 1 - last.first;
                    continue;
                }
            }
            claim.runs.push_back({raw, 1, raw});
        }
        if ((!claim.runs.empty() || (others.empty() && Index(name) != index)) && !Take(std::move(claim))) return false;
        if (others.empty()) return true;
        // The others get numbers from the end of the index, all in one piece. The Creation Kit counts up from 800, so that nothing asks for
        // these numbers by accident
        claim = {name, index, {}};
        const auto size = static_cast<std::uint32_t>(others.size());
        std::uint32_t top = used.top, free = 0;
        while (free < size) {
            if (top - free <= 0x1000) return false;
            const std::uint32_t number = top - free - 1;
            if (used[number]) {
                top = number;
                free = 0;
            } else {
                ++free;
            }
        }
        const std::uint32_t first = top - size;
        for (std::uint32_t i = 0; i < size; ++i) {
            if (i && others[i] == others[i - 1] + 1) ++claim.runs.back().size;
            else claim.runs.push_back({first + i, 1, others[i]});
        }
        return Take(std::move(claim));
    }

    // The last line is the check sum of the others: without it the file is not whole
    bool Map::Load(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        return Parse(file);
    }

    // SKSE's file begins with 'SKSE', three versions and the number of plugins. Each plugin has its id, the number of its records and their
    // length, each record its type, version and length
    bool Map::LoadCoSave(const std::filesystem::path& path, std::size_t longer) {
        std::ifstream file(path, std::ios::binary);
        std::uint32_t head[5]{};
        if (!file.read(reinterpret_cast<char*>(head), sizeof(head)) || std::memcmp(head, "SKSE", 4) != 0) return false;
        for (std::uint32_t i = 0; i < head[4]; ++i) {
            std::uint32_t part[3]{};
            if (!file.read(reinterpret_cast<char*>(part), sizeof(part))) return false;
            if (part[0] != kCoSave) {
                file.seekg(part[2], std::ios::cur);
                continue;
            }
            std::uint32_t record[3]{};
            if (!file.read(reinterpret_cast<char*>(record), sizeof(record)) || record[0] != kCoSave || record[2] > 1U << 28 ||
                record[2] <= longer)
                return false;
            std::string text(record[2], '\0');
            if (!file.read(text.data(), record[2])) return false;
            std::istringstream whole(text);
            return Parse(whole);
        }
        return false;
    }

    bool Map::Restore(const std::filesystem::path& folder, bool whole, bool& unread) {
        std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> coSaves;
        std::error_code error;
        for (std::filesystem::directory_iterator at(folder, error), end; !error && at != end; at.increment(error)) {
            std::error_code none;
            if (at->is_regular_file(none) && _wcsicmp(at->path().extension().c_str(), L".skse") == 0)
                coSaves.emplace_back(at->last_write_time(none), at->path());
        }
        std::ranges::sort(coSaves, std::greater{});  // the newest first
        bool restored = false;
        std::size_t size = whole ? Whole().size() : 0;  // a map that goes on from this one has more text
        for (std::size_t i = 0; i < coSaves.size() && (i < 10 || !whole); ++i) {
            const auto& coSave = coSaves[i];
            if (std::error_code none; (i < 10 || !restored) &&
                std::filesystem::file_size(coSave.second, none) && std::ifstream(coSave.second, std::ios::binary).get() == EOF)
                unread = true;
            Map saved;
            if (!saved.LoadCoSave(coSave.second, size) || ((whole || restored) && !saved.Extends(*this))) continue;
            *this = std::move(saved);
            restored = true;
            size = Whole().size();
        }
        return restored;
    }

    bool Map::Parse(std::istream& file) {
        std::string line;
        std::uint32_t id = 0;
        if (!std::getline(file, line) || !line.starts_with(kMagic) || !(std::istringstream(line.substr(kMagic.size())) >> std::hex >> id))
            return false;
        Clear(id);
        std::optional<Claim> claim;
        while (std::getline(file, line)) {
            const bool end = line.starts_with("sum ");
            if (end || line.starts_with("claim ")) {
                if (claim && !Take(std::move(*claim))) return false;
                if (end) return line == std::format("sum {:016X}", sums_.back()) && file.peek() == std::istream::traits_type::eof();
                claim.emplace();
                std::istringstream text(line.substr(6));
                if (!(text >> claim->index) || text.get() != ' ' || !std::getline(text, claim->name)) return false;
                continue;
            }
            Run run;
            const int read = sscanf_s(line.c_str(), "%x %x %x", &run.first, &run.size, &run.raw);
            if (!claim || read < 2) return false;
            if (read == 2) run.raw = run.first;
            claim->runs.push_back(run);
        }
        return false;
    }

    std::string Map::Whole() const {
        std::string text = std::format("{}{:08X}\n", kMagic, id_);
        for (const Claim& claim : all_) text += Text(claim);
        return text + std::format("sum {:016X}\n", sums_.back());
    }

    bool Map::Save(const std::filesystem::path& path) const {
        std::error_code error;
        std::filesystem::create_directories(path.parent_path(), error);
        auto temporary = path;
        temporary += ".new";
        {
            const std::string text = Whole();
            const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) return false;
            DWORD written = 0;
            const bool whole = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size() &&
                               FlushFileBuffers(file);
            CloseHandle(file);
            if (!whole) return false;
        }
        for (int tries = 0; !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH); ++tries) {
            if (tries == 10) return false;
            Sleep(100);  // another program, as a virus scanner, can have the old one open for a moment
        }
        return true;
    }

    std::string Lower(std::string text) {
        std::ranges::transform(text, text.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
        return text;
    }
}
