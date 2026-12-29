// A DLL that asks the map itself. Verify.cpp uses it to test the API, and that its code is left alone. Not part of a release
#include "../include/IndexMapperNGAPI.h"

#define PROBE extern "C" __declspec(dllexport) __declspec(noinline)

extern "C" __declspec(dllexport) bool IndexMapperNG_Aware = true;
extern "C" __declspec(dllexport) const char* IndexMapperNG_OwnIndex = "Limit007.esp|NotThere.esp";
SKSEPluginInfo(.Version = {1, 0, 0}, .Name = "IndexMapperNGAware", .Author = "test", .SupportEmail = "N/A")
SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    return true;
}

PROBE std::uint32_t Probe_Local(const RE::TESForm* form) { return form->GetLocalFormID(); }
PROBE const IndexMapperNG::API* Probe_API() { return IndexMapperNG::Get(); }
