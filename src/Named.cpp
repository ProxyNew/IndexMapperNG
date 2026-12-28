// Finds out which records other mods ask for by a plugin's name and a number. Such a record is to keep its number.
//
// Find reads every settings file, script and DLL in Data, also those in archives, and searches each for the names of plugins. What a file
// means by a name is not known. So every number that stands beside a plugin's name counts as the number of one of its records: one too many
// costs nothing but a record that keeps its number for no reason, while one that is missed can break a mod.
#include "Named.h"

#include "Map.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <execution>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_set>

namespace Named {
    namespace {
        using Names = std::set<std::string, std::less<>>;

        // A whole file, up to 1 GB
        std::optional<std::string> ReadAll(const std::filesystem::path& path) {
            std::error_code error;
            const auto size = std::filesystem::file_size(path, error);
            std::ifstream file(path, std::ios::binary);
            std::string text(error || size > 1U << 30 ? 0 : size, '\0');
            if (error || text.size() != size || !file.read(text.data(), static_cast<std::streamsize>(size))) return std::nullopt;
            return text;
        }

        // Calls call for every plugin name in a text, with the place where it begins and the place behind it. This has to work in binary
        // files too, where nothing says where a name begins. So each beginning is tried, back from ".es" up to a character that no file
        // name has
        template <class Call>
        void EachName(std::string_view text, const Names& plugins, Call call) {
            for (std::size_t at = text.find(".es"); at != std::string_view::npos; at = text.find(".es", at + 1))
                for (std::size_t from = at; from > 0 && at - from < 255 && static_cast<unsigned char>(text[from - 1]) >= ' ' &&
                                            !std::string_view("\"|/\\:*?<>").contains(text[from - 1]);) {
                    --from;
                    if (const auto found = plugins.find(text.substr(from, at + 4 - from)); found != plugins.end())
                        call(*found, from, at + 4);
                }
        }

        // All numbers in a text, sorted. Each is read as a hexadecimal and as a decimal one, as it is not known how the file writes them
        std::vector<std::uint32_t> Numbers(std::string_view text) {
            std::unordered_set<std::uint32_t> found;
            const auto digit = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
            const auto word = [&](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; };
            for (std::size_t at = 0; at < text.size();) {
                if (!digit(text[at]) || (at && word(text[at - 1]) && text[at - 1] != 'x')) {
                    ++at;
                    continue;
                }
                std::size_t end = at;
                while (end < text.size() && digit(text[end])) ++end;
                if (end - at <= 10 && (end == text.size() || !word(text[end]))) {
                    std::uint64_t value = 0;
                    if (std::from_chars(text.data() + at, text.data() + end, value, 16).ptr == text.data() + end && value <= 0xFFFFFFFF) {
                        found.insert(value & 0xFFFFFF);
                        if (value >> 24 == 0xFE) found.insert(value & 0xFFF);
                    }
                    if (std::from_chars(text.data() + at, text.data() + end, value, 10).ptr == text.data() + end && value <= 0xFFFFFFFF)
                        found.insert(value & 0xFFFFFF);
                }
                at = end;
            }
            std::vector<std::uint32_t> all(found.begin(), found.end());
            std::ranges::sort(all);
            return all;
        }

        // Collects what the files say. Several threads call Text and Dll at once
        class Search {
        public:
            explicit Search(const Names& plugins) : plugins_(plugins) {
                for (const std::string& name : plugins) found_[name];
            }

            // A settings file or a compiled script. rules: the file has rules for whole plugins, as those of SPID and KID
            void Text(std::string text, bool script, bool rules) {
                const std::string whole = script ? text : std::string();  // a script has numbers as bytes, which small letters would change
                text = Shared::Lower(std::move(text));
                std::set<std::string_view> here;     // the plugins that are named
                std::set<std::string_view> ruled;    // those with a rule for the whole plugin
                std::set<std::string_view> spelled;  // those with a whole light FormID
                // Names without a number between them
                struct Group {
                    std::size_t from, to;
                    std::vector<std::string_view> names;
                };
                std::vector<Group> groups;
                EachName(text, plugins_, [&](std::string_view name, std::size_t from, std::size_t to) {
                    here.insert(name);
                    if (groups.empty() || (from > groups.back().to && !script &&
                                              !Numbers(std::string_view(text).substr(groups.back().to, from - groups.back().to)).empty()))
                        groups.push_back({from, to, {}});
                    groups.back().to = to;
                    groups.back().names.push_back(name);
                    if (rules && (!from || text[from - 1] != '~')) ruled.insert(name);  // 0x800~Mod.esp is one record
                    // "Mod.esp|FE012800", as for SkyPatcher. That adds the plugin's index, and with a full one the result is another record
                    const std::size_t at = text.find_first_not_of(" \t|", to);
                    if (!script && at != std::string::npos && at > to && text.substr(to, at - to).contains('|')) {
                        const std::string_view rest = std::string_view(text).substr(at + (text.compare(at, 2, "0x") == 0 ? 2 : 0), 8);
                        if (rest.size() == 8 && rest.starts_with("fe") &&
                            rest.find_first_not_of("0123456789abcdef") == std::string_view::npos)
                            spelled.insert(name);
                    }
                });
                if (here.empty()) return;
                // The numbers in each part of the text between two groups. A group is given the part before it and the one behind it:
                // SmartTalk, for example, writes one list with records of many plugins, and not every number there belongs to each of them.
                // In a script the names and the numbers are in different places, so that all numbers count for every name
                std::vector<std::vector<std::uint32_t>> parts;
                if (script) {
                    auto& numbers = parts.emplace_back(Numbers(text));
                    // An integer in a script's code is a byte 3 for its type, and then the number, highest byte first
                    for (std::size_t at = whole.find('\3'); at != std::string::npos && at + 5 <= whole.size();
                        at = whole.find('\3', at + 1)) {
                        std::uint32_t value = 0;
                        for (std::size_t i = 1; i <= 4; ++i) value = value << 8 | static_cast<unsigned char>(whole[at + i]);
                        if (value && value >> 24 <= 0xFE) numbers.push_back(value & 0xFFFFFF);
                    }
                    std::ranges::sort(numbers);
                } else {
                    for (std::size_t i = 0; i <= groups.size(); ++i) {
                        const std::size_t from = i ? groups[i - 1].to : 0;
                        parts.push_back(Numbers(
                            std::string_view(text).substr(from, i < groups.size() ? groups[i].from - from : std::string_view::npos)));
                    }
                }
                // A script that asks whether a record is a plugin's with "GetFormID() / 0x1000000 == GetModByName(...)". Nothing can answer
                // that for a plugin that shares, so it is not to share. The scripts of
                // Time Flies get the index of a record from a function in another script, get_prefix
                const bool compares =
                    script && text.contains("getmodbyname") && (text.contains("getformid") || text.contains("get_prefix"));
                std::vector<std::shared_ptr<const std::vector<std::uint32_t>>> shared;
                for (auto& part : parts) shared.push_back(std::make_shared<const std::vector<std::uint32_t>>(std::move(part)));
                const std::lock_guard guard(lock_);
                for (const std::string_view name : here) {
                    Plugin& plugin = found_.find(name)->second;
                    plugin.set = true;
                    plugin.alone |= compares;
                    plugin.rule |= ruled.contains(name);
                    plugin.spelledOut |= spelled.contains(name);
                }
                for (std::size_t i = 0; i < groups.size(); ++i)
                    for (const std::string_view name : groups[i].names)
                        for (std::size_t part = script ? 0 : i; part < std::min(shared.size(), i + 2); ++part)
                            found_.find(name)->second.numbers.push_back(shared[part]);
            }

            // A DLL. dll: the name of its file
            void Dll(std::string text, const std::string& dll) {
                std::erase(text, '\0');  // so that a name in wide characters is found too
                text = Shared::Lower(std::move(text));
                EachName(text, plugins_, [&](std::string_view name, std::size_t, std::size_t) {
                    const std::lock_guard guard(lock_);
                    found_.find(name)->second.dlls.insert(Shared::Lower(dll));
                });
            }

            std::map<std::string, Plugin, std::less<>> Take() { return std::move(found_); }

        private:
            const Names& plugins_;
            std::mutex lock_;
            std::map<std::string, Plugin, std::less<>> found_;
        };

        // What kind of file it is, by the extension
        bool Script(std::string_view extension) { return extension == ".pex"; }
        bool Settings(std::string_view extension) {
            static constexpr std::array<std::string_view, 11> all{
                ".ini", ".json", ".jsonc", ".toml", ".yaml", ".yml", ".txt", ".xml", ".cfg", ".csv", ".tsv"};
            return std::ranges::contains(all, extension);
        }
        // Whether a folder has one of these names. Capital and small letters are the same
        bool Is(const std::filesystem::path& folder, std::initializer_list<const wchar_t*> names) {
            const std::filesystem::path own = folder.filename();
            return std::ranges::any_of(names, [&](const wchar_t* name) { return _wcsicmp(own.c_str(), name) == 0; });
        }
        std::string Extension(const std::filesystem::path& path) {
            const auto text = path.extension().u8string();
            return Shared::Lower(std::string(text.begin(), text.end()));
        }

        // Four bytes of an archive as a number, lowest first; 0 behind its end
        std::uint32_t Word(std::string_view text, std::size_t at) {
            std::uint32_t value = 0;
            if (at + 4 <= text.size()) std::memcpy(&value, text.data() + at, 4);
            return value;
        }

        // Unpacks an LZ4 frame, the form in which archives have compressed files. size: how long the result is
        std::string Unpack(std::string_view in, std::size_t size) {
            std::string out;
            if (Word(in, 0) != 0x184D2204 || in.size() < 7 || size > 1U << 28) return out;
            out.reserve(size);
            const auto flags = static_cast<unsigned char>(in[4]);
            std::size_t at = 7 + (flags & 8 ? 8 : 0) + (flags & 1 ? 4 : 0);
            while (at + 4 <= in.size()) {
                const std::uint32_t head = Word(in, at);
                at += 4;
                const std::size_t length = head & 0x7FFFFFFF;
                if (!length || length > in.size() - at) break;
                const std::string_view block = in.substr(at, length);
                at += length + (flags & 0x10 ? 4 : 0);
                if (head >> 31) {
                    out += block;
                    continue;
                }
                const auto more = [&](std::size_t& i, std::size_t value) {
                    if (value != 15) return value;
                    for (unsigned char c = 255; c == 255 && i < block.size(); value += c) c = static_cast<unsigned char>(block[i++]);
                    return value;
                };
                for (std::size_t i = 0; i < block.size();) {
                    const auto token = static_cast<unsigned char>(block[i++]);
                    const std::size_t literals = more(i, token >> 4);
                    if (literals > block.size() - i) return {};
                    out += block.substr(i, literals);
                    i += literals;
                    if (i + 2 > block.size()) break;
                    const std::size_t back =
                        static_cast<unsigned char>(block[i]) | static_cast<std::size_t>(static_cast<unsigned char>(block[i + 1])) << 8;
                    i += 2;
                    const std::size_t copy = more(i, token & 15) + 4;
                    if (!back || back > out.size() || out.size() + copy > 1U << 28) return {};
                    for (std::size_t k = 0; k < copy; ++k) out += out[out.size() - back];
                }
            }
            return out;
        }

        // Gives the scripts and settings in an archive to the search. A BSA of version 105 has a header, then the hash, count and offset of
        // each folder, then each folder's name with the hash, size and offset of its files, and then the names of all files
        void Archive(const std::filesystem::path& path, Search& search) {
            std::ifstream file(path, std::ios::binary);
            std::array<std::uint32_t, 9> head{};
            if (!file.read(reinterpret_cast<char*>(head.data()), sizeof(head)) || head[0] != 0x00415342 || head[1] != 105) return;
            const std::uint32_t folders = head[4], files = head[5];
            const std::size_t size = std::size_t{folders} * 24 + head[6] + folders + std::size_t{files} * 16 + head[7];
            if (size > 1U << 28) return;
            std::string lists(size, '\0');
            if (!file.read(lists.data(), static_cast<std::streamsize>(size))) return;
            std::size_t at = std::size_t{folders} * 24;
            std::size_t name = at + head[6] + folders + std::size_t{files} * 16;
            for (std::uint32_t i = 0; i < folders; ++i) {
                const std::uint32_t count = Word(lists, i * std::size_t{24} + 8);
                at += (head[3] & 1) && at < lists.size() ? 1 + static_cast<unsigned char>(lists[at]) : 0;
                for (std::uint32_t k = 0; k < count && name < lists.size(); ++k, at += 16) {
                    const std::string own = Shared::Lower(lists.c_str() + name);
                    name += own.size() + 1;
                    const std::string extension = own.contains('.') ? own.substr(own.rfind('.')) : "";
                    const std::uint32_t entry = Word(lists, at + 8);
                    const std::uint32_t length = entry & 0x3FFFFFFF;
                    if (!(Script(extension) || Settings(extension)) || length > 1U << 28) continue;
                    std::string data(length, '\0');
                    if (!file.seekg(Word(lists, at + 12)) || !file.read(data.data(), length)) {
                        file.clear();
                        continue;
                    }
                    std::string_view rest = data;
                    if (head[3] & 0x100 && !rest.empty())
                        rest.remove_prefix(std::min<std::size_t>(rest.size(), 1 + static_cast<unsigned char>(rest[0])));
                    const bool packed = ((head[3] & 4) != 0) != ((entry & 0x40000000) != 0);
                    if (packed && rest.size() < 4) continue;
                    search.Text(packed ? Unpack(rest.substr(4), Word(rest, 0)) : std::string(rest), Script(extension), false);
                }
            }
        }
    }

    bool Plugin::Has(std::uint32_t raw) const {
        return std::ranges::any_of(numbers, [&](const auto& file) { return std::ranges::binary_search(*file, raw); });
    }

    std::map<std::string, Plugin, std::less<>> Find(const std::set<std::string, std::less<>>& plugins) {
        Search search(plugins);
        std::vector<std::filesystem::path> files;
        // Dynamic Animation Replacer has a folder for each plugin, and in that one for each record: the paths are read like a text
        std::string folders;
        const auto walk = [&](const std::filesystem::path& top, std::initializer_list<const wchar_t*> without) {
            std::error_code error;
            for (std::filesystem::recursive_directory_iterator at(top, std::filesystem::directory_options::skip_permission_denied, error),
                end;
                !error && at != end; at.increment(error)) {
                std::error_code none;
                if (at->is_directory(none)) {
                    if (Is(at->path(), without)) at.disable_recursion_pending();
                    else if (const auto text = at->path().u8string(); text.contains(u8".es"))
                        folders.append(text.begin(), text.end()) += '\n';
                } else if (const std::string kind = Extension(at->path());
                    Script(kind) || Settings(kind) || (kind == ".dll" && Is(at->path().parent_path(), {L"plugins"}))) {
                    files.push_back(at->path());
                }
            }
        };
        std::error_code error;
        for (std::filesystem::directory_iterator at("Data", error), end; !error && at != end; at.increment(error)) {
            std::error_code none;
            const std::string name = Extension(at->path());
            if (!at->is_directory(none)) {
                if ((Settings(name) && name != ".txt") || name == ".bsa") files.push_back(at->path());  // .txt files here are readmes
                continue;
            }
            if (Is(at->path(), {L"textures", L"sound", L"music", L"video", L"strings", L"grass", L"terrain", L"source", L"shaders",
                                   L"shadersfx", L"lodsettings", L"facegen"}))
                continue;
            // Of the meshes only those of actors, where animation replacers have their settings
            if (Is(at->path(), {L"meshes"})) walk(at->path() / "actors", {L"facegendata"});
            else
                // PapyrusUtil and JContainers write their files while playing, and find the records in them through the map
                walk(at->path(), {L"source", L"storageutildata", L"jcdata"});
        }
        if (!folders.empty()) search.Text(folders, false, false);
        std::for_each(std::execution::par, files.begin(), files.end(), [&](const std::filesystem::path& path) {
            const std::string kind = Extension(path);
            if (kind == ".bsa") return Archive(path, search);
            auto text = ReadAll(path);
            if (!text) return;
            if (kind == ".dll") {
                const auto name = path.filename().u8string();
                return search.Dll(std::move(*text), std::string(name.begin(), name.end()));
            }
            search.Text(std::move(*text), Script(kind),
                kind == ".ini" && !path.parent_path().has_parent_path() && path.filename().native().contains(L'_'));
        });
        return search.Take();
    }
}
