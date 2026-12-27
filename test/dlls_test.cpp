// What the analysis in Dlls.cpp finds in DLL files: dlls_test <folder> [name]
//
// Prints a line for every place that uses a plugin's index, in all DLLs of the folder or in the one with that name. At the end it prints
// how many there are of each kind. Environment variables:
//   VR=1     takes the DLLs as in Skyrim VR
//   SITES=1  prints everything about each place as a line of JSON too, which test/twice.py reads
#include "../src/Dlls.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execution>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>

// In the order of Dlls::Use
constexpr std::array kNames{"owner", "by index", "position", "number", "join", "original",
                            "plain", "list",     "shown",    "pair",   "hand", "UNKNOWN"};

// Whether it is an SKSE plugin or SKSE itself: Index Mapper NG looks at no others
bool IsPlugin(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::string file((std::istreambuf_iterator<char>(in)), {});
    const std::wstring name = path.filename().wstring();
    return file.contains("SKSEPlugin_") || name.starts_with(L"skse64_") || name.starts_with(L"sksevr_") || path.stem() == "SkyrimSE";
}

// A DLL file laid out as in memory
std::vector<std::uint8_t> MapFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<std::uint8_t> file((std::istreambuf_iterator<char>(in)), {});
    const auto word = [&](std::size_t at) {
        std::uint32_t value = 0;
        if (at + 4 <= file.size()) std::memcpy(&value, file.data() + at, 4);
        return value;
    };
    const std::uint32_t pe = word(0x3C);
    if (word(pe) != 0x4550) return {};  // "PE"
    std::vector<std::uint8_t> image(word(pe + 24 + 56));
    std::copy_n(file.begin(), std::min<std::size_t>(word(pe + 24 + 60), file.size()), image.begin());
    const std::uint32_t sections = word(pe + 6) % 0x10000, first = pe + 24 + (word(pe + 20) & 0xFFFF);
    for (std::uint32_t i = 0; i < sections; ++i) {
        const std::uint32_t head = first + 40 * i;
        const std::size_t from = std::min<std::size_t>(word(head + 20), file.size());
        const std::size_t to = std::min<std::size_t>(word(head + 12), image.size());
        const std::size_t size = std::min<std::size_t>(word(head + 16), std::min(file.size() - from, image.size() - to));
        std::copy_n(file.begin() + from, size, image.begin() + to);
    }
    return image;
}

std::string ToJson(const Dlls::Place& place) {
    return "[" + std::to_string(place.kind) + "," + std::to_string(place.reg) + "," + std::to_string(place.offset) + "," +
           std::to_string(place.form) + "," + std::to_string(place.inner) + "]";
}

// Everything about a site, for test/twice.py
void PrintJson(const std::string& dll, const Dlls::Site& site) {
    std::string copies;
    for (const auto& one : site.copies24) copies += (copies.empty() ? "" : ",") + ToJson(one);
    std::printf("SITE {\"dll\":\"%s\",\"use\":\"%s\",\"at\":%u,\"length\":%d,\"to\":%d,", dll.c_str(),
                kNames[static_cast<std::size_t>(site.use)], site.at, site.length, site.to);
    std::printf("\"compares\":%d,\"swapped\":%d,\"byte\":%d,\"high\":%d,", site.compares, site.swapped, site.byte, site.high);
    std::printf("\"file\":%s,\"disp\":%d,\"id\":%s,", ToJson(site.file).c_str(), site.disp, ToJson(site.formID).c_str());
    std::printf("\"before\":%u,\"blen\":%d,\"copies\":%d,\"sum\":%d,", site.before, site.beforeLength, site.copies, site.sum);
    std::printf("\"offset\":%d,\"position\":%d,\"fixed\":%d,\"alone\":%d,", site.offset, site.position, site.fixed, site.alone);
    std::printf("\"sumLength\":%d,\"tail\":%d,\"whole\":%d,\"mixes\":%d,", site.sumLength, site.tail, site.whole, site.mixes);
    std::printf("\"copies24\":[%s],\"lead\":%d,\"skip\":%d,\"mask\":%d,", copies.c_str(), site.lead, site.skip, site.mask);
    std::printf("\"target\":%u,\"then\":%u,\"chooses\":%d,\"wide\":%d,", site.target, site.then, site.chooses, site.wide);
    std::printf("\"handed\":%d,\"address\":%d,\"after\":%d,\"changes\":%d}\n", site.handed, site.address, site.after, Dlls::Changes(site));
}

const char* NameOf(const std::string& dll, const Dlls::Site& site) {
    if (site.lights) return "light list";
    if (site.cuts) return "three digits";
    if (Dlls::Reviewed(site.function, dll)) return "reviewed";
    return site.counted ? "counted" : kNames[static_cast<std::size_t>(site.use)];
}

void Print(const std::string& dll, const Dlls::Site& site) {
    if (site.gives) std::printf("%s %X: gives, fn %08X %s\n", dll.c_str(), site.at, site.function, site.text.c_str());
    std::printf("%s %X: %s, id %d %d %X%s before %X+%d fn %08X %s\n", dll.c_str(), site.at, NameOf(dll, site), site.formID.kind,
                site.formID.reg, site.formID.offset, site.formID.form ? " form" : "", site.before, site.beforeLength, site.function,
                site.text.c_str());
}

int main(int count, char** arg) {
    Dlls::vr = std::getenv("VR") != nullptr;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(arg[1])) {
        const auto& path = entry.path();
        if (_wcsicmp(path.extension().c_str(), L".dll") != 0) continue;
        if (count > 2 && _stricmp(path.stem().string().c_str(), arg[2]) != 0) continue;
        if (IsPlugin(path)) files.push_back(path);
    }
    std::mutex lock;
    std::array<std::size_t, kNames.size()> all{};
    std::size_t missed = 0;
    const auto milliseconds = [](std::chrono::steady_clock::time_point since) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
    };
    const auto begin = std::chrono::steady_clock::now();
    std::for_each(std::execution::par, files.begin(), files.end(), [&](const auto& path) {
        const std::string dll = path.stem().string();
        const auto image = MapFile(path);
        const auto start = std::chrono::steady_clock::now();
        const auto sites = Dlls::Analyse(image, dll);
        const auto took = milliseconds(start);
        const std::lock_guard guard(lock);
        if (took > 300) std::printf("%s took %lld ms\n", dll.c_str(), took);
        if (const auto at = Dlls::Overlap(sites)) std::printf("%s %X: OVERLAP\n", dll.c_str(), at);
        if (std::getenv("SITES"))
            for (const auto& site : sites) PrintJson(dll, site);
        for (const auto& site : sites) {
            ++all[static_cast<std::size_t>(site.use)];
            missed += site.missed;
            Print(dll, site);
        }
    });
    std::printf("%zu DLLs in %lld ms:", files.size(), milliseconds(begin));
    for (std::size_t i = 0; i < kNames.size(); ++i) std::printf(" %s %zu", kNames[i], all[i]);
    std::printf(" (numbers missed %zu)\n", missed);
}
