// The entry point: loads the engine part and passes SKSE's messages on. What happens from here to a loaded save is at the top of
// Engine.cpp.
#include "Engine.h"
#include "Map.h"
#include "Redirect.h"
#include "Verify.h"
#include "Version.h"

#include <windows.h>

// The released mod has no settings. These are for the tests: test/run.sh writes the file
#ifdef INDEXMAPPER_VERIFY
namespace {
    constexpr const char* kIni = ".\\Data\\SKSE\\Plugins\\IndexMapperNG.ini";

    Engine::Settings ReadSettings() {
        Engine::Settings settings;
        settings.always = GetPrivateProfileIntA("Limit", "Always", 1, kIni) != 0;
        settings.maxFull = std::clamp(GetPrivateProfileIntA("Limit", "MaxFullPlugins", 254, kIni), 6U, 254U);
        settings.maxLight = std::clamp(GetPrivateProfileIntA("Limit", "MaxLightPlugins", 4096, kIni), 0U, 4096U);
        const auto list = [](const char* key, std::vector<std::string>& out) {
            std::string names(0x7FFF, '\0');
            names.resize(GetPrivateProfileStringA("Limit", key, "", names.data(), static_cast<DWORD>(names.size()), kIni));
            for (const auto part : std::views::split(names, ','))
                if (!part.empty()) out.push_back(Shared::Lower(std::string(part.begin(), part.end())));
        };
        list("Keep", settings.keep);
        list("TrustDlls", settings.trust);
        return settings;
    }
}
#endif

SKSEPluginInfo(.Version = {Project::Version::MAJOR, Project::Version::MINOR, Project::Version::PATCH}, .Name = Project::NAME,
    .Author = Project::AUTHOR, .SupportEmail = "N/A")

// Index Mapper NG cannot run, for example in a game version that it does not know. When plugins have shared an index in this playthrough,
// saves would lose what they have of these: the game stops before one can be loaded. Without a map there is only a message, and only when
// more plugins are active than the game allows
    static void Off(const char* problem) {
    std::uint32_t full = 0;
    std::uint32_t light = 0;
    for (const RE::TESFile* file : RE::TESDataHandler::GetSingleton()->files)
        if (file && file->recordFlags.all(RE::TESFile::RecordFlag::kChecked)) ++(file->IsLight() ? light : full);
    const bool map = std::filesystem::exists(Engine::MapPath());
    if (!map && full <= 254 && light <= 4096) return;
    if (!map)
        MessageBoxA(nullptr,
            std::format(
                "Index Mapper NG is off: {}. More plugins are active than the game allows: many records are wrong. Do not save.", problem)
                .c_str(),
            "Index Mapper NG", MB_ICONWARNING | MB_SETFOREGROUND);
    else
        SKSE::stl::report_and_fail(
            std::format("Index Mapper NG cannot run: {}. Saves made with its moved plugins would be damaged. "
                        "To play without them, remove {}.",
                problem, Engine::MapPath().string()));
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    Redirect::Near(SKSE::GetTrampoline(), 600, GetModuleHandleW(nullptr));
    SKSE::GetSerializationInterface()->SetUniqueID(Shared::kCoSave);
    SKSE::GetSerializationInterface()->SetSaveCallback(Engine::SaveMap);
    static const char* problem = nullptr;  // why Index Mapper NG is off
    static bool alone = false;             // for the tests: nothing is changed, only the checks run
    static Engine::Settings settings;
#ifdef INDEXMAPPER_VERIFY
    alone = GetPrivateProfileIntA("Limit", "MaxFullPlugins", 254, kIni) == 0;
    settings = ReadSettings();
    Verify::Listen();
#endif
    static const auto* interfaces = skse;
    static const auto install = [] {
        if (!alone && (problem = Engine::Install(std::move(settings), interfaces)) != nullptr) SKSE::log::error("off: {}", problem);
    };
    // One listener for everything: SKSE ignores a second one of the same plugin, and does not say so
    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* message) {
        // Skyrim VR: only now, as SkyrimVRESL is loaded after this DLL and would write its changes over these
        if (message->type == SKSE::MessagingInterface::kPostLoad && REL::Module::IsVR()) install();
        const bool on = !alone && !problem;
        if (message->type == SKSE::MessagingInterface::kPostLoad && on) {
            Redirect::Reserve();
            Redirect::LookAhead();
        }
        if (message->type == SKSE::MessagingInterface::kPostPostLoad && on && REL::Module::IsVR()) Engine::HandOut();
        if (message->type == SKSE::MessagingInterface::kInputLoaded && on) Redirect::LookAhead();
        if (message->type == SKSE::MessagingInterface::kDataLoaded && problem) Off(problem);
        if (message->type == SKSE::MessagingInterface::kPostLoadGame) Engine::refused = !message->data;
#ifdef INDEXMAPPER_VERIFY
        Verify::Heard(message, alone);
#endif
    });
    if (!REL::Module::IsVR()) install();
    return true;
}
