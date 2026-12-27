// A DLL that works with plugin indexes in the ways other mods' DLLs do, and knows nothing of shared ones. Verify.cpp asks it about
// every record of the plugins that share. Not part of a release
#include "../include/IndexMapperNGAPI.h"

#define PROBE extern "C" __declspec(dllexport) __declspec(noinline)

#ifdef AWARE
extern "C" __declspec(dllexport) bool IndexMapperNG_Aware = true;
extern "C" __declspec(dllexport) const char* IndexMapperNG_OwnIndex = "Limit007.esp|NotThere.esp";
SKSEPluginInfo(.Version = {1, 0, 0}, .Name = "IndexMapperNGAware", .Author = "test", .SupportEmail = "N/A")
#else
SKSEPluginInfo(.Version = {1, 0, 0}, .Name = "IndexMapperNGProbe", .Author = "test", .SupportEmail = "N/A")
#endif
SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    return true;
}

// Is the record the plugin's? As SPID and KID ask
PROBE bool Probe_InMod(const RE::TESFile* file, std::uint32_t formID) { return file->IsFormInMod(formID); }

// The first plugin that says so, among all: the comparison inside a loop
PROBE const RE::TESFile* Probe_First(const RE::TESFile* const* files, std::uint32_t count, const RE::TESForm* form) {
    const std::uint32_t formID = form->GetFormID();
    for (std::uint32_t i = 0; i < count; ++i)
        if (files[i]->compileIndex == formID >> 24) return files[i];
    return nullptr;
}

// The plugin of a record by its index: CommonLib's own way
PROBE const RE::TESFile* Probe_ByIndex(const RE::TESForm* form) {
    const std::uint32_t formID = form->GetFormID();
    auto* data = RE::TESDataHandler::GetSingleton();
    return formID >> 24 == 0xFE ? data->LookupLoadedLightModByIndex(static_cast<std::uint16_t>(formID >> 12 & 0xFFF)) : data->LookupLoadedModByIndex(static_cast<std::uint8_t>(formID >> 24));
}

// The same from the list of plugins, at that place: RaceMenu's way
PROBE const RE::TESFile* Probe_Position(std::uint32_t formID) {
    const auto& all = REL::RelocateMember<RE::TESFileCollection>(RE::TESDataHandler::GetSingleton(), 0xD70, 0);
    if (formID >> 24 == 0xFE) return all.smallFiles[formID >> 12 & 0xFFF];
    return formID >> 24 < all.files.size() ? all.files[formID >> 24] : nullptr;
}

// A record by plugin and number
PROBE std::uint32_t Probe_FormID(const char* plugin, std::uint32_t number) { return RE::TESDataHandler::GetSingleton()->LookupFormID(number, plugin); }
PROBE std::uint32_t Probe_Join(const RE::TESFile* file, std::uint32_t number) { return std::uint32_t{file->compileIndex} << 24 | (number & 0xFFFFFF); }

// The number to write beside a plugin's name: CommonLib's way, RaceMenu's and one that chooses the mask first
PROBE std::uint32_t Probe_Local(const RE::TESForm* form) { return form->GetLocalFormID(); }
PROBE std::uint32_t Probe_Text(char* out, std::size_t size, const RE::TESForm* form) {
    const std::uint32_t formID = form->GetFormID();
    const RE::TESFile* file = Probe_Position(formID);
    return file ? static_cast<std::uint32_t>(std::snprintf(out, size, "%s|%06X", file->fileName, formID & 0xFFFFFF)) : 0;
}
PROBE std::uint32_t Probe_Mask(const RE::TESForm* form) { return form->GetFormID() & ((form->GetFormID() & 0xFF000000) == 0xFE000000 ? 0xFFF : 0xFFFFFF); }

// Is a plugin active? Only among the full ones, as DLLs do that know it as an .esp; a count in one byte; both lists
PROBE bool Probe_Active(const char* name) { return RE::TESDataHandler::GetSingleton()->LookupLoadedModByName(name) != nullptr; }
PROBE std::uint32_t Probe_Count() {
    auto* data = RE::TESDataHandler::GetSingleton();
    std::uint32_t count = 0;
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(data->GetLoadedModCount()); ++i) count += data->GetLoadedMods()[i] != nullptr;
    return count + data->GetLoadedLightModCount();
}
// A record's plugin, looked for among the full ones: null when it is not there
PROBE const RE::TESFile* Probe_Search(const RE::TESForm* form) {
    const auto& all = REL::RelocateMember<RE::TESFileCollection>(RE::TESDataHandler::GetSingleton(), 0xD70, 0);
    for (const RE::TESFile* file : all.files)
        if (file->compileIndex == static_cast<std::uint8_t>(form->GetFormID() >> 24)) return file;
    return nullptr;
}
// Are two records of one plugin?
PROBE bool Probe_Same(const RE::TESForm* one, const RE::TESForm* other) { return one->GetFormID() >> 24 == other->GetFormID() >> 24; }
// A number in the code
PROBE std::uint32_t Probe_Fixed(const RE::TESFile* file) { return (std::uint32_t{file->compileIndex} << 24 | std::uint32_t{file->smallFileCompileIndex} << 12) + 0xD62; }

// An ID kept in an object, then the plugin's name and the number out of it, for a file (OStim)
struct Kept {
    std::uint32_t formID;
    __declspec(noinline) std::string Text() const {
        const auto full = static_cast<std::uint8_t>(formID >> 24);
        std::uint32_t number = formID & 0xFFFFFF;
        const RE::TESFile* file = nullptr;
        if (full == 0xFE) {
            file = RE::TESDataHandler::GetSingleton()->LookupLoadedLightModByIndex(static_cast<std::uint16_t>(number >> 12));
            number &= 0xFFF;
        } else file = RE::TESDataHandler::GetSingleton()->LookupLoadedModByIndex(full);
        return (file ? std::string(file->GetFilename()) : std::string()) + "|" + std::format("{:x}", number);
    }
    // ... and back
    __declspec(noinline) bool Read(std::uint32_t number, std::string_view name) {
        auto* data = RE::TESDataHandler::GetSingleton();
        if (const auto* file = data->LookupLoadedModByName(name)) number += file->GetCompileIndex() << 24;
        else if (const auto* light = data->LookupLoadedLightModByName(name)) number += light->GetPartialIndex() << 12;
        else return false;
        formID = number;
        return true;
    }
};
PROBE std::uint32_t Probe_Kept(char* out, std::size_t size, const RE::TESForm* form) { return static_cast<std::uint32_t>(std::snprintf(out, size, "%s", Kept{form->GetFormID()}.Text().c_str())); }
// A number out of a settings file: three digits when the plugin is in the light list (moreHUD)
PROBE std::uint32_t Probe_LightCut(const char* name, std::uint32_t number) {
    const auto* light = RE::TESDataHandler::GetSingleton()->LookupLoadedLightModByName(name);
    static volatile int times = 0;
    if (light) number &= 0xFFF, times = 1;  // as a jump, with the plugin at hand (OStim)
    else number &= 0xFFFFFF, times = 2;
    return number;
}
PROBE std::uint32_t Probe_Back(const char* name, std::uint32_t number) {
    Kept kept{0};
    return kept.Read(number, name) ? kept.formID : 0;
}
// Index and number put together in one place for full and light plugins, right before a call
__declspec(noinline) RE::TESForm* Looked(std::uint32_t formID) {
    static volatile std::uint32_t times = 0;
    times = times + 1;
    return RE::TESForm::LookupByID(formID);
}
PROBE std::uint32_t Probe_Met(const RE::TESFile* file, const std::uint32_t* number) {
    std::uint32_t top = 0;
    if (file->compileIndex == 0xFF) return 0;
    const std::uint32_t raw = *number;
    if (file->compileIndex == 0xFE) {
        if (raw > 0xFFF) return 0;
        top = (0xFFFFE000 | file->smallFileCompileIndex) << 12;
    } else {
        if (raw > 0xFFFFFF) return 0;
        top = std::uint32_t{file->compileIndex} << 24;
    }
    const RE::TESForm* form = Looked(top | raw);
    return form ? form->GetFormID() : 0;
}
// The list by way of functions, as a DLL has it that was built without optimizing
#pragma optimize("", off)
__declspec(noinline) std::size_t Chosen(std::size_t, std::size_t now) { return now; }
__declspec(noinline) std::uintptr_t Member(std::uintptr_t data, std::size_t before, std::size_t now) { return data + Chosen(before, now); }
PROBE bool Probe_ActiveSlow(const char* name) {
    const auto* files = reinterpret_cast<const RE::BSTArray<RE::TESFile*>*>(Member(reinterpret_cast<std::uintptr_t>(RE::TESDataHandler::GetSingleton()), 0, 0xD70));
    for (std::uint32_t i = 0; i < files->size(); ++i)
        if (_stricmp((*files)[i]->fileName, name) == 0) return true;
    return false;
}
#pragma optimize("", on)
PROBE std::uint32_t Probe_Tested(const RE::TESFile* file, const std::uint32_t* number) {
    if (file->compileIndex == 0xFF) return 0;
    const std::uint32_t top = file->compileIndex == 0xFE ? (0xFFFFE000 | file->smallFileCompileIndex) << 12 : std::uint32_t{file->compileIndex} << 24;
    const std::uint32_t formID = top | (*number & 0xFFFFFF);
    if (!formID) return 1;
    const RE::TESForm* form = Looked(formID);
    return form ? form->GetFormID() : 0;
}
PROBE const IndexMapperNG::API* Probe_API() { return IndexMapperNG::Get(); }
