#pragma once

#define WIN32_LEAN_AND_MEAN

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

using namespace std::literals;

// Lines in the log that only the tests need. The released one has only what a player or a mod author can use
#ifdef INDEXMAPPER_VERIFY
#define DETAIL(...) SKSE::log::info(__VA_ARGS__)
#else
#define DETAIL(...) static_cast<void>(0)
#endif
