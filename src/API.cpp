// The functions that other DLLs get through include/IndexMapperNGAPI.h. docs/API.md says what each of them does.
#include "../include/IndexMapperNGAPI.h"

#include "API.h"
#include "Engine.h"
#include "Map.h"

namespace {
    // The active plugins in load order: by place, by the game's entry, and by name in small letters. These are filled while the game loads,
    // before other DLLs can ask
    std::vector<const RE::TESFile*> active;
    std::unordered_map<const RE::TESFile*, std::uint32_t> places;
    std::unordered_map<std::string, const RE::TESFile*> byName;
    std::atomic<bool> ready = false;

    std::uint32_t FormID(const char* plugin, std::uint32_t number) {
        const auto file = byName.find(Shared::Lower(plugin));
        number &= number >> 24 == 0xFE ? 0xFFF : 0xFFFFFF;  // FE: the whole FormID of a light plugin
        if (file == byName.end() || (number > 0xFFF && (file->second->IsLight() || !Engine::Number(file->second, number))))
            return 0;  // a light plugin has none above FFF
        return Engine::FormID(file->second, number);
    }
    const RE::TESFile* Owner(std::uint32_t formID) { return Engine::Owner(formID); }
    std::uint32_t Count() { return static_cast<std::uint32_t>(active.size()); }
    const RE::TESFile* Plugin(std::uint32_t place) { return place < active.size() ? active[place] : nullptr; }

    constexpr IndexMapperNG::API api{1, FormID, Owner, Engine::Original, Count, Plugin, API::Place};
}

namespace API {
    std::uint32_t Place(const RE::TESFile* plugin) {
        const auto found = places.find(plugin);
        return found == places.end() ? 0xFFFFFFFF : found->second;
    }
    void Fill() {
        active.clear();
        places.clear();
        byName.clear();
        for (const RE::TESFile* file : RE::TESDataHandler::GetSingleton()->files) {
            if (!file || file->compileIndex == 0xFF || Engine::StandsForIndex(file)) continue;
            places.emplace(file, Count());
            byName.emplace(Shared::Lower(file->fileName), file);
            active.push_back(file);
        }
        ready = true;
    }
    void Clear() { ready = false; }
}

extern "C" __declspec(dllexport) const IndexMapperNG::API* IndexMapperNG_GetAPI() { return ready ? &api : nullptr; }
