// Test build only. Writes down what reads the empty entries that stand for shared indexes: each is in a page of its own that nobody may
// touch. A read then stops the program for a moment, is noted, and goes on. That shows every place of the game and of other DLLs that
// takes such an entry for a plugin while somebody plays, without knowing it before. On when Data\SKSE\Plugins\IndexMapperNG-watch.txt exists.
// It ends the game (C0000409) in the second load of a session: for launches with one load
#include "Verify.h"

#include <thread>

namespace Verify {
    namespace {
        constexpr std::size_t kPage = 0x1000;
        struct Reader {
            std::atomic<std::uint64_t> at = 0;  // the instruction
            std::atomic<std::uint32_t> count = 0;
            std::uint32_t offset = 0;                // in the entry, of the first read
            std::array<std::uint64_t, 8> callers{};  // of the first read
            std::atomic<bool> whole = false;         // the first read is written down
            std::uint32_t told = 0;
        };
        std::array<Reader, 0x2000> readers;
        std::atomic<std::uint8_t*> pages = nullptr;
        std::atomic<std::size_t> used = 0;
        constexpr std::size_t kMost = 0x100;
        thread_local std::uint8_t* open = nullptr;  // the page that this thread is reading

        std::string Place(std::uint64_t at) {
            HMODULE module = nullptr;
            wchar_t path[MAX_PATH]{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(at), &module);
            if (!module) return std::format("{:X}", at);
            GetModuleFileNameW(module, path, MAX_PATH);
            const auto name = std::filesystem::path(path).filename().u8string();
            return std::format("{}+{:X}", std::string(name.begin(), name.end()), at - reinterpret_cast<std::uint64_t>(module));
        }
        void Note(const CONTEXT& context, std::uint32_t offset) {
            for (std::size_t i = context.Rip * 0x9E3779B97F4A7C15 >> 51, tries = 0; tries < readers.size(); i = (i + 1) % readers.size(), ++tries) {
                Reader& one = readers[i];
                std::uint64_t none = 0;
                if (one.at.compare_exchange_strong(none, context.Rip)) {
                    one.offset = offset;
                    // What looks like an address in a DLL or the game, from the top of the stack: the callers are among them. Following
                    // the calls one by one ended the game in a second load
                    std::array<std::uint64_t, 64> stack{};
                    SIZE_T read = 0;
                    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(context.Rsp), stack.data(), sizeof stack, &read);
                    std::ranges::copy(stack | std::views::filter([](std::uint64_t value) { return value >> 40 == 0x7F; }) |
                                          std::views::take(one.callers.size()),
                        one.callers.begin());
                    one.whole = true;
                } else if (none != context.Rip) {
                    continue;
                }
                ++one.count;
                return;
            }
        }
        long __stdcall Read(EXCEPTION_POINTERS* pointers) {
            const EXCEPTION_RECORD& what = *pointers->ExceptionRecord;
            DWORD before = 0;
            if (what.ExceptionCode == EXCEPTION_SINGLE_STEP && open) {
                VirtualProtect(std::exchange(open, nullptr), kPage, PAGE_NOACCESS, &before);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            constexpr DWORD kThrown = 0xE06D7363, kThreadName = 0x406D1388, kText = 0x40010006, kWideText = 0x4001000A;
            static std::atomic<int> others = 0;
            const std::uint64_t to = what.NumberParameters > 1 ? what.ExceptionInformation[1] : 0;
            const std::uint64_t first = reinterpret_cast<std::uint64_t>(pages.load());
            const DWORD code = what.ExceptionCode;
            if (code != kThrown && code != kThreadName && code != kText && code != kWideText && to - first >= kMost * kPage && others++ < 40) {
                SKSE::log::info("watch: exception {:X} at {}, address {:X}, thread {}", code, Place(pointers->ContextRecord->Rip), to,
                    GetCurrentThreadId());
                spdlog::default_logger()->flush();
            }
            if (what.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !pages) return EXCEPTION_CONTINUE_SEARCH;
            const std::uint64_t at = what.ExceptionInformation[1] - reinterpret_cast<std::uint64_t>(pages.load());
            if (at >= kMost * kPage) return EXCEPTION_CONTINUE_SEARCH;
            Note(*pointers->ContextRecord, static_cast<std::uint32_t>(at % kPage));
            open = pages + at / kPage * kPage;
            VirtualProtect(open, kPage, PAGE_READWRITE, &before);
            pointers->ContextRecord->EFlags |= 0x100;  // one instruction, then the exception above
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        void Tell() {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                for (Reader& one : readers) {
                    const std::uint32_t count = one.count;
                    if (!one.whole || (one.told && count < one.told * 10)) continue;
                    std::string line;
                    for (const std::uint64_t caller : one.callers) line += caller ? " < " + Place(caller) : "";
                    SKSE::log::info("watch: {} reads +{:X}, {} times{}", Place(one.at), one.offset, count, line);
                    one.told = count;
                }
            }
        }
    }

    void* Room() {
        static const bool on = std::filesystem::exists("Data/SKSE/Plugins/IndexMapperNG-watch.txt");
        if (!on || used == kMost) return nullptr;
        if (!pages) {
            pages = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kMost * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            AddVectoredExceptionHandler(1, Read);
            std::thread(Tell).detach();
        }
        return pages + used++ * kPage;
    }
    void Watch() {
        if (!pages) return;
        DWORD before = 0;
        // With "memory" in the file nothing is noted: the entries are only in memory that no heap knows, so that freeing one ends the game
        static const bool notes = std::filesystem::file_size("Data/SKSE/Plugins/IndexMapperNG-watch.txt") == 0;
        if (notes) VirtualProtect(pages, used * kPage, PAGE_NOACCESS, &before);
    }
}
