// The map of shared indexes, without the game: numbers, the file, and what a damaged file does
#include "../src/Map.h"

#include <cstdio>
#include <fstream>
#include <sstream>

namespace {
    int failures = 0;
    void Check(bool ok, const char* what) {
        if (!ok) ++failures, std::printf("FAILED: %s\n", what);
    }
}

int main() {
    bool unread = false;
    const auto path = std::filesystem::temp_directory_path() / "Index Mapper NG-map-test" / "IndexMapperNG.map";
    Shared::Map map;
    map.Clear(0xA1B2C3D4);
    Check(map.Add("a.esp", 0, {0x800, 0x801, 0x803, 0xABCDE}, false) && map.Number("a.esp", 0x801) == 0x801 && map.Number("a.esp", 0xABCDE) == 0xABCDE && !map.Number("a.esp", 0x802), "free numbers stay");
    Check(map.Clashes("b with spaces.esp", 0, {0x7FF, 0x801, 0x802, 0x803}) == 2 && !map.Clashes("b with spaces.esp", 1, {0x801}), "clashes are counted");
    Check(map.Add("b with spaces.esp", 0, {0x7FF, 0x801, 0x802, 0x803}, false) && map.Number("b with spaces.esp", 0x7FF) == 0x7FF && map.Number("b with spaces.esp", 0x801) == 0xFFFFFE && map.Number("b with spaces.esp", 0x803) == 0xFFFFFF, "only taken numbers move, to the top");
    Check(map.Number("a.esp", 0x801) == 0x801, "the first keeps its own");
    Check(map.Add("c.esp", 0, {0x7FF, 0x800, 0x801}, false) && map.Number("c.esp", 0x7FF) == 0xFFFFFB && map.All().back().runs.size() == 1, "numbers in a row stay in a row");
    Check(!map.Index("d.esp") && !map.Number("d.esp", 0x800), "an unknown plugin");
    const auto count0 = map.All().size();
    Check(map.Add("a.esp", 0, {0x800, 0x801}, true) && map.All().size() == count0, "nothing new, nothing added");
    Check(map.Add("a.esp", 0, {0x7FF, 0x800, 0x900}, true) && map.All().size() == count0 + 2 && map.Number("a.esp", 0x7FF) == 0xFFFFFA && map.Number("a.esp", 0x900) == 0x900, "an update only adds");
    Check(map.Add("e.esp", 0, {0x1000, 0x1005, 0x1100}, true) && map.Number("e.esp", 0x1003) == 0x1003 && !map.Number("e.esp", 0x1050) && map.All().back().runs.size() == 2, "small gaps are closed");
    Check(map.Add("a.esp", 3, {0x801}, false) && *map.Index("a.esp") == 3 && map.Number("a.esp", 0x801) == 0x801 && !map.Number("a.esp", 0x800) && map.Clashes("f.esp", 0, {0x800}) == 1, "to another index, and the old numbers stay taken");
    Check(map.Add("a.esp", 0, {0x801}, false) && *map.Index("a.esp") == 0 && map.Number("a.esp", 0x800) == 0x800, "and back");
    Check(map.Add("empty.esp", 2, {}, true) && *map.Index("empty.esp") == 2, "a plugin without records");
    Check(!Shared::Map(map).Add("g.esp", 256, {1}, false), "no more indexes than the game has");
    Shared::Map high;
    high.Clear(2);
    Check(high.Add("low.esp", 0, {0x800}, false) && high.Add("high.esp", 0, {0x800, 0xFFFF00}, false) && high.Add("high.esp", 0, {0x800, 0xFFFF00, 0xFFFFF0, 0xFFFFFE, 0xFFFFFF}, false) &&
              high.Number("high.esp", 0xFFFFF0) == 0xFFFFF0 && high.Number("high.esp", 0xFFFFFE) == 0xFFFFFE && high.Number("high.esp", 0xFFFFFF) && high.Number("high.esp", 0xFFFFFF) != 0xFFFFFF,
        "an update that grows into the numbers given from the top");
    Check(high.Add("null.esp", 0, {0}, false) && high.Number("null.esp", 0) && !high.Clashes("null.esp", 0, {0}), "a record 0 is no clash: it has another number in every index");
    Check(map.Save(path), "saving");
    Shared::Map again;
    Check(again.Load(path) && again.Id() == map.Id() && again.Whole() == map.Whole() && again.Number("b with spaces.esp", 0x801) == 0xFFFFFE && *again.Index("a.esp") == 0, "loading");
    Check(again.Add("h.esp", 0, {0x800}, false) && again.Number("h.esp", 0x800) == 0xFFFFF9, "loaded numbers are taken");
    Shared::Map half;
    half.Clear(1);
    std::vector<std::uint32_t> most;
    for (std::uint32_t raw = 1; raw < 0x700000; ++raw) most.push_back(raw);
    Check(half.Add("a.esp", 0, most, false) && half.Add("b.esp", 0, most, false) && half.Number("b.esp", 1) == 0x1000000 - most.size() && !half.Add("c.esp", 0, most, false), "an index fills up");
    // Damaged files: cut at any place, or with any one character changed
    std::stringstream whole;
    whole << std::ifstream(path, std::ios::binary).rdbuf();
    const std::string text = whole.str();
    const auto loads = [&](const std::string& content) {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
        return Shared::Map().Load(path);
    };
    Check(loads(text), "the whole file");
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::string changed = text;
        changed[i] ^= 1;
        if (loads(changed) || (i + 1 < text.size() && loads(text.substr(0, i)))) Check(false, "a damaged file is refused");
    }
    Check(!loads(text + text), "two files in one are refused");

    // An older map, and two that went different ways
    Shared::Map older;
    older.Clear(7);
    older.Add("a.esp", 0, {1}, false);
    Shared::Map one = older;
    Shared::Map other = older;
    one.Add("b.esp", 0, {1}, false);
    other.Add("c.esp", 0, {1}, false);
    Check(one.Sum(1) == older.Sum(1) && one.Sum(2) != other.Sum(2) && one.Sum(2) != one.Sum(1), "sums tell maps apart");
    Check(one.Extends(older) && !older.Extends(one) && !one.Extends(other) && !one.Extends(one), "a longer map of the same kind");
    // A co-save: another plugin's part, then the map's
    const std::string text1 = one.Whole();
    const auto size = static_cast<std::uint32_t>(text1.size());
    const auto coSave = [&](std::uint32_t id, std::size_t length) {
        const std::uint32_t head[] = {0x45534B53, 1, 0x02020060, 0x01064920, 2, 0, 1, 5};
        const std::uint32_t part[] = {id, 1, size + 12, Shared::kCoSave, 1, size};
        std::ofstream(path, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(head), sizeof(head)).write("12345", 5).write(reinterpret_cast<const char*>(part), sizeof(part)).write(text1.data(), length);
        Shared::Map read;
        return read.LoadCoSave(path) && read.All().size() == 2 && read.Id() == 7;
    };
    Check(coSave(Shared::kCoSave, size), "the map from a co-save");
    Check(!coSave('Next', size) && !coSave(Shared::kCoSave, size - 1), "a co-save without the whole map");
    // Two plugins with a record 0, which patchers make
    Shared::Map zero;
    zero.Clear(9);
    zero.Add("a.esp", 0, {0, 0x800}, false);
    zero.Add("b.esp", 0, {0, 0x801}, false);
    zero.Save(path);
    Shared::Map once;
    once.Load(path);
    Check(once.Whole() == zero.Whole() && once.Number("a.esp", 0) && once.Number("b.esp", 0) && once.Number("a.esp", 0) != once.Number("b.esp", 0) && once.Number("a.esp", 0x800) == 0x800, "records with number 0");
    // Restoring: the newest co-save's map, or a longer one that goes on from it, never one that went another way
    std::filesystem::remove(path);
    const auto now = std::filesystem::file_time_type::clock::now();
    const auto put = [&](const char* name, const Shared::Map& map, int age) {
        const std::string text2 = map.Whole();
        const auto length = static_cast<std::uint32_t>(text2.size());
        const std::uint32_t data[] = {0x45534B53, 1, 0x02020060, 0x01064920, 1, Shared::kCoSave, 1, length + 12, Shared::kCoSave, 1, length};
        const auto file = path.parent_path() / name;
        std::ofstream(file, std::ios::binary | std::ios::trunc).write(reinterpret_cast<const char*>(data), sizeof(data)).write(text2.data(), length);
        std::filesystem::last_write_time(file, now - std::chrono::hours(age));
    };
    const auto restores = [&](Shared::Map from, bool good, const Shared::Map* wanted) {
        const bool restored = from.Restore(path.parent_path(), good, unread);
        return restored == (wanted != nullptr) && (!wanted || from.Whole() == wanted->Whole());
    };
    Check(restores({}, false, nullptr), "no co-save, nothing restored");
    put("old copied in.skse", older, 0);
    put("newest.skse", one, 1);
    put("other way.skse", other, 2);
    Check(restores({}, false, &one), "a lost map: the longest that goes on from the newest");
    Check(restores(older, true, &one), "an older map goes on");
    Check(restores(one, true, nullptr) && restores(other, true, nullptr), "a good map stays");
    Shared::Map foreign;
    foreign.Clear(8);
    foreign.Add("z.esp", 0, {1}, false);
    put("foreign.skse", foreign, -1);
    Check(restores(older, true, &one), "a foreign save does not hide the player's own");
    std::filesystem::remove(path.parent_path() / "foreign.skse");
    for (int i = 0; i < 12; ++i) std::ofstream(path.parent_path() / ("no map" + std::to_string(i) + ".skse")) << "SKSE";
    for (const char* name : {"old copied in.skse", "newest.skse", "other way.skse"}) std::filesystem::last_write_time(path.parent_path() / name, now - std::chrono::hours(99));
    std::filesystem::last_write_time(path.parent_path() / "newest.skse", now - std::chrono::hours(98));
    Check(restores({}, false, &one), "a lost map is looked for in every save");
    std::filesystem::remove_all(path.parent_path());
    std::printf(failures ? "%d failed\n" : "all right\n", failures);
    return failures != 0;
}
