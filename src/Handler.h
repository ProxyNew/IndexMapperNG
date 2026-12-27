#pragma once

// What a handler gets: the C++ function that runs instead of an instruction of another DLL. Redirect.cpp says how that works. It has the
// handlers for the uses of an index that are known in general, ModPatches.cpp has those for single mods

#include "Dlls.h"

namespace Redirect {
    // The general purpose registers, numbered as in machine code
    enum Register : int { rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15 };

    // All registers and flags as the replaced instruction finds them. What a handler changes here is in the registers when the DLL's code
    // goes on. The new code pushes these, so the order is that of the stack
    struct Registers {
        std::uint64_t reg[16];  // by Register. rsp is not put back
        std::uint64_t flags;
        std::uint64_t next;      // the handler sets this: the address where the code goes on
        std::uint64_t stack[1];  // the DLL's own stack begins here: this is where rsp points in its code

        // A register's lower half, as eax is that of rax
        std::uint32_t Low(Register one) const { return static_cast<std::uint32_t>(reg[one]); }
        // A register that points to a plugin
        const RE::TESFile* File(Register one) const { return reinterpret_cast<const RE::TESFile*>(reg[one]); }
        // Memory: Memory<T>(rbp, 0x40) is [rbp+40h]. For rsp there is Stack
        template <class T>
        T& Memory(Register one, std::ptrdiff_t offset = 0) const {
            return *reinterpret_cast<T*>(reg[one] + offset);
        }
        // Stack<T>(0x40) is [rsp+40h]
        template <class T>
        T& Stack(std::ptrdiff_t offset) {
            return *reinterpret_cast<T*>(reinterpret_cast<std::uint8_t*>(stack) + offset);
        }
        void Point(Register one, const void* to) { reg[one] = reinterpret_cast<std::uint64_t>(to); }
    };

    // One replaced place, with what its handler needs
    struct Hook {
        Dlls::Site site;               // what the instruction does, as Dlls.cpp found it, or what a row in ModPatches.cpp says
        std::uint8_t* base = nullptr;  // of the DLL
        // Where the code goes on: the instructions that were moved out of the way for the jump, or what is behind them in the DLL
        std::uint64_t after = 0;
        std::uint64_t ret = 0;     // PluginByIndex: the address of a ret instruction, to go on behind the call without making it
        std::uint64_t target = 0;  // PluginByIndex, PassLists: the function that the DLL calls there
        // RaceMenu only: its files have a light plugin's slot in front of the number
        bool cuts = false;
        // A place in the new code. The address in it is reached by a jump and not by a return, which is faster: see WriteHandlerCall
        std::uint64_t* direct = nullptr;
        // SKSE searches for an item by a check sum of its number and its name. nameRegister has the name there, sumRegister the sum.
        // FF: this is no such place
        std::uint8_t nameRegister = 0xFF;
        std::uint8_t sumRegister = r10;
        // PluginByIndex: the place is reached by a call and not by a jump, so that the address to return to is on the stack
        bool called = false;
        // The site in the module's list, by which PerCall tells places apart. Two uses at one instruction have two keys
        const void* key = nullptr;
        const void* Key() const { return key; }

        // An address in the DLL, by its distance from this place
        std::uint64_t At(std::int32_t distance) const { return reinterpret_cast<std::uint64_t>(base + site.at) + distance; }
    };

    using Handler = void(Registers*, const Hook*);
}
