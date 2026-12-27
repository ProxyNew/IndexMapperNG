#pragma once

// The answers for other DLLs that ask through include/IndexMapperNGAPI.h
namespace API {
    void Fill();   // the game has read its list of plugins
    void Clear();  // it reads the list again: no answers until it has
    std::uint32_t Place(const RE::TESFile* plugin);  // as docs/API.md says. For use in here it also answers before other DLLs can ask
}
