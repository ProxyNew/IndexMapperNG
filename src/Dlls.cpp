// Finds out how a DLL uses plugin indexes, by reading its machine code. Nothing is changed here: Redirect.cpp does that with the result.
//
// Why: a DLL that was built with CommonLib or SKSE has the index in its own code, inlined in many forms. It reads the byte at 478h of a
// plugin's TESFile, shifts it, compares it with formID >> 24, or takes a plugin from the list in TESDataHandler. With plugins that share an
// index each of these places can take one plugin for another.
//
// In: the DLL as it is in memory, and its name. Out: a Site for each place that uses an index, with what is needed to replace it.
// Use in Dlls.h lists the kinds. Each of them is a question whose answer is known by record, so that new code can give it.
//
// How, from the bottom up:
// 1. Image reads the DLL's tables: sections, functions, imports, and who calls whom. Decode gives a function's instructions.
// 2. Flow follows values through one function: which register or place on the stack has a plugin's index, a FormID, the first byte of
//    one, a list of plugins and so on before each instruction. Where two ways meet, what differs becomes a new value (Merge).
// 3. Examination looks at one function with it. First it notes every read of an index. Then it goes through all instructions and notes
//    what is done with those indexes and with FormIDs. At the end it decides what kind of use each read is.
// 4. Search chooses the functions to examine: those that have 478h, the offset of a list of plugins, or a mask for FormIDs anywhere in
//    their code. Then it looks at what goes from one function to another: functions that return an index, that find a plugin by an index
//    or by a place in the list, and their callers.
// 5. Analyse is the way in. Overlap finds changes that are in each other's way.
//
// A use of an index that fits no kind is a site too, Use::kUnknown, with a text that says what is there. The game then stops with a message
// when plugins share an index. Exceptions are functions that nothing in the DLL uses, functions that somebody has read (Reviewed, at the
// end of this file, knows them by a check sum of their code) and some of SKSE's own, whose source is known. Code that treats a value like a
// FormID is only looked at when it is known to be one: most of what is shifted by 18h or cut to 24 bits is something else.

#include "Dlls.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <unordered_map>

namespace Dlls {
    namespace {
        // In the game's TESFile: the plugin's index, one byte. The light slot follows at +2, two bytes
        constexpr std::int64_t kIndexOffset = 0x478;
        constexpr std::int64_t kMastersOffset = 0x468;  // in the game's TESFile: the list of its masters
        // Where TESDataHandler ("the game's data") has the list of full plugins, their count, the list of light plugins and
        // their count. Skyrim VR has no light plugins, and its list of full ones is an array inside TESDataHandler. The other
        // games have a pointer to it there.
        constexpr std::int64_t kNowhere = 1LL << 40;
        enum List : std::size_t { kFullList, kFullCount, kLightList, kLightCount };
        std::array<std::int64_t, 4> ListOffsets() {
            return vr ? std::array{std::int64_t{0xD78}, std::int64_t{0xD70}, kNowhere, kNowhere}
                      : std::array<std::int64_t, 4>{0xD70, 0xD80, 0xD88, 0xD98};
        }
        // The same four in the object that SkyrimVRESL hands out
        constexpr std::array<std::int64_t, 4> kVRESLOffsets{0, 0x10, 0x18, 0x28};
        constexpr std::uint32_t kVRESLMessage = 0xEACB2BEF;  // the SKSE message that asks SkyrimVRESL for its interface

        // What is known of the value in a register or on the stack. Two values are the same when kind and id are the same. What id means is
        // said at each kind. "Read at id" is the address of the instruction that read it.
        struct Value {
            enum Kind : std::uint8_t {
                kNone,           // nothing is known
                kOpaque,         // some value. id says where it is from: see Fresh, FormIDOf, Merge, kForm and kInner
                kStack,          // an address on the stack: the stack pointer at the function's start + id
                kFirstByte,      // the first byte of a FormID, formID >> 24. The FormID is the kOpaque id
                kFirstByteHigh,  // the same, still in its place: formID & FF000000h
                kLowPart,        // the rest of the FormID id: formID & FFFFFFh or FFFh
                kIndex,          // the index of a plugin, read at id
                kIndexHigh,      // index << 18h, where a FormID has it
                kIndexSort,      // index << 10h, with or without the slot: to compare which plugin is loaded first
                kIndexMid,       // index << 0Ch, with or without the slot: another << 0Ch makes it kIndexHigh
                kIndexPlus,      // the index with a constant added or taken away
                kSlot,           // the light slot of a plugin
                kSlotHigh,       // slot << 0Ch, where a light plugin's FormID has it
                kOrder,          // index and slot added, to compare plugins
                kFiles,          // the game's list of full plugins, read at id
                kMasters,        // a plugin's list of masters. The first byte of a FormID in the plugin file is a place in it
                kFilesAddress,   // where in the game's data the pointer to its list is, made at id
                kFormIDAddress,  // the address of the FormID in the form id: form + 14h
                kIndexAddress,   // the address of a plugin's index, made at id
                kSlotAddress,    // the address of a plugin's slot, made at id
                kOneOfSeveral,   // the index of one of several plugins, and it is not known which. One of them was read at id
                kConstant,       // the constant id
                // Skyrim VR only, from here on. The order matters: IsOfVRESL takes all behind kOwnAddress for something of SkyrimVRESL's
                kOwnAddress,         // the address id in the DLL itself
                kExportName,         // the address of the name of SkyrimVRESL's function
                kListsFunction,      // the function that returns SkyrimVRESL's lists
                kInterfaceFunction,  // the function that returns its interface
                kInterface,          // that interface
                kInterfaceTable,     // the interface's table of virtual functions
                kVRESLLists          // the lists themselves
            } kind = kNone;
            std::int64_t id = 0;
            bool operator==(const Value&) const = default;
        };
        // What is known at one point of a function
        struct State {
            std::array<Value, 16> regs{};  // by the registers' numbers: rax 0, rcx 1, rdx 2, rbx 3, rsp 4, rbp 5, rsi 6, rdi 7, r8 to r15
            std::map<std::int64_t, Value> stack{};  // by the distance from the stack pointer at the function's start
            bool operator==(const State&) const = default;
        };

        // One instruction
        struct Code {
            std::uint32_t at;  // from the start of the image
            ZydisDecodedInstruction in;
            std::array<ZydisDecodedOperand, 4> op;
            bool splitRead = false;   // it reads a number of which the highest byte is also read alone, or is the read of that byte
            bool stackCheck = false;  // it calls the compiler's check of the stack (__security_check_cookie), which leaves rax as it is
            bool wideIndex = false;   // it reads four bytes, of which only the first is used: Clang reads a plugin's index this way
        };

        // The registers' numbers in machine code
        enum Register { kRax, kRcx, kRdx, kRbx, kRsp, kRbp, kRsi, kRdi, kR8, kR9 };
        // The registers with the first four arguments of a call
        constexpr std::array<int, 4> kArguments{kRcx, kRdx, kR8, kR9};
        // Whether a call may leave another value in a register: rax, rcx, rdx and r8 to r11. The function called has to keep the others
        bool IsVolatile(int reg) { return reg <= kRdx || (reg >= kR8 && reg <= 11); }

        // The number of a register, also for a part of it such as al or eax. -1: no such register
        int RegisterNumber(ZydisRegister reg) {
            if (reg == ZYDIS_REGISTER_NONE || reg == ZYDIS_REGISTER_RIP) return -1;
            const ZydisRegister whole = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
            return whole >= ZYDIS_REGISTER_RAX && whole <= ZYDIS_REGISTER_R15 ? whole - ZYDIS_REGISTER_RAX : -1;
        }
        int RegisterNumber(const ZydisDecodedOperand& op) { return RegisterNumber(op.reg.value); }
        std::uint8_t RegisterOf(const ZydisDecodedOperand& op) { return static_cast<std::uint8_t>(RegisterNumber(op)); }
        bool IsHighByte(ZydisRegister reg) { return reg >= ZYDIS_REGISTER_AH && reg <= ZYDIS_REGISTER_BH; }
        Place InRegister(int reg) { return {Place::kRegister, static_cast<std::uint8_t>(reg)}; }

        bool IsRegister(const ZydisDecodedOperand& op) { return op.type == ZYDIS_OPERAND_TYPE_REGISTER; }
        bool IsRegister(const ZydisDecodedOperand& op, int reg) { return IsRegister(op) && RegisterNumber(op) == reg; }
        bool IsConstant(const ZydisDecodedOperand& op) { return op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE; }
        bool IsConstant(const ZydisDecodedOperand& op, std::uint64_t value) { return IsConstant(op) && op.imm.value.u == value; }
        bool IsMemory(const ZydisDecodedOperand& op) { return op.type == ZYDIS_OPERAND_TYPE_MEMORY; }
        // Whether the operand is in memory, at an address that is made with a register
        bool IsAddressWith(const ZydisDecodedOperand& op, int reg) {
            return IsMemory(op) && (RegisterNumber(op.mem.base) == reg || RegisterNumber(op.mem.index) == reg);
        }
        bool Mentions(const ZydisDecodedOperand& op, int reg) { return IsRegister(op, reg) || IsAddressWith(op, reg); }
        bool Reads(const ZydisDecodedOperand& op) { return op.actions & ZYDIS_OPERAND_ACTION_MASK_READ; }
        // Writes: also when it only may, as cmov does
        bool Writes(const ZydisDecodedOperand& op) { return op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE; }
        bool AlwaysWrites(const ZydisDecodedOperand& op) { return op.actions & ZYDIS_OPERAND_ACTION_WRITE; }

        // The operands that the instruction shows, and with those that it has without showing them, such as the flags
        auto VisibleOperands(const Code& code) { return code.op | std::views::take(code.in.operand_count_visible); }
        auto Operands(const Code& code) { return code.op | std::views::take(code.in.operand_count); }
        bool Mentions(const Code& code, int reg) {
            return std::ranges::any_of(Operands(code), [&](const auto& op) { return Mentions(op, reg); });
        }

        bool IsCall(const Code& code) { return code.in.meta.category == ZYDIS_CATEGORY_CALL; }
        bool IsReturn(const Code& code) { return code.in.meta.category == ZYDIS_CATEGORY_RET; }
        bool IsJump(const Code& code) { return code.in.meta.category == ZYDIS_CATEGORY_UNCOND_BR; }
        bool IsBranch(const Code& code) { return code.in.meta.category == ZYDIS_CATEGORY_COND_BR; }  // a jump with a condition
        bool MayJump(const Code& code) { return IsBranch(code) || IsJump(code); }
        // Whether the first two operands are the same register, as in xor eax, eax
        bool IsSameTwice(const Code& code) { return IsRegister(code.op[1]) && code.op[0].reg.value == code.op[1].reg.value; }
        // Whether a register becomes 0
        bool IsClear(const Code& code) { return code.in.mnemonic == ZYDIS_MNEMONIC_XOR && IsSameTwice(code); }
        bool IsShiftLeft(const Code& code, std::uint64_t by) {
            return code.in.mnemonic == ZYDIS_MNEMONIC_SHL && IsConstant(code.op[1], by);
        }
        // The DLL as a whole: its sections, functions, imports and calls
        class Image {
        public:
            explicit Image(std::span<const std::uint8_t> data) : data_(data) {
                ZydisDecoderInit(&decoder_, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
                ZydisFormatterInit(&formatter_, ZYDIS_FORMATTER_STYLE_INTEL);
                if (data.size() < 0x1000) return;
                const std::uint32_t pe = Get<std::uint32_t>(0x3C);
                if (pe > data.size() - 0x200 || Get<std::uint32_t>(pe) != 0x4550) return;
                const std::uint32_t sections = Get<std::uint16_t>(pe + 6), first = pe + 24 + Get<std::uint16_t>(pe + 20);
                for (std::uint32_t i = 0; i < sections; ++i) {
                    const std::uint32_t head = first + 40 * i;
                    const std::uint32_t start = Get<std::uint32_t>(head + 12), size = Get<std::uint32_t>(head + 8);
                    if (Get<std::uint32_t>(head + 36) & 0x40000000 && start < data.size())
                        readable_.push_back(data.subspan(
                            start, std::min<std::size_t>(size, data.size() - start)));  // Clang leaves a section that is not to be read
                    if (Get<std::uint32_t>(head + 36) & 0x20000000 && start < data.size())
                        code_.emplace_back(start,
                                           static_cast<std::uint32_t>(std::min<std::size_t>(start + std::size_t{size}, data.size())));
                }
                const std::uint32_t table = Get<std::uint32_t>(pe + 24 + 112 + 24), size = Get<std::uint32_t>(pe + 24 + 112 + 28);
                for (std::uint32_t at = table; table && at + 12 <= table + size && at + 12 <= data.size(); at += 12) {
                    Part part{Get<std::uint32_t>(at), Get<std::uint32_t>(at + 4), 0};
                    if (!part.start || part.end > data.size() || part.start >= part.end) continue;
                    part.root = part.start;
                    std::uint32_t unwind = Get<std::uint32_t>(at + 8);
                    for (int depth = 0; depth < 32 && unwind + std::size_t{4} < data.size() && data_[unwind] >> 3 & 4;
                         ++depth) {  // chained: this is a part of another function
                        const std::uint32_t chain = unwind + 4 + (data_[unwind + 2] + 1U & ~1U) * 2;
                        if (chain + 12 > data.size()) break;
                        part.root = Get<std::uint32_t>(chain);
                        unwind = Get<std::uint32_t>(chain + 8);
                    }
                    parts_.push_back(part);
                }
                // The import table: 20 bytes for each DLL, with the lists of its names (+0) and addresses (+16)
                for (std::uint32_t at = Get<std::uint32_t>(pe + 24 + 112 + 8);
                     at && at + 20 <= data.size() && Get<std::uint32_t>(at) && Get<std::uint32_t>(at + 16); at += 20)
                    for (std::uint32_t name = Get<std::uint32_t>(at), to = Get<std::uint32_t>(at + 16);
                         const auto entry = Get<std::uint64_t>(name); name += 8, to += 8)
                        if (!(entry >> 63))
                            if (const std::string text = String(static_cast<std::uint32_t>(entry) + 2);
                                text == "_invalid_parameter_noinfo_noreturn" || text == "_invoke_watson" || text == "abort" ||
                                text == "terminate")
                                endings_.insert(to);
                std::ranges::sort(parts_, {}, &Part::start);
                for (std::size_t i = 0; i < parts_.size(); ++i) byRoot_.emplace(parts_[i].root, i);
            }

            const auto& ReadableSections() const { return readable_; }

            template <class T>
            T Get(std::size_t at) const {
                T value{};
                if (at + sizeof(T) <= data_.size()) std::memcpy(&value, data_.data() + at, sizeof(T));
                return value;
            }
            const std::vector<std::pair<std::uint32_t, std::uint32_t>>& Sections() const { return code_; }

            // The first address of the function that has this address. This is what "root" means everywhere here. Functions
            // that do not touch the stack are not in the DLL's exception table (.pdata). They start behind the last function
            // that is in it, or behind padding.
            std::uint32_t FunctionStart(std::uint32_t at) const {
                const auto after = std::ranges::upper_bound(parts_, at, {}, &Part::start);
                const Part* before = after == parts_.begin() ? nullptr : &*std::prev(after);
                if (before && at < before->end) return before->root;
                std::uint32_t start = before ? before->end : 0;
                for (const auto& [from, to] : code_)
                    if (at >= from && at < to) start = std::max(start, from);
                for (std::uint32_t i = at; i-- > start;)
                    if (data_[i] == 0xCC && ((i + 1) % 16 == 0 ||
                                             // Any other CCh is a part of an instruction
                                             (i && (data_[i - 1] == 0xCC || data_[i - 1] == 0xC3)))) {
                        start = i + 1;
                        break;
                    }
                // A function that ends on a multiple of 16 has no padding before the next
                for (std::uint32_t end = SmallFunctionEnd(start); end <= at; end = SmallFunctionEnd(start)) start = end;
                return start;
            }
            // Where a function that is not in the exception table ends: at a return, or a jump to another function, that
            // no jump before it leads past
            std::uint32_t SmallFunctionEnd(std::uint32_t start) const {
                const auto next = std::ranges::upper_bound(parts_, start, {}, &Part::start);
                std::uint32_t end = next != parts_.end() ? next->start : static_cast<std::uint32_t>(data_.size());
                for (const auto& [from, to] : code_)
                    if (start >= from && start < to) end = std::min(end, to);
                for (std::uint32_t at = start, last = start; at < end;) {
                    ZydisDecodedInstruction in;
                    if (!ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&decoder_, nullptr, data_.data() + at, end - at, &in))) {
                        ++at;
                        continue;
                    }
                    at += in.length;
                    const bool jumps = in.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
                    if ((jumps || in.meta.category == ZYDIS_CATEGORY_COND_BR) && in.raw.imm[0].is_relative) {
                        const std::int64_t by = in.raw.imm[0].value.s;
                        // A long jump (5 bytes) over so little is to another function: within a function the compiler takes the short form
                        if (by > 0 && by < end - at && !(jumps && in.length == 5 && by < 0x80))
                            last = std::max(last, at + static_cast<std::uint32_t>(by));
                    } else if (jumps && in.raw.modrm.mod == 3) {
                        last = end;  // a switch, whose cases can be anywhere behind it
                    }
                    if (in.mnemonic == ZYDIS_MNEMONIC_INT3 || ((jumps || in.meta.category == ZYDIS_CATEGORY_RET) && at > last)) return at;
                }
                return end;
            }

            // Whether an instruction calls one of the runtime library's functions that end the program, which the import table names
            bool EndsProgram(const Code& code) const {
                if (code.in.mnemonic != ZYDIS_MNEMONIC_CALL || !IsMemory(code.op[0]) || code.op[0].mem.base != ZYDIS_REGISTER_RIP)
                    return false;
                return endings_.contains(static_cast<std::uint32_t>(code.at + code.in.length + code.op[0].mem.disp.value));
            }

            // The instructions of a function, sorted by address. It can have several parts
            std::vector<Code> Decode(std::uint32_t root) const {
                std::vector<Code> all;
                const auto [from, to] = byRoot_.equal_range(root);
                std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
                for (auto at = from; at != to; ++at) ranges.emplace_back(parts_[at->second].start, parts_[at->second].end);
                if (ranges.empty()) {
                    const std::uint32_t end = SmallFunctionEnd(root);
                    ranges.emplace_back(
                        // The first byte of padding counts: the check sums in Reviewed were made with it
                        root, end + (Get<std::uint8_t>(end) == 0xCC));
                }
                std::ranges::sort(ranges);
                for (const auto& [start, end] : ranges)
                    for (std::uint32_t at = start; at < end;) {
                        Code code{at, {}, {}};
                        std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> op;
                        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder_, data_.data() + at, end - at, &code.in, op.data()))) {
                            ++at;  // not code: a table between the instructions
                            continue;
                        }
                        std::copy_n(op.begin(), code.op.size(), code.op.begin());
                        // The program ends here (ud2, int 29h or such a function): what follows is not run after it, as after a return
                        if (code.in.mnemonic == ZYDIS_MNEMONIC_UD2 ||
                            (code.in.mnemonic == ZYDIS_MNEMONIC_INT && op[0].imm.value.u == 0x29) || EndsProgram(code))
                            code.in.meta.category = ZYDIS_CATEGORY_RET;
                        at += code.in.length;
                        all.push_back(code);
                    }
                return all;
            }

            std::string String(std::uint32_t at) const {
                std::string text;
                while (at < data_.size() && data_[at] >= 0x20 && data_[at] < 0x7F && text.size() < 260)
                    text += static_cast<char>(data_[at++]);
                return text;
            }
            std::string Text(const Code& code) const {
                char text[0x80]{};
                ZydisFormatterFormatInstruction(&formatter_, &code.in, code.op.data(), code.in.operand_count_visible, text, sizeof(text),
                                                code.at, nullptr);
                return text;
            }

            // Adds every function that has these four bytes anywhere in its code: as an offset or as a constant
            void FunctionsWithNumber(std::uint32_t disp, std::set<std::uint32_t>& out) const {
                for (const auto& [from, to] : code_)
                    for (std::uint32_t at = from; at + 4 <= to;) {
                        const auto* found = static_cast<const std::uint8_t*>(std::memchr(data_.data() + at, disp & 0xFF, to - at));
                        if (!found) break;
                        at = static_cast<std::uint32_t>(found - data_.data());
                        if (Get<std::uint32_t>(at) == disp) out.insert(FunctionStart(at));
                        ++at;
                    }
            }

            // Adds every function that has a shr of a register by 18h, or reads a byte 17h behind something: that may
            // be the first byte of a FormID
            void FunctionsWithFirstByte(std::set<std::uint32_t>& out) const {
                for (const auto& [from, to] : code_)
                    for (std::uint32_t at = from; at + 3 <= to; ++at)
                        if ((data_[at] == 0xC1 && (data_[at + 1] & 0xF8) == 0xE8 && data_[at + 2] == 0x18) ||
                            (at + 4 <= to && data_[at] == 0x0F && data_[at + 1] == 0xB6 && (data_[at + 2] & 0xC0) == 0x40 &&
                             data_[at + 3] == 0x17))
                            out.insert(FunctionStart(at));
            }

            // The functions that call or jump to one of these, directly or through a lone jump, each with those that it calls. LeadsTo
            // answers for the same targets afterwards
            std::map<std::uint32_t, std::set<std::uint32_t>> Callers(
                const std::set<std::uint32_t>& targets) const {  // by root: jump addresses that count as the target
                std::map<std::uint32_t, std::set<std::uint32_t>> out;
                std::map<std::uint32_t, std::uint32_t> entries;  // address called -> the target it leads to
                for (const std::uint32_t target : targets) entries[target] = target;
                const auto scan = [&](auto each) {
                    for (const auto& [from, to] : code_)
                        for (std::uint32_t at = from; at + 5 <= to; ++at)
                            if ((data_[at] & 0xFE) == 0xE8) {
                                if (const auto found = entries.find(at + 5 + Get<std::uint32_t>(at + 1)); found != entries.end())
                                    each(at, found->second);
                            } else if (data_[at] == 0x0F && (data_[at + 1] & 0xF0) == 0x80 && at + 6 <= to)
                                if (const auto found = entries.find(at + 6 + Get<std::uint32_t>(at + 2)); found != entries.end())
                                    each(at, found->second);
                };
                std::map<std::uint32_t, std::uint32_t> more;
                scan([&](std::uint32_t at, std::uint32_t target) {
                    if (data_[at] == 0xE9 && !InPart(at) && IsLoneJump(at)) more[at] = target;
                });
                entries.insert(more.begin(), more.end());
                leadsTo_ = entries;
                scan([&](std::uint32_t at, std::uint32_t target) {
                    if (!more.contains(at)) out[FunctionStart(at)].insert(target);
                });
                return out;
            }
            // Whether a jump that is in no function of the exception table stands alone, so that calling it is calling its target: it is a
            // whole function, or one of a table of jumps. Any other is the end of a small function, which is a caller itself.
            bool IsLoneJump(std::uint32_t at) const {
                const auto jump = [&](int step) { return at + 5 * step < data_.size() && data_[at + 5 * step] == 0xE9; };
                return FunctionStart(at) == at || (jump(-1) && (jump(-2) || jump(1))) || (jump(1) && jump(2));
            }
            std::optional<std::uint32_t> LeadsTo(std::uint32_t called) const {
                const auto found = leadsTo_.find(called);
                return found == leadsTo_.end() ? std::nullopt : std::optional(found->second);
            }

            // Whether anything calls a function, exports it or has its address. Libraries leave functions in a DLL that nothing uses
            bool IsUsed(std::uint32_t root, int depth = 0) const {
                auto before = leadsTo_;  // LeadsTo has to go on answering for the last search that the user of this class made
                const auto callers = Callers({root});
                leadsTo_ = std::move(before);
                for (const auto& [caller, called] : callers)
                    if (caller != root && (depth == 4 || IsUsed(caller, depth + 1))) return true;
                return IsExportedOrTaken(root) || IsCatchBlock(root);
            }
            // Whether a function is a catch block. Only the tables for exceptions name it, by its 32-bit address. It begins with
            // mov [rsp + 10h], rdx, and makes rbp of rdx
            bool IsCatchBlock(std::uint32_t root) const {
                bool frame = false;
                std::uint32_t at = root;
                for (int i = 0; i < 24 && at + std::size_t{16} < data_.size(); ++i) {
                    ZydisDecodedInstruction in;
                    std::array<ZydisDecodedOperand, ZYDIS_MAX_OPERAND_COUNT> op;
                    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder_, data_.data() + at, 16, &in, op.data()))) return false;
                    if (!i && Get<std::uint32_t>(at) != 0x24548948) return false;
                    if (in.operand_count > 1 && IsRegister(op[0], kRbp) && Writes(op[0]) && in.mnemonic != ZYDIS_MNEMONIC_PUSH)
                        frame = (IsMemory(op[1]) ? RegisterNumber(op[1].mem.base) : IsRegister(op[1]) ? RegisterNumber(op[1]) : -1) == kRdx;
                    if (frame) return true;
                    at += in.length;
                }
                return false;
            }
            // Whether a function is exported or its address is somewhere: then it may be called from code that is not known here
            bool IsExportedOrTaken(std::uint32_t root) const {
                auto before = leadsTo_;
                Callers({root});
                const auto entries = std::exchange(leadsTo_, std::move(before));  // the function and the lone jumps to it
                const std::uint32_t pe = Get<std::uint32_t>(0x3C), exports = Get<std::uint32_t>(pe + 24 + 112);
                for (const auto& [entry, to] : entries) {
                    for (const std::uint64_t base :
                         {Get<std::uint64_t>(pe + 24 + 24), static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data_.data()))}) {
                        const std::uint64_t whole = base + entry;
                        std::array<std::uint8_t, 8> bytes;
                        std::memcpy(bytes.data(), &whole, bytes.size());
                        if (std::ranges::any_of(readable_, [&](const auto part) { return !std::ranges::search(part, bytes).empty(); }))
                            return true;
                    }
                    for (std::uint32_t i = 0; exports && i < std::min(Get<std::uint32_t>(exports + 20), 0x10000U); ++i)
                        if (Get<std::uint32_t>(Get<std::uint32_t>(exports + 28) + 4 * i) == entry) return true;
                }
                for (const auto& [from, to] : code_)  // lea reg, [rip + ...]. Calls and jumps are seen to by Callers
                    for (std::uint32_t at = from + 2; at + 4 <= to; ++at)
                        if (data_[at - 2] == 0x8D && (data_[at - 1] & 0xC7) == 5 && entries.contains(at + 4 + Get<std::uint32_t>(at)))
                            return true;
                return false;
            }

            // Whether all a function does is to give the address of something of the DLL's own: lea rax, [rip + ...]; ret
            bool GivesOwnAddress(std::uint32_t function) const {
                return function + 8 <= data_.size() && data_[function] == 0x48 && data_[function + 1] == 0x8D &&
                       data_[function + 2] == 0x05 && data_[function + 7] == 0xC3;
            }

            // Whether it is the compiler's check of the stack: cmp rcx, [rip + ...]; jne; rol rcx, 10h; test cx, FFFFh ...
            bool IsStackCheck(std::uint32_t function) const {
                if (function + 24 <= data_.size() && data_[function] == 0xE9) function += 5 + Get<std::int32_t>(function + 1);
                constexpr std::array<std::uint8_t, 3> start{0x48, 0x3B, 0x0D};
                constexpr std::array<std::uint8_t, 7> turns{0x48, 0xC1, 0xC1, 0x10, 0x66, 0xF7, 0xC1};
                return function + 24 <= data_.size() && std::ranges::equal(data_.subspan(function, 3), start) &&
                       !std::ranges::search(data_.subspan(function + 7, 13), turns).empty();
            }

            // Whether a function uses what its caller has in a register, also when jumps lead to it. When that cannot be seen, it does
            bool TakesArgument(std::uint32_t function, int reg) const;

            // Skyrim VR: which addresses of the DLL have something of SkyrimVRESL's: a variable that keeps it,
            // or a function that returns it
            std::map<std::uint32_t, Value::Kind> vresl;
            Value VRESLAt(std::uint32_t at) const {
                const auto found = vresl.find(at);
                return found == vresl.end() ? Value{} : Value{found->second};
            }
            // Whether a function only returns its argument: mov rax, rcx; ret. Builds without optimization have such ones
            bool GivesBackArgument(std::uint32_t function) const {
                while (Get<std::uint8_t>(function) == 0xE9) function += 5 + Get<std::uint32_t>(function + 1);
                return Get<std::uint32_t>(function) == 0xC3C18B48;
            }
            // Adds the functions with an instruction that ends with the address of one of these (relative to rip)
            void FunctionsWithAddress(const std::map<std::uint32_t, Value::Kind>& places, std::set<std::uint32_t>& out) const {
                if (places.empty()) return;
                const std::uint32_t first = places.begin()->first, last = places.rbegin()->first;
                for (const auto& [from, to] : code_)
                    for (std::uint32_t at = from; at + 4 <= to; ++at)
                        if (const std::uint32_t place = at + 4 + Get<std::uint32_t>(at);
                            place - first <= last - first && places.contains(place))
                            out.insert(FunctionStart(at));
            }

        private:
            struct Part {
                std::uint32_t start, end, root;
            };
            bool InPart(std::uint32_t at) const {
                const auto after = std::ranges::upper_bound(parts_, at, {}, &Part::start);
                return after != parts_.begin() && at < std::prev(after)->end;
            }
            std::span<const std::uint8_t> data_;
            std::vector<std::span<const std::uint8_t>> readable_;  // the sections that may be read
            ZydisDecoder decoder_;
            ZydisFormatter formatter_;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> code_;
            std::vector<Part> parts_;
            std::multimap<std::uint32_t, std::size_t> byRoot_;
            mutable std::map<std::uint32_t, std::uint32_t> leadsTo_;
            std::set<std::uint32_t> endings_;  // where the import table has the addresses of functions that end the program
        };

        // Follows values through one function: what is known of each register and place on the stack before each instruction
        // (StateBefore), and the questions about the code that build on it. An instruction is meant by its place in
        // Instructions(), mostly named i, k or at.
        class Flow {
        public:
            Flow(const Image& image, std::uint32_t root) : code_(image.Decode(root)), image_(&image) {
                for (std::size_t i = 0; i < code_.size(); ++i) at_[code_[i].at] = i;
                for (Code& code : code_)
                    if (const std::uint32_t to = IsCall(code) ? DirectTarget(code) : 0) code.stackCheck = image.IsStackCheck(to);
                states_.resize(code_.size());
                if (code_.empty()) return;
                MarkSplitReads();
                MarkWideIndexes();
                FindSwitchCases();
                FollowAllWays(root);
                NoteTakenAddresses();
                IgnoreOtherVersionsJumps();
            }

            const std::vector<Code>& Instructions() const { return code_; }
            // A check sum of the function that stays the same when a DLL is built again and only addresses differ. It has the
            // instructions, registers, constants and offsets into structures, but not where anything of the DLL itself is.
            // Reviewed knows functions by it.
            std::uint32_t CheckSum() const {
                std::uint32_t sum = 0x811C9DC5;
                const auto add = [&](std::uint32_t part) { sum = (sum ^ part) * 0x01000193; };
                // The tables of a switch are behind the code, and instructions have their addresses
                const auto isTable = [&](const ZydisDecodedOperand& op) {
                    return IsMemory(op) && op.mem.index != ZYDIS_REGISTER_NONE && op.mem.disp.value > code_.front().at &&
                           op.mem.disp.value < code_.front().at + 0x100000;
                };
                std::int64_t end = code_.empty() ? 0 : code_.back().at + 1;
                for (const Code& code : code_)
                    for (const auto& op : VisibleOperands(code))
                        if (isTable(op) && op.mem.disp.value > code.at) end = std::min(end, op.mem.disp.value);
                for (const Code& code : code_) {
                    if (code.at >= end) continue;
                    add(code.in.mnemonic);
                    add(code.in.length);
                    for (const auto& op : VisibleOperands(code))
                        if (IsRegister(op))
                            add(op.reg.value);
                        else if (IsConstant(op) && !op.imm.is_relative && op.size < 64)
                            add(static_cast<std::uint32_t>(op.imm.value.u));
                        else if (IsMemory(op) && op.mem.base != ZYDIS_REGISTER_RIP) {
                            add(op.mem.base);
                            add(op.mem.index);
                            if (!isTable(op)) add(static_cast<std::uint32_t>(op.mem.disp.value));
                        }
                }
                return sum;
            }
            // What is known before an instruction runs, null when nothing leads there. The result is valid until the next call. Quick when
            // asked for one instruction after the other
            const State* StateBefore(std::size_t i) const {
                std::size_t from = i;
                while (!states_[from] && from && from != last_ && code_[from].at == code_[from - 1].at + code_[from - 1].in.length) --from;
                if (states_[from])
                    state_ = *states_[from];
                else if (from != last_)
                    return nullptr;
                for (; from < i; ++from) {
                    if (IsJump(code_[from]) || IsReturn(code_[from])) {
                        last_ = code_.size();
                        return nullptr;
                    }
                    Execute(code_[from], state_);
                }
                last_ = i;
                return &state_;
            }

            // Whether the function does anything with what its caller has in a register
            bool TakesArgument(int reg) const {
                for (std::size_t i = 0; i < code_.size(); ++i) {
                    const State* state = StateBefore(i);
                    if (!state) continue;
                    const Code& code = code_[i];
                    if ((code.in.mnemonic == ZYDIS_MNEMONIC_XOR && code.op[0].reg.value == code.op[1].reg.value) ||
                        code.in.mnemonic == ZYDIS_MNEMONIC_PUSH)
                        continue;
                    for (std::size_t k = 0; k < std::min<std::size_t>(code.in.operand_count, code.op.size()); ++k) {
                        const auto& op = code.op[k];
                        const auto same = [&](ZydisRegister which) {
                            return RegisterNumber(which) >= 0 && state->regs[RegisterNumber(which)] == Value{Value::kOpaque, reg};
                        };
                        if (IsRegister(op) && Reads(op) && same(op.reg.value)) return true;
                        if (IsMemory(op) && (same(op.mem.base) || same(op.mem.index))) return true;
                    }
                    if (IsCall(code) && state->regs[reg] == Value{Value::kOpaque, reg}) return true;  // the function called may take it
                    if (IsJump(code) && !at_.contains(DirectTarget(code)) && state->regs[reg] == Value{Value::kOpaque, reg}) return true;
                }
                return false;
            }

            // The instructions of this function that a jump can go to: several for a switch, none when it leaves the function
            std::vector<std::size_t> JumpsTo(const Code& code) const {
                if (const auto to = at_.find(DirectTarget(code)); to != at_.end()) return {to->second};
                std::vector<std::size_t> ways;
                if (const auto cases = cases_.find(code.at); cases != cases_.end())
                    for (const std::uint32_t to : cases->second) ways.push_back(at_.at(to));
                return ways;
            }
            // Whether there is an instruction right behind another
            bool HasNext(std::size_t i) const { return i + 1 < code_.size() && code_[i + 1].at == code_[i].at + code_[i].in.length; }
            // Adds all instructions that can run right after another
            void AddNext(std::size_t i, std::vector<std::size_t>& todo) const {
                if (MayJump(code_[i])) todo.append_range(JumpsTo(code_[i]));
                if (!IsJump(code_[i]) && !IsReturn(code_[i]) && HasNext(i)) todo.push_back(i + 1);
            }

            static std::uint32_t DirectTarget(const Code& code) {
                return IsConstant(code.op[0]) ? static_cast<std::uint32_t>(code.at + code.in.length + code.op[0].imm.value.s) : 0;
            }

            // Skyrim VR: whether an instruction makes the address of the list of plugins, which is inside the game's data
            static bool MakesListAddress(const Code& code, const State& state) {
                const auto& [to, from] = std::tie(code.op[0], code.op[1]);
                const auto place = [&](ZydisRegister reg) {
                    return RegisterNumber(reg) >= 0 && state.regs[RegisterNumber(reg)] == Value{Value::kConstant, ListOffsets()[kFullList]};
                };
                if (!vr || !IsRegister(to) || to.size != 64 || RegisterNumber(to) == kRsp) return false;
                if (code.in.mnemonic == ZYDIS_MNEMONIC_ADD)
                    return IsRegister(from) ? place(to.reg.value) || place(from.reg.value)
                                            : IsConstant(from) && from.imm.value.s == ListOffsets()[kFullList];
                if (code.in.mnemonic != ZYDIS_MNEMONIC_LEA || RegisterNumber(from.mem.base) < 0 ||
                    state.regs[RegisterNumber(from.mem.base)].kind == Value::kStack)
                    return false;
                return from.mem.index == ZYDIS_REGISTER_NONE
                           ? from.mem.disp.value == ListOffsets()[kFullList]
                           : from.mem.scale == 1 && !from.mem.disp.value && (place(from.mem.base) || place(from.mem.index));
            }
            // Skyrim VR: the address of the DLL's own that an operand in memory has, 0 when it is none or not known
            static std::uint32_t OwnPlace(const Code& code, const ZydisDecodedOperand& op, const State& state) {
                if (op.mem.base == ZYDIS_REGISTER_RIP) return static_cast<std::uint32_t>(code.at + code.in.length + op.mem.disp.value);
                const int base = RegisterNumber(op.mem.base);
                return base >= 0 && op.mem.index == ZYDIS_REGISTER_NONE && !op.mem.disp.value && state.regs[base].kind == Value::kOwnAddress
                           ? static_cast<std::uint32_t>(state.regs[base].id)
                           : 0;
            }
            // Skyrim VR: what of SkyrimVRESL's a call returns
            Value GivenByCall(const Code& code, const State& state) const {
                if (const Value given = image_->VRESLAt(DirectTarget(code)); given.kind != Value::kNone) return given;
                const Value function = ValueOf(code, code.op[0], state);
                if (function.kind == Value::kListsFunction) return {Value::kVRESLLists};
                if (function.kind == Value::kInterfaceFunction) return {Value::kInterface};
                if (state.regs[kRcx].kind == Value::kOwnAddress && image_->GivesBackArgument(DirectTarget(code))) return state.regs[kRcx];
                return state.regs[kRdx].kind == Value::kExportName ? Value{Value::kListsFunction} : Value{};
            }
            static bool IsOfVRESL(const Value& value) { return value.kind > Value::kOwnAddress; }

            // The value an operand has before its instruction runs
            Value ValueOf(const Code& code, const ZydisDecodedOperand& op, const State& state) const {
                if (IsConstant(op)) return {Value::kConstant, op.imm.value.s};
                if (IsRegister(op)) {
                    const int reg = RegisterNumber(op);
                    return reg < 0 || IsHighByte(op.reg.value) ? Value{} : state.regs[reg];
                }
                if (!IsMemory(op)) return {};
                const int base = RegisterNumber(op.mem.base);
                const Value from = base < 0 ? Value{} : state.regs[base];
                const std::int64_t disp = op.mem.disp.value;
                if (const Value handed = op.size == 64 ? image_->VRESLAt(OwnPlace(code, op, state)) : Value{}; handed.kind != Value::kNone)
                    return handed;
                // The list's offset can be in a register: code for several versions of the game chooses it
                if (!vr && base >= 0 && RegisterNumber(op.mem.index) >= 0 && op.mem.scale == 1 && !disp && op.size == 64 &&
                    (from == Value{Value::kConstant, ListOffsets()[kFullList]} ||
                     state.regs[RegisterNumber(op.mem.index)] == Value{Value::kConstant, ListOffsets()[kFullList]}))
                    return {Value::kFiles, code.at};
                if (op.mem.index == ZYDIS_REGISTER_NONE) {
                    if (from.kind == Value::kStack) {
                        const auto found = state.stack.find(from.id + disp);
                        return found == state.stack.end() ? Fresh(code.at) : found->second;
                    }
                    if (disp == kIndexOffset && (op.size == 8 || code.wideIndex)) return {Value::kIndex, code.at};
                    if (!disp && from.kind == Value::kIndexAddress && op.size == 8) return {Value::kIndex, from.id};
                    if (disp == kMastersOffset && op.size == 64) return {Value::kMasters, code.at};
                    if ((disp == kIndexOffset + 2 || (disp == 2 && from.kind == Value::kIndexAddress) ||
                         (!disp && from.kind == Value::kSlotAddress)) &&
                        op.size == 16)
                        return {Value::kSlot, code.at};
                    if (!vr && (disp == ListOffsets()[kFullList] || (!disp && from.kind == Value::kFilesAddress)) && op.size == 64)
                        return {Value::kFiles, code.at};
                    if (from.kind == Value::kVRESLLists && !disp && op.size == 64) return {Value::kFiles, code.at};
                    if (from.kind == Value::kInterface && !disp) return {Value::kInterfaceTable};
                    if (from.kind == Value::kInterfaceTable && disp == 8) return {Value::kListsFunction};
                    if (code.splitRead && from.kind == Value::kOpaque && !(from.id & (kForm | kInner)) &&
                        (op.size == 32 ? disp != 0x14 : op.size == 8 && disp != 0x17) && disp > -0x1000 && disp < 0x1000)
                        return {op.size == 32 ? Value::kOpaque : Value::kFirstByte,
                                kInner | ((disp - (op.size == 32 ? 0 : 3)) & 0x3FFF) << 47 | from.id};
                    if (from.kind == Value::kOpaque && disp == 0x14 && op.size == 32) return FormIDOf(from.id);
                    if (from.kind == Value::kFormIDAddress && disp == 0 && op.size == 32) return FormIDOf(from.id);
                    if (from.kind == Value::kFormIDAddress && disp == 3 && op.size == 8) return {Value::kFirstByte, FormIDOf(from.id).id};
                    if (from.kind == Value::kOpaque && disp == 0x17 && op.size == 8) return {Value::kFirstByte, FormIDOf(from.id).id};
                }
                return Fresh(code.at);
            }

            // Where the value kOpaque id is before an instruction runs, also as a FormID in a form that is at hand. None when it is nowhere
            Place Locate(std::size_t i, std::int64_t id) const {
                const State* now = StateBefore(i);
                if (!now) return {};
                const std::optional<State> state = *now;
                const auto find = [&](const Value& wanted) -> Place {
                    for (std::uint8_t reg = 0; reg < 16; ++reg)
                        if (state->regs[reg] == wanted) return {Place::kRegister, reg};
                    if (state->regs[kRsp].kind != Value::kStack) return {};
                    for (const auto& [at, value] : state->stack)
                        if (value == wanted && at >= state->regs[kRsp].id)
                            return {Place::kStack, 0, static_cast<std::int32_t>(at - state->regs[kRsp].id)};
                    return {};
                };
                if (const Place place = find({Value::kOpaque, id})) return place;
                if (id & kForm) {
                    Place place = find({Value::kOpaque, id & ~kForm});
                    if (!place) {
                        place = find({Value::kFormIDAddress, id & ~kForm});
                        place.inner = 0;
                    }
                    place.form = true;
                    return place ? place : Place{};
                }
                if (id & kInner) {
                    Place place = find({Value::kOpaque, id & ((1LL << 47) - 1)});
                    place.form = true;
                    place.inner = static_cast<std::int32_t>(((id >> 47 & 0x3FFF) ^ 0x2000) - 0x2000);
                    return place ? place : Place{};
                }
                return {};
            }

            // Where on the stack an operand of instruction `to` is, for use at `from` already. None when an instruction between the two may
            // write there, or is a call.
            Place LocateOperand(std::size_t from, std::size_t to, const ZydisDecodedOperand& operand) const {
                const auto where = [&](std::size_t i, const ZydisDecodedOperand& op) {
                    const State* state = StateBefore(i);
                    return state ? StackAddress(op, *state) : std::nullopt;
                };
                const auto at = where(to, operand);
                const State* begin = StateBefore(from);
                if (!at || !begin || from >= to || begin->regs[kRsp].kind != Value::kStack || *at < begin->regs[kRsp].id) return {};
                for (std::size_t i = from; i < to; ++i) {
                    if (IsCall(code_[i])) return {};
                    for (const auto& op : Operands(code_[i])) {
                        if (!IsMemory(op) || !Writes(op)) continue;
                        const auto other = where(i, op);
                        if (StateBefore(i) && (!other || (*other < *at + 4 && *other + op.size / 8 > *at))) return {};
                    }
                }
                return {Place::kStack, 0, static_cast<std::int32_t>(*at - begin->regs[kRsp].id)};
            }

            // Every place that has the number id, with or without its first byte
            std::vector<Place> LocateAll(std::size_t i, std::int64_t id) const {
                std::vector<Place> all;
                const State* now = StateBefore(i);
                if (!now) return all;
                const auto same = [&](const Value& value) {
                    return value == Value{Value::kOpaque, id} || value == Value{Value::kLowPart, id};
                };
                for (std::uint8_t reg = 0; reg < 16; ++reg)
                    if (same(now->regs[reg])) all.push_back({Place::kRegister, reg});
                if (now->regs[kRsp].kind != Value::kStack) return all;
                for (const auto& [at, value] : now->stack)
                    if (same(value) && at >= now->regs[kRsp].id)
                        all.push_back({Place::kStack, 0, static_cast<std::int32_t>(at - now->regs[kRsp].id)});
                return all;
            }

            // A list was loaded into reg at i. The register that is its index where reg is next used as an address, [reg + index * 8]. -1
            // when that is no such access, or there is none before a call. use: gets the instruction with it.
            int IndexRegister(std::size_t i, int reg, std::size_t* use = nullptr) const {
                for (int steps = 0; steps < 12; ++steps) {
                    const Code& code = code_[i];
                    if (steps)
                        for (const auto& op : VisibleOperands(code))
                            if (IsMemory(op) && RegisterNumber(op.mem.base) == reg) {
                                if (use) *use = i;
                                return op.mem.scale == 8 ? RegisterNumber(op.mem.index) : -1;
                            }
                    if (IsJump(code)) {
                        const auto to = at_.find(DirectTarget(code));
                        if (to == at_.end()) return -1;
                        i = to->second;
                    } else if (++i >= code_.size() || IsReturn(code) || IsCall(code)) {
                        return -1;
                    }
                }
                return -1;
            }

            // How much higher the stack pointer is at one instruction than at another. None when that is not known
            std::optional<std::int32_t> StackRise(std::size_t from, std::size_t to) const {
                const State* state = StateBefore(from);
                const Value one = state ? state->regs[kRsp] : Value{};
                state = StateBefore(to);  // asked for last, as StateBefore keeps one state only
                if (!state || one.kind != Value::kStack || state->regs[kRsp].kind != Value::kStack) return std::nullopt;
                return static_cast<std::int32_t>(one.id - state->regs[kRsp].id);
            }
            // Finds an earlier instruction where the value id is at hand, that can be replaced and that every way to i goes through. Fills
            // in formID, before, beforeLength and rise of the site. formID is none when there is no such instruction.
            void LocateEarlier(std::size_t i, std::int64_t id, Site& site) const {
                for (std::size_t at = i; at-- > 0;)
                    if (const std::uint8_t length = MovableLength(at); length && at + 1 <= i && code_[at].at + length <= code_[i].at &&
                                                                         !HasListOffset(at, length) &&
                                                                       (site.formID = Locate(at, id)) && !CanBypass(at, i)) {
                        const auto rise = StackRise(at, i);
                        if (!rise) continue;
                        site.rise = *rise;
                        site.before = code_[at].at;
                        site.beforeLength = length;
                        return;
                    }
                site.formID = {};
            }
            // Whether these bytes read the list of plugins. That place is changed itself
            bool HasListOffset(std::size_t at, std::uint8_t length) const {
                for (std::size_t k = at; k < code_.size() && code_[k].at < code_[at].at + length; ++k)
                    for (const auto& op : VisibleOperands(code_[k]))
                        if (IsMemory(op) && op.mem.disp.value >= 0xD60 && op.mem.disp.value <= 0xD98) return true;
                return false;
            }
            // Whether there is a way to an instruction that does not go through `without`: from the function's start, or from
            // behind the instruction `from`
            bool CanBypass(std::size_t without, std::size_t to, std::size_t from = static_cast<std::size_t>(-1)) const {
                std::vector<bool> seen(code_.size());
                std::vector<std::size_t> todo;
                for (std::size_t k = 0; k < code_.size(); ++k)
                    if (from < code_.size() ? k == from : states_[k] && (k == 0 || k == start_)) todo.push_back(k);
                for (bool first = from < code_.size(); !todo.empty(); first = false) {
                    const std::size_t k = todo.back();
                    todo.pop_back();
                    if (seen[k] || k == without) continue;
                    seen[k] = !first;
                    if (k == to && !first) return true;
                    AddNext(k, todo);
                }
                return false;
            }
            // Whether an instruction would do something else at another address, or must not be moved
            static bool IsTiedToPlace(const Code& code) {
                return code.in.attributes & ZYDIS_ATTRIB_IS_RELATIVE || IsReturn(code) || IsCall(code) || IsJump(code) ||
                       code.in.mnemonic == ZYDIS_MNEMONIC_INT3;
            }
            // How many bytes from i on can be moved to another address: whole instructions, five bytes or more (a jump to new code has to
            // fit), that do the same anywhere, and no jump leads into them. 0 when there is no such room. stays: one of them that is
            // replaced itself and so need not be movable. past: take the instructions up to this one at least.
            std::uint8_t MovableLength(std::size_t i, std::size_t stays = static_cast<std::size_t>(-1), std::size_t past = 0) const {
                std::uint8_t length = 0;
                for (std::size_t k = i; k < code_.size(); ++k) {
                    const Code& code = code_[k];
                    if (k > i && (jumped_[k] || code.at != code_[k - 1].at + code_[k - 1].in.length)) return 0;
                    if (k != stays && IsTiedToPlace(code)) return 0;
                    if ((length += code.in.length) >= 5 && k + 1 >= past) return length;
                }
                return 0;
            }
            // Chooses the bytes to replace around instruction i, five or more: at, length and lead of the site. ends: when there is no room
            // else, they may end with a jump or a call, which the new code makes itself (tail, then, calls and when of the site)
            void FindRoom(std::size_t i, Site& site, bool ends = false) const {
                site.length = MovableLength(i, i);
                // A jump comes in right after it: take instructions from before it
                for (std::size_t from = i; !site.length && from-- > 0 && i - from < 5;) {
                    site.length = MovableLength(from, i, i + 1);
                    if (!site.length) continue;
                    site.at = code_[from].at;
                    site.lead = static_cast<std::uint8_t>(code_[i].at - site.at);
                }
                std::size_t length = code_[i].in.length;
                for (std::size_t k = i + 1; ends && !site.length && k < code_.size() && !jumped_[k]; ++k) {
                    const Code& code = code_[k];
                    if (code.at != code_[i].at + length) break;
                    length += code.in.length;
                    const bool calls = IsCall(code) && code.in.length == 5 && IsConstant(code.op[0]);
                    const std::uint8_t when = IsBranch(code) && length >= 5 ? ShortBranch(code.in) : 0;
                    if (const std::uint32_t to = calls || when || (IsJump(code) && length >= 5) ? DirectTarget(code) : 0) {
                        site.length = static_cast<std::uint8_t>(length);
                        site.tail = code.in.length;
                        site.then = to;
                        site.calls = calls;
                        site.when = when;
                    } else if (length > 15 || IsTiedToPlace(code)) {
                        break;
                    }
                }
            }
            // The first byte of a jump with a condition in its short form (70h to 7Fh). 0: it has none, as jrcxz
            static std::uint8_t ShortBranch(const ZydisDecodedInstruction& in) {
                if (in.opcode_map == ZYDIS_OPCODE_MAP_DEFAULT && in.opcode >> 4 == 7) return in.opcode;
                if (in.opcode_map == ZYDIS_OPCODE_MAP_0F && in.opcode >> 4 == 8) return static_cast<std::uint8_t>(in.opcode - 0x10);
                return 0;
            }
            // As FindRoom, but behind the instruction, which writes a register: before anything uses that register
            void FindRoomBehind(std::size_t i, Site& site) const {
                const int reg = RegisterNumber(code_[i].op[0]);
                for (std::size_t k = i + 1; HasNext(k - 1); ++k) {
                    const Code& code = code_[k];
                    if (!IsTiedToPlace(code)) {
                        Site behind = site;
                        behind.at = code.at;
                        FindRoom(k, behind, true);
                        if (behind.length && !behind.lead) {
                            site = behind;
                            site.to = static_cast<std::uint8_t>(reg);
                            site.skip = 0;
                            site.restores = false;
                            site.after = true;
                            return;
                        }
                    }
                    if (MayJump(code) || IsReturn(code) || (IsCall(code) && IsVolatile(reg)) || Mentions(code, reg)) return;
                }
            }
            // Whether instruction i can run again while the value id is still the one from before. id 0: whether it can run again at all.
            // to: whether that instruction can run after i then, instead
            bool RunsAgain(std::size_t i, std::int64_t id, std::size_t to = static_cast<std::size_t>(-1)) const {
                if (to >= code_.size()) to = i;
                const auto made = at_.find(static_cast<std::uint32_t>(id - kMade));
                const bool known = id >= kMade && id < 1LL << 32 && made != at_.end();
                std::vector<bool> seen(code_.size());
                std::vector<std::size_t> todo{i};
                for (bool first = true; !todo.empty(); first = false) {
                    const std::size_t k = todo.back();
                    todo.pop_back();
                    if (k == to && !first) return true;
                    if (seen[k] || (known && made->second == k)) continue;  // where the value comes from: from there on it is a new one
                    seen[k] = true;
                    AddNext(k, todo);
                }
                return false;
            }
            // Whether a register's value is still needed from an instruction on. It is not when it is written before it is read. A call
            // counts as reading the registers for arguments, and changes those that a call may change.
            bool IsRegisterLive(std::size_t from, int reg) const {
                std::vector<bool> seen(code_.size());
                std::vector<std::size_t> todo{from};
                while (!todo.empty()) {
                    const std::size_t k = todo.back();
                    todo.pop_back();
                    if (k >= code_.size() || seen[k]) continue;
                    seen[k] = true;
                    const Code& code = code_[k];
                    bool written = false;
                    if (!IsClear(code) && !(code.in.mnemonic == ZYDIS_MNEMONIC_SUB && IsSameTwice(code)))
                        for (const auto& op : Operands(code))
                            if ((IsRegister(op, reg) && Reads(op)) || IsAddressWith(op, reg)) return true;
                    for (const auto& op : Operands(code)) written |= IsRegister(op, reg) && op.size >= 32 && AlwaysWrites(op);
                    if (code.in.mnemonic == ZYDIS_MNEMONIC_RET && reg == kRax) return true;
                    if (IsCall(code) || (IsJump(code) && JumpsTo(code).empty())) {
                        if (std::ranges::contains(kArguments, reg)) return true;
                        written |= IsCall(code) && !code.stackCheck && IsVolatile(reg);
                    }
                    if (!written) AddNext(k, todo);
                }
                return false;
            }
            // Whether the result of a comparison is only used for "equal or not", and not for which is greater
            bool IsEqualityTest(std::size_t i) const {
                std::set<std::size_t> seen;
                std::vector<std::size_t> todo{i + 1};
                while (!todo.empty()) {
                    const std::size_t k = todo.back();
                    todo.pop_back();
                    if (k >= code_.size() || !seen.insert(k).second) continue;
                    const Code& code = code_[k];
                    const auto* flags = code.in.cpu_flags;
                    if (flags && flags->tested & ~ZYDIS_CPUFLAG_ZF) return false;
                    if (IsReturn(code) || IsCall(code)) continue;
                    if (flags && (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) & ZYDIS_CPUFLAG_CF) continue;
                    if (MayJump(code)) todo.append_range(JumpsTo(code));
                    if (!IsJump(code)) todo.push_back(k + 1);
                }
                return true;
            }
            // Whether the next use of a register, before any jump, is a test of its highest byte
            bool ChecksFirstByte(std::size_t i, int reg) const {
                for (std::size_t k = i + 1; HasNext(k - 1); ++k) {
                    const Code& code = code_[k];
                    if (MayJump(code) || IsCall(code) || IsReturn(code)) return false;
                    const std::uint64_t by = IsConstant(code.op[1]) ? code.op[1].imm.value.u & 0xFFFFFFFF : 0;
                    if (IsRegister(code.op[0], reg) && code.op[0].size == 32 && by) switch (code.in.mnemonic) {
                        case ZYDIS_MNEMONIC_CMP: return by == 0xFFFFFF || by == 0x1000000;
                        case ZYDIS_MNEMONIC_TEST:
                        case ZYDIS_MNEMONIC_AND: return by == 0xFF000000;
                        case ZYDIS_MNEMONIC_SHR: return by == 0x18;
                        default: return false;
                        }
                    if (Mentions(code, reg)) return false;
                }
                return false;
            }
            // As LocateEarlier, for an instruction where two FormIDs are at hand
            void LocateBothEarlier(std::size_t i, std::int64_t one, std::int64_t other, Site& site) const {
                for (std::size_t at = i; at-- > 0;) {
                    const std::uint8_t length = MovableLength(at);
                    if (!length || code_[at].at + length > code_[i].at) continue;
                    const Place first = Locate(at, one), second = Locate(at, other);
                    if (!first || !second || CanBypass(at, i)) continue;
                    const auto rise = StackRise(at, i);
                    if (!rise) continue;
                    site.formID = first;
                    site.copies24 = {second};
                    site.rise = *rise;
                    site.before = code_[at].at;
                    site.beforeLength = length;
                    return;
                }
            }
            // Whether a place on the stack is read from an instruction on, before something else is written there
            bool IsSlotLive(std::size_t from, std::int64_t slot) const {
                std::vector<bool> seen(code_.size());
                std::vector<std::size_t> todo{from};
                while (!todo.empty()) {
                    const std::size_t k = todo.back();
                    todo.pop_back();
                    if (k >= code_.size() || seen[k]) continue;
                    seen[k] = true;
                    const Code& code = code_[k];
                    const State* state = StateBefore(k);
                    const bool access = state && code.in.mnemonic != ZYDIS_MNEMONIC_LEA && code.in.mnemonic != ZYDIS_MNEMONIC_NOP;
                    bool written = false;
                    for (const auto& op : Operands(code)) {
                        const auto at = access ? StackAddress(op, *state) : std::nullopt;
                        if (!at || *at >= slot + 4 || *at + op.size / 8 <= slot) continue;
                        if (Reads(op)) return true;
                        written = true;
                    }
                    if (!written) AddNext(k, todo);
                }
                return false;
            }
            // Whether a number is needed again after it was put together with an index. Then it must not be changed where the index is read
            // (`read`), as what follows the sum would see the changed one.
            bool IsNumberReused(std::size_t read, std::size_t sum, const Place& place) const {
                if (place.kind != Place::kRegister) {
                    const State* state = StateBefore(read);
                    return state && state->regs[kRsp].kind == Value::kStack && IsSlotLive(sum + 1, state->regs[kRsp].id + place.offset);
                }
                // The FormID goes straight into a call as its first argument. After the call no volatile register is as it was, so only the
                // function called can use the number too
                if (IsVolatile(place.reg) && RegisterNumber(code_[sum].op[0]) == kRcx && HasNext(sum) && IsCall(code_[sum + 1])) {
                    if (place.reg != kRdx && place.reg != kR8 && place.reg != kR9) return false;
                    if (const std::uint32_t target = DirectTarget(code_[sum + 1])) return image_->TakesArgument(target, place.reg);
                    // The function called is not known. When the number was cut out of a FormID just before, it was for the sum only,
                    // and the call looks a record up
                    for (std::size_t k = sum; k-- > 0 && k + 8 >= sum;) {
                        const Code& code = code_[k];
                        if (!IsRegister(code.op[0], place.reg) || !AlwaysWrites(code.op[0])) continue;
                        return code.in.mnemonic != ZYDIS_MNEMONIC_AND ||
                               (!IsConstant(code.op[1], 0xFFF) && !IsConstant(code.op[1], 0xFFFFFF));
                    }
                    return true;
                }
                return RegisterNumber(code_[sum].op[0]) != place.reg && IsRegisterLive(sum + 1, place.reg);
            }
            // Where on the stack an operand is, as State::stack has it. None when it is somewhere else
            static std::optional<std::int64_t> StackAddress(const ZydisDecodedOperand& op, const State& state) {
                const int base = IsMemory(op) ? RegisterNumber(op.mem.base) : -1;
                if (base < 0 || op.mem.index != ZYDIS_REGISTER_NONE || state.regs[base].kind != Value::kStack) return std::nullopt;
                return state.regs[base].id + op.mem.disp.value;
            }
            // The place of a 32-bit operand on the stack at instruction i
            Place StackPlace(std::size_t i, const ZydisDecodedOperand& op) const {
                const State* state = StateBefore(i);
                if (!state || op.size != 32 || state->regs[kRsp].kind != Value::kStack) return {};
                const auto at = StackAddress(op, *state);
                if (!at || *at < state->regs[kRsp].id) return {};
                return {Place::kStack, 0, static_cast<std::int32_t>(*at - state->regs[kRsp].id)};
            }
            // The first instruction that uses a list, in register `list` from `from` on, in another way than to read the entry that
            // register `place` says at `first`. Null when there is none
            const Code* FindOtherUse(std::size_t from, std::size_t first, int list, int place) const {
                // An instruction, and whether `place` still is there what it was at `first`
                std::set<std::pair<std::size_t, bool>> seen;
                std::vector<std::pair<std::size_t, bool>> todo{{from, false}};
                while (!todo.empty()) {
                    auto [k, same] = todo.back();
                    todo.pop_back();
                    if (k >= code_.size() || !seen.emplace(k, same).second) continue;
                    const Code& code = code_[k];
                    const auto mnemonic = code.in.mnemonic;
                    const bool sets =
                        IsClear(code) || (mnemonic == ZYDIS_MNEMONIC_OR && IsConstant(code.op[1]) && code.op[1].imm.value.s == -1);
                    const bool looks = mnemonic == ZYDIS_MNEMONIC_TEST || mnemonic == ZYDIS_MNEMONIC_CMP;
                    // Cutting `place` to its lowest byte leaves it the same
                    const bool cuts =
                        (mnemonic == ZYDIS_MNEMONIC_MOVZX || mnemonic == ZYDIS_MNEMONIC_MOV) && RegisterNumber(code.op[1]) == place;
                    if (k == first) same = true;
                    bool gone = false, moved = false;
                    if (mnemonic != ZYDIS_MNEMONIC_NOP)
                        for (const auto& op : Operands(code)) {
                            if (IsMemory(op) && RegisterNumber(op.mem.base) == list) {
                                const bool entry = RegisterNumber(op.mem.index) == place && op.mem.scale == 8 && op.mem.disp.value == 0;
                                if (!entry || (!same && k != first)) return &code;
                            }
                            if (!IsRegister(op)) continue;
                            if (RegisterNumber(op) == list && Reads(op) && !looks && !sets) return &code;
                            gone |= RegisterNumber(op) == list && Writes(op);
                            moved |= RegisterNumber(op) == place && Writes(op) && !cuts;
                        }
                    if (IsCall(code)) {
                        gone |= IsVolatile(list) || list == kRsp;
                        moved |= IsVolatile(place) || place == kRsp;
                    }
                    if (gone) continue;
                    same &= !moved;
                    std::vector<std::size_t> next;
                    AddNext(k, next);
                    for (const std::size_t to : next) todo.emplace_back(to, same);
                }
                return nullptr;
            }
            // Pairs of instructions that read an index, where either can be the one that a number is put together
            // with: two ways meet before that
            const std::set<std::pair<std::int64_t, std::int64_t>>& MixedIndexes() const { return mixed_; }
            // The index read at i, in register `index`, is put together with a number further on. The register with that number, when
            // nothing on the way there changes it, so that the number can be changed at i. This also finds it where ways meet and the
            // values are not known at the sum. None when the number is needed as it was: the sum has to replace it, or a new number
            // to come before i runs again.
            Place NumberBeside(std::size_t i, int index) const {
                const State* state = StateBefore(i);
                // The last comparison is the index's with a constant, and a shared index never takes the jump after it
                bool moved = false, tests = false;
                std::uint32_t written = 0;
                std::vector<std::size_t> others;
                for (std::size_t k = i + 1, steps = 0; state && k < code_.size() && steps < 12; ++steps) {
                    const Code& code = code_[k];
                    const auto mnemonic = code.in.mnemonic;
                    const auto reg = [&](int n) {
                        return IsRegister(code.op[n]) && code.op[n].size == 32 ? RegisterNumber(code.op[n]) : -1;
                    };
                    if (IsJump(code)) {
                        const auto to = JumpsTo(code);
                        if (to.size() != 1) return {};
                        k = to[0];
                        continue;
                    }
                    if (IsCall(code) || IsReturn(code)) return {};
                    if (IsBranch(code) && !tests) others.append_range(JumpsTo(code));
                    if (code.in.cpu_flags && (code.in.cpu_flags->modified | code.in.cpu_flags->set_0 | code.in.cpu_flags->undefined))
                        tests = false;
                    if (mnemonic == ZYDIS_MNEMONIC_CMP || mnemonic == ZYDIS_MNEMONIC_TEST) tests = RegisterNumber(code.op[0]) == index;
                    if (mnemonic == ZYDIS_MNEMONIC_SHL && reg(0) == index) {
                        moved = true;
                    } else if ((mnemonic == ZYDIS_MNEMONIC_ADD || mnemonic == ZYDIS_MNEMONIC_OR) && moved && reg(0) >= 0 && reg(1) >= 0 &&
                               (reg(0) == index) != (reg(1) == index)) {
                        const int number = reg(0) == index ? reg(1) : reg(0);
                        const Value& value = state->regs[number];
                        if (written >> number & 1 || (value.kind != Value::kOpaque && value.kind != Value::kLowPart)) return {};
                        if (std::ranges::any_of(others, [&](std::size_t to) { return IsRegisterLive(to, number); })) return {};
                        return reg(0) == number || (!RunsAgain(i, value.id) && !IsRegisterLive(k + 1, number))
                                   ? Place{Place::kRegister, static_cast<std::uint8_t>(number)}
                                   : Place{};
                    } else {
                        for (const auto& op : Operands(code))
                            if (IsRegister(op) && Writes(op) && RegisterNumber(op) >= 0) written |= 1U << RegisterNumber(op);
                        if (written >> index & 1) return {};
                    }
                    ++k;
                }
                return {};
            }
            // Whether an instruction writes at 478h of something: that is no plugin (no DLL changes an index), but an object of the DLL's
            // own that is copied field by field.
            static bool IsFieldCopy(const Code& code) {
                return code.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsMemory(code.op[0]) && code.op[0].mem.disp.value == kIndexOffset &&
                       code.op[0].mem.index == ZYDIS_REGISTER_NONE;
            }

            // What is allowed for an index that FindEscape follows, as it is seen to elsewhere
            struct Allowed {
                bool chance = false;    // it is compared with or put into a FormID, so a register may still have it by chance at a call
                bool stored = false;    // it may be written to memory
                bool returned = false;  // the function may return it
                std::size_t text = 0;   // this instruction stores it for a text. 0: none
            };
            // Follows an index from the instruction that reads it, on all ways, through registers and the stack. Gives the first
            // use that is no comparison, no move and no step on the way into a FormID: from there on it is not known what is done
            // with it. Null when there is none
            const Code* FindEscape(std::size_t from, const Allowed& allowed) const {
                const Code& load = code_[from];
                const auto read = load.in.mnemonic;
                if (read == ZYDIS_MNEMONIC_CMP || read == ZYDIS_MNEMONIC_TEST || read == ZYDIS_MNEMONIC_LEA) return nullptr;
                if ((read != ZYDIS_MNEMONIC_MOV && read != ZYDIS_MNEMONIC_MOVZX) || !Holders::Bit(load.op[0])) return &load;
                std::map<std::size_t, Holders> seen;
                std::vector<std::size_t> todo;
                const auto go = [&](std::size_t to, const Holders& has) {
                    if (to < code_.size() && !has.Empty() && seen[to].Add(has)) todo.push_back(to);
                };
                go(from + 1, {Holders::Bit(load.op[0])});
                while (!todo.empty()) {
                    const std::size_t i = todo.back();
                    todo.pop_back();
                    const Code& code = code_[i];
                    Holders has = seen[i];
                    const State* state = StateBefore(i);
                    if (!state) continue;
                    if ((allowed.text && i == allowed.text) || IsFieldCopy(code)) {
                        go(i + 1, has);
                        continue;
                    }
                    const bool leads = IsCall(code) || MayJump(code) || IsReturn(code);
                    // A call or a jump through a table, with an index as the place in it
                    const auto through = [&](const auto& op) {
                        return IsMemory(op) && (Holders::In(has.index | has.high, op.mem.base) || Holders::In(has.index | has.high, op.mem.index));
                    };
                    if (leads && std::ranges::any_of(Operands(code), through)) return &code;
                    if (leads ? EscapesByCall(code, *state, has, allowed, RegisterNumber(load.op[0]))
                              : EscapesInto(i, *state, has, allowed))
                        return &code;
                    if (code.in.mnemonic == ZYDIS_MNEMONIC_RET) continue;
                    if (MayJump(code))
                        for (const std::size_t to : JumpsTo(code)) go(to, has);
                    if (!IsJump(code) && code.in.mnemonic != ZYDIS_MNEMONIC_INT3 && HasNext(i)) go(i + 1, has);
                }
                return nullptr;
            }
            // Whether the caller of a function that returns a std::optional<std::uint8_t> only looks whether there is a value
            bool OnlyTestsResult(std::size_t call) const {
                const State* before = StateBefore(call);
                if (!IsCall(code_[call]) || !before || before->regs[kRdx].kind != Value::kStack) return false;
                const std::int64_t place = before->regs[kRdx].id;
                for (std::size_t i = call + 1; i < code_.size(); ++i) {
                    const State* state = StateBefore(i);
                    for (const auto& op : Operands(code_[i])) {
                        if (!IsMemory(op) || !Reads(op) || RegisterNumber(op.mem.base) < 0) continue;
                        if (op.mem.base == ZYDIS_REGISTER_RAX && op.mem.disp.value == 0 && i < call + 8) return false;
                        if (state && state->regs[RegisterNumber(op.mem.base)].kind == Value::kStack &&
                            state->regs[RegisterNumber(op.mem.base)].id + op.mem.disp.value == place)
                            return false;
                    }
                }
                return true;
            }
            bool IsComplete() const { return done_; }  // false: too long to be followed to the end
            static bool IsOfForm(std::int64_t id) { return id & kForm; }
            bool MayBeFirstByte(const Value& value) const { return value.kind == Value::kOpaque && firstBytes_.contains(value.id); }
            static bool IsEitherIndex(std::int64_t id) { return id & kEither; }
            // Whether a value is a loop's counter: it is made where a loop starts again, or is the lowest part of such a value
            bool IsLoopCounter(const Value& value) const {
                const auto turns = [&](const Value& one) {
                    return one.kind == Value::kOpaque && one.id >> 42 == 1 && !firstBytes_.contains(one.id) &&
                           RunsAgain(static_cast<std::size_t>(one.id >> 20 & 0x3FFFFF), 0);
                };
                if (turns(value)) return true;
                const auto made = at_.find(static_cast<std::uint32_t>(value.id - kMade));
                if (value.kind != Value::kOpaque || value.id < kMade || value.id >= 1LL << 32 || made == at_.end()) return false;
                const Code& code = code_[made->second];
                if ((code.in.mnemonic != ZYDIS_MNEMONIC_MOVZX && code.in.mnemonic != ZYDIS_MNEMONIC_MOV) || !IsRegister(code.op[1]))
                    return false;
                const State* before = StateBefore(made->second);
                return before && RegisterNumber(code.op[1]) >= 0 && turns(before->regs[RegisterNumber(code.op[1])]);
            }
            // Whether a value is what the function's caller had in a register, but for rax. Its number is the value's id
            static bool IsFromCaller(const Value& value) { return value.kind == Value::kOpaque && value.id > 0 && value.id < 16; }
            // A list was loaded into a register at i. The number of the register (1 to 15) of the caller's that says which entry is read
            // from it, 0 when it is none
            int ArgumentForPlace(std::size_t i, int list) const {
                std::size_t use = i;
                const int index = IndexRegister(i, list, &use);
                if (index < 0 || code_[use].in.mnemonic == ZYDIS_MNEMONIC_LEA) return 0;
                const State* there = StateBefore(use);
                return there && IsFromCaller(there->regs[index]) ? static_cast<int>(there->regs[index].id) : 0;
            }
            // A function is called with a loop's counter in register `argument`. The register that has the counter, when it is used
            // for nothing but these calls and the loop's end, also after the loop. Else -1: something else may depend on it, such as
            // a table of plugins by index.
            int CounterRegister(std::size_t call, int argument) const {
                int counter = -1;
                std::size_t copy = call;  // in the end the instruction before the one that copies the counter for the call
                while (copy-- > 0 && call - copy < 8 && counter < 0) {
                    const Code& code = code_[copy];
                    if (IsRegister(code.op[0], argument) && Writes(code.op[0]))
                        counter = IsRegister(code.op[1]) ? RegisterNumber(code.op[1]) : -2;
                }
                if (counter < 0) return -1;
                CounterUses uses{counter};
                const auto loop = Reached(call, {});  // what can run after the call: the loop, and what comes after it
                for (std::size_t k = 0; k < code_.size(); ++k)
                    if (const Code& code = code_[k]; loop[k] && uses.IsSave(code)) uses.saved.insert(code.op[0].mem.disp.value);
                const auto ends = [&](const Code& code) { return uses.IsEnd(code); };
                auto holds = Reached(call, ends);  // where the register still has the counter
                for (std::size_t k = 0; k < code_.size(); ++k) {
                    if (!loop[k] || !uses.IsRestore(code_[k]) || RegisterNumber(code_[k].op[0]) != counter) continue;
                    const auto also = Reached(k, ends);
                    for (std::size_t at = 0; at < also.size(); ++at) holds[at] = holds[at] || also[at];
                }
                for (std::size_t k = 0; k < code_.size(); ++k) {
                    if (!loop[k]) continue;
                    const Code& code = code_[k];
                    const auto mnemonic = code.in.mnemonic;
                    // Something else counts along, shifted up as in a FormID
                    if (mnemonic == ZYDIS_MNEMONIC_ADD && IsConstant(code.op[1], 0x1000000)) return -1;
                    if (k == copy + 1 || uses.IsEnd(code) || mnemonic == ZYDIS_MNEMONIC_INC || mnemonic == ZYDIS_MNEMONIC_CMP) continue;
                    if (mnemonic == ZYDIS_MNEMONIC_ADD && IsConstant(code.op[1]) && RegisterNumber(code.op[0]) == counter) continue;
                    const bool reads = std::ranges::any_of(Operands(code), [&](const auto& op) {
                        return (IsRegister(op, counter) && Reads(op)) || IsAddressWith(op, counter);
                    });
                    if (reads && holds[k] && !IsOwnSlot(code, counter, loop)) return -1;
                }
                return counter;
            }
            // Whether a jump leads into the first `length` bytes from an instruction on, but not to their start
            bool IsJumpedInto(std::size_t i, std::size_t length) const {
                for (std::size_t k = i + 1; k < code_.size() && code_[k].at < code_[i].at + length; ++k)
                    if (jumped_[k]) return true;
                return false;
            }

        private:
            // The ids of a kOpaque: 0 to 15, what the caller had in that register; kMade + address, made by the instruction there; and the
            // ones below, which start with a high bit
            static constexpr std::int64_t kMade = 0x100;
            // The FormID in the form that the rest of the id is
            static constexpr std::int64_t kForm = 1LL << 40;
            // Not of a kOpaque but a kIndexHigh: the index of one of several plugins. See MixedIndexes
            static constexpr std::int64_t kEither = 1LL << 40;
            // The number at an offset, which is in bits 47 to 60, from what the rest of the id points to
            static constexpr std::int64_t kInner = 1LL << 62;
            // Made by Merge: this bit, the instruction in bits 20 to 41, and below that the place that it is named after
            static constexpr std::int64_t kMerged = 1LL << 42;
            static Value Fresh(std::uint32_t at) { return {Value::kOpaque, kMade + std::int64_t{at}}; }
            static bool IsListOffset(const Value& value) {
                return value.kind == Value::kConstant && std::ranges::contains(ListOffsets(), value.id);
            }

            // Which registers and places on the stack have an index while FindEscape follows it
            struct Holders {
                std::uint32_t index = 0;         // registers with the index, one bit for each
                std::uint32_t high = 0;          // registers with the index shifted up, on the way into a FormID
                std::set<std::int64_t> slots{};  // places on the stack with the index
                std::set<std::int64_t> highs{};  // and with the index shifted up

                static std::uint32_t Bit(const ZydisDecodedOperand& op) {
                    return IsRegister(op) && RegisterNumber(op) >= 0 ? 1U << RegisterNumber(op) : 0U;
                }
                static bool In(std::uint32_t registers, ZydisRegister reg) {
                    return RegisterNumber(reg) >= 0 && registers >> RegisterNumber(reg) & 1;
                }
                bool Empty() const { return !index && !high && slots.empty() && highs.empty(); }
                // Adds what others have. Whether that changed anything
                bool Add(const Holders& other) {
                    const Holders before = *this;
                    index |= other.index;
                    high |= other.high;
                    slots.insert_range(other.slots);
                    highs.insert_range(other.highs);
                    return *this != before;
                }
                bool HasIndex(const ZydisDecodedOperand& op, const State& state) const {
                    const auto at = StackAddress(op, state);
                    return (Bit(op) & index) || (at && slots.contains(*at));
                }
                bool HasHigh(const ZydisDecodedOperand& op, const State& state) const {
                    const auto at = StackAddress(op, state);
                    return (Bit(op) & high) || (at && highs.contains(*at));
                }
                bool Has(const ZydisDecodedOperand& op, const State& state) const { return HasIndex(op, state) || HasHigh(op, state); }
                // Something is written to an operand: the index, the index shifted up, or something else
                void Put(const ZydisDecodedOperand& op, const State& state, bool asIndex, bool asHigh) {
                    index &= ~Bit(op);
                    high &= ~Bit(op);
                    if (asIndex) index |= Bit(op);
                    if (asHigh) high |= Bit(op);
                    if (const auto at = StackAddress(op, state)) {
                        slots.erase(*at);
                        highs.erase(*at);
                        if (asIndex) slots.insert(*at);
                        if (asHigh) highs.insert(*at);
                    }
                }
                bool operator==(const Holders&) const = default;
            };
            // For FindEscape: whether an index gets out of the function at a call, a jump or a return. loaded:
            // the register it was read into
            bool EscapesByCall(const Code& code, const State& state, Holders& has, const Allowed& allowed, int loaded) const {
                const bool leaves = IsCall(code) || (!IsReturn(code) && JumpsTo(code).empty());
                const auto stack = state.regs[kRsp];
                if (leaves)
                    for (const int reg : kArguments) {
                        if (!((has.index | has.high) >> reg & 1)) continue;
                        const auto now = state.regs[reg].kind;
                        if (allowed.chance && loaded == reg && now != Value::kIndex && now != Value::kIndexHigh) continue;
                        const std::uint32_t target = DirectTarget(code);
                        if (target ? image_->TakesArgument(target, reg) : !allowed.chance) return true;
                    }
                if (leaves && stack.kind == Value::kStack)
                    for (const auto* slots : {&has.slots, &has.highs})
                        for (const std::int64_t at : *slots) {
                            // Passed as an argument on the stack, which are behind the 20h bytes for the first four. At
                            // 0 the caller's part begins
                            if (at >= stack.id + 0x20 && at < stack.id + 0x60 && at < 0) return true;
                            // In an object that the function called may read
                            if (std::ranges::any_of(addressTaken_, [&](std::int64_t start) { return at >= start && at < start + 0x40; }))
                                return true;
                        }
                if (code.in.mnemonic == ZYDIS_MNEMONIC_RET) return ((has.index | has.high) & 1) && !allowed.returned;
                if (IsCall(code) && !code.stackCheck) {
                    has.index &= ~kVolatileBits;
                    has.high &= ~kVolatileBits;
                }
                return false;
            }
            static constexpr std::uint32_t kVolatileBits = 0xF07;  // IsVolatile, one bit for each register
            // For FindEscape: whether another instruction does something with an index that is not followed. Else changes who has it
            bool EscapesInto(std::size_t i, const State& state, Holders& has, const Allowed& allowed) const {
                const Code& code = code_[i];
                const auto mnemonic = code.in.mnemonic;
                const auto &to = code.op[0], &from = code.op[1];
                const auto any = [&](std::initializer_list<ZydisMnemonic> list) { return std::ranges::contains(list, mnemonic); };
                const auto put = [&](bool asIndex, bool asHigh) { has.Put(to, state, asIndex, asHigh); };
                const bool two = Operands(code).size() > 1;
                const bool same = two && Holders::Bit(to) && Holders::Bit(to) == Holders::Bit(from);
                if (mnemonic == ZYDIS_MNEMONIC_NOP) return false;
                if (mnemonic == ZYDIS_MNEMONIC_LEA) {
                    const bool asIndex = Holders::In(has.index, from.mem.base) || Holders::In(has.index, from.mem.index);
                    const bool asHigh = Holders::In(has.high, from.mem.base) || Holders::In(has.high, from.mem.index);
                    put(asIndex && !asHigh, false);  // shifted up and added to a number it is a FormID, and no index any more
                    return false;
                }
                for (const auto& op : Operands(code))  // a part of an address, as in a table
                    if (IsMemory(op) && (Holders::In(has.index | has.high, op.mem.base) || Holders::In(has.index | has.high, op.mem.index)))
                        return true;
                if (any({ZYDIS_MNEMONIC_CMP, ZYDIS_MNEMONIC_TEST})) {
                    for (int k = 0; k < 2; ++k) {
                        if (!has.Has(code.op[k], state)) continue;
                        const Value value = ValueOf(code, code.op[k], state), with = ValueOf(code, code.op[1 - k], state);
                        if (with.kind == Value::kConstant || same) continue;
                        // Examine sees to these. Another kind is an index that is not known for one here
                        if (value.kind != Value::kIndex && value.kind != Value::kIndexHigh && value.kind != Value::kIndexSort &&
                            value.kind != Value::kIndexPlus && value.kind != Value::kOrder)
                            return true;
                    }
                    return false;
                }
                if (code.in.meta.category == ZYDIS_CATEGORY_CMOV) {
                    put(has.HasIndex(to, state) || has.HasIndex(from, state), has.HasHigh(to, state) || has.HasHigh(from, state));
                    return false;
                }
                if (any({ZYDIS_MNEMONIC_MOV, ZYDIS_MNEMONIC_MOVZX, ZYDIS_MNEMONIC_MOVSX, ZYDIS_MNEMONIC_MOVSXD})) {
                    const bool asIndex = has.HasIndex(from, state), asHigh = has.HasHigh(from, state);
                    if ((asIndex || asHigh) && !Holders::Bit(to) && !StackAddress(to, state) && !allowed.stored) return true;
                    put(asIndex, asHigh);
                    return false;
                }
                if (any({ZYDIS_MNEMONIC_CDQE, ZYDIS_MNEMONIC_CWDE, ZYDIS_MNEMONIC_NOT})) return false;
                if (mnemonic == ZYDIS_MNEMONIC_ANDN && has.HasHigh(code.op[1], state)) {
                    put(false, false);
                    return false;
                }
                if (any({ZYDIS_MNEMONIC_XOR, ZYDIS_MNEMONIC_SUB, ZYDIS_MNEMONIC_SBB}) && same) {
                    put(false, false);
                    return false;
                }
                if (mnemonic == ZYDIS_MNEMONIC_SHL && IsConstant(from) && has.Has(to, state)) {
                    if (!IsConstant(from, 0x18) && !IsConstant(from, 0x10) && !IsConstant(from, 0xC)) return true;
                    put(false, true);
                    return false;
                }
                if (any({ZYDIS_MNEMONIC_OR, ZYDIS_MNEMONIC_ADD}) && (has.HasHigh(to, state) || has.HasHigh(from, state))) {
                    put(false, false);  // it is a FormID now
                    return !Holders::Bit(to);
                }
                if (mnemonic == ZYDIS_MNEMONIC_BTS && has.HasHigh(to, state)) {
                    put(false, false);
                    return false;
                }
                const bool constant = two && ValueOf(code, from, state).kind == Value::kConstant;
                if (any({ZYDIS_MNEMONIC_AND, ZYDIS_MNEMONIC_OR, ZYDIS_MNEMONIC_ADD, ZYDIS_MNEMONIC_SUB}) && constant && has.Has(to, state))
                    return false;
                if (any({ZYDIS_MNEMONIC_INC, ZYDIS_MNEMONIC_DEC})) {
                    // Right before a comparison with a constant: to see whether it is an index at all, as FFh is none
                    if (i + 1 < code_.size() && code_[i + 1].in.mnemonic == ZYDIS_MNEMONIC_CMP &&
                        Holders::Bit(code_[i + 1].op[0]) == Holders::Bit(to) && IsConstant(code_[i + 1].op[1]))
                        put(false, has.HasHigh(to, state));
                    return false;
                }
                if (mnemonic == ZYDIS_MNEMONIC_AND && (has.HasIndex(to, state) || has.HasIndex(from, state))) {
                    put(true, false);
                    return false;
                }
                for (const auto& op : Operands(code))
                    if (Reads(op) && has.Has(op, state)) return true;
                for (const auto& op : Operands(code))
                    if (Writes(op)) has.Put(op, state, false, false);
                return false;
            }

            // For CounterRegister: what instructions do with a loop's counter
            struct CounterUses {
                int counter;                     // the register that has it
                std::set<std::int64_t> saved{};  // offsets from rsp where it is saved

                bool IsSave(const Code& code) const {
                    return code.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsMemory(code.op[0]) && RegisterNumber(code.op[0].mem.base) == kRsp &&
                           IsRegister(code.op[1], counter);
                }
                // Loads the counter again from where it was saved
                bool IsRestore(const Code& code) const {
                    const auto& from = code.op[1];
                    return code.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsMemory(from) && RegisterNumber(from.mem.base) == kRsp &&
                           from.mem.index == ZYDIS_REGISTER_NONE && saved.contains(from.mem.disp.value);
                }
                // Puts something else in its register: neither the next number, nor the counter itself
                bool IsEnd(const Code& code) const {
                    const auto mnemonic = code.in.mnemonic;
                    if (mnemonic == ZYDIS_MNEMONIC_INC || (mnemonic == ZYDIS_MNEMONIC_ADD && IsConstant(code.op[1])) || IsRestore(code))
                        return false;
                    const auto& to = code.op[0];
                    return IsRegister(to, counter) && to.size >= 32 && (IsClear(code) || !Reads(to)) && AlwaysWrites(to);
                }
            };
            // The instructions that can run after another. ends: not after one for which this is true; it may be empty
            std::vector<bool> Reached(std::size_t from, const std::function<bool(const Code&)>& ends) const {
                std::vector<bool> seen(code_.size());
                std::vector<std::size_t> todo{from};
                for (bool first = true; !todo.empty(); first = false) {
                    const std::size_t k = todo.back();
                    todo.pop_back();
                    if (k >= code_.size() || seen[k]) continue;
                    const Code& code = code_[k];
                    if (!first) seen[k] = true;
                    if (ends && ends(code)) continue;
                    if (MayJump(code)) todo.append_range(JumpsTo(code));
                    if (!IsJump(code) && !IsReturn(code) && code.in.mnemonic != ZYDIS_MNEMONIC_INT3) todo.push_back(k + 1);
                }
                return seen;
            }
            // For CounterRegister: whether an instruction saves the counter on the stack, at a place that the loop uses for nothing else
            bool IsOwnSlot(const Code& code, int counter, const std::vector<bool>& loop) const {
                const auto& to = code.op[0];
                if (code.in.mnemonic != ZYDIS_MNEMONIC_MOV || !IsMemory(to) || RegisterNumber(to.mem.base) != kRsp ||
                    to.mem.index != ZYDIS_REGISTER_NONE)
                    return false;
                for (std::size_t k = 0; k < code_.size(); ++k) {
                    const Code& one = code_[k];
                    for (std::size_t at = 0; loop[k] && at < Operands(one).size(); ++at) {
                        const auto& op = one.op[at];
                        if (!IsMemory(op) || RegisterNumber(op.mem.base) != kRsp || op.mem.disp.value != to.mem.disp.value) continue;
                        const auto& other = one.op[at ? 0 : 1];
                        if (one.in.mnemonic != ZYDIS_MNEMONIC_MOV || !IsRegister(other, counter)) return false;
                    }
                }
                return true;
            }

            // The steps of the constructor.
            // Marks reads of four bytes, and of the highest byte of these alone: both read one number, maybe a FormID
            void MarkSplitReads() {
                using Address = std::pair<int, std::int64_t>;  // the register and the offset of the number's first byte
                const auto reads = [](const Code& code, int size) -> std::optional<Address> {
                    for (const auto& op : VisibleOperands(code))
                        if (IsMemory(op) && op.size == size && op.mem.index == ZYDIS_REGISTER_NONE && RegisterNumber(op.mem.base) >= 0 &&
                            Reads(op))
                            return Address(RegisterNumber(op.mem.base), op.mem.disp.value - (size == 8 ? 3 : 0));
                    return {};
                };
                std::set<Address> numbers;
                for (const Code& code : code_)
                    if (const auto at = reads(code, 32)) numbers.insert(*at);
                for (Code& code : code_) {
                    if (const auto at = reads(code, 8)) code.splitRead = numbers.contains(*at);
                    if (reads(code, 32))
                        code.splitRead = true;  // also without the byte: a second read of the same place is the same number
                }
            }
            // Marks mov reg, [file + 478h] with four bytes, when the next use of the register is shl reg, 18h
            void MarkWideIndexes() {
                for (std::size_t i = 0; i < code_.size(); ++i) {
                    const auto &to = code_[i].op[0], &from = code_[i].op[1];
                    if (code_[i].in.mnemonic != ZYDIS_MNEMONIC_MOV || !IsRegister(to) || to.size != 32 || !IsMemory(from) ||
                        from.mem.disp.value != kIndexOffset || from.mem.index != ZYDIS_REGISTER_NONE)
                        continue;
                    const int reg = RegisterNumber(to);
                    std::size_t k = i + 1;
                    while (k < code_.size() && k < i + 16 && !Mentions(code_[k], reg)) ++k;
                    code_[i].wideIndex = k < code_.size() && IsShiftLeft(code_[k], 0x18) && RegisterNumber(code_[k].op[0]) == reg;
                }
            }
            // The cases of a switch: mov reg, [table + reg * 4]; add reg, base; jmp reg
            void FindSwitchCases() {
                for (std::size_t i = 0; i < code_.size(); ++i) {
                    if (!IsJump(code_[i]) || !IsRegister(code_[i].op[0])) continue;
                    for (std::size_t k = i; k-- > 0 && k + 9 > i;) {
                        const auto& from = code_[k].op[1];
                        if (!IsMemory(from) || from.mem.scale != 4 || from.size != 32) continue;
                        std::uint32_t table = static_cast<std::uint32_t>(from.mem.disp.value), base = 0;
                        for (std::size_t n = k; !table && n-- > 0 && n + 16 > k;) {  // lea base, [rip + table]
                            const Code& code = code_[n];
                            if (code.in.mnemonic == ZYDIS_MNEMONIC_LEA && code.op[0].reg.value == from.mem.base &&
                                code.op[1].mem.base == ZYDIS_REGISTER_RIP)
                                table = base = static_cast<std::uint32_t>(code.at + code.in.length + code.op[1].mem.disp.value);
                        }
                        for (std::uint32_t n = 0; table && n < 1024; ++n) {
                            const std::uint32_t to = base + image_->Get<std::uint32_t>(std::size_t{table} + 4 * n);
                            if (!at_.contains(to)) break;
                            cases_[code_[i].at].push_back(to);
                        }
                        break;
                    }
                }
            }
            // Runs through the function on all ways until nothing new is found out. States are kept where jumps come in, and at the start
            void FollowAllWays(std::uint32_t root) {
                jumped_.resize(code_.size());
                start_ = at_.contains(root) ? at_[root] : 0;
                std::vector<bool> alone(code_.size());  // only one way leads there: what was known before is out of date then
                for (const Code& code : code_)
                    if (MayJump(code))
                        for (const std::size_t to : JumpsTo(code)) {
                            alone[to] = !jumped_[to] && to && to != start_ && (IsJump(code_[to - 1]) || IsReturn(code_[to - 1]));
                            jumped_[to] = true;
                        }
                std::set<std::size_t> todo;
                const auto go = [&](std::size_t to, const State& state) {
                    if (!states_[to] || (alone[to] && *states_[to] != state))
                        states_[to] = state;
                    else if (alone[to] || !Merge(*states_[to], state, to))
                        return;
                    todo.insert(to);
                };
                State start;
                for (int reg = 0; reg < 16; ++reg) start.regs[reg] = {Value::kOpaque, reg};
                start.regs[kRsp] = {Value::kStack, 0};
                go(start_, start);
                std::size_t steps = 0;
                while (!todo.empty() && steps < 2000000) {
                    std::size_t i = *todo.begin();
                    todo.erase(todo.begin());
                    for (State state = *states_[i];; ++i, ++steps) {
                        const Code& code = code_[i];
                        Execute(code, state);
                        if (MayJump(code))
                            for (const std::size_t to : JumpsTo(code)) go(to, state);
                        if (IsJump(code) || IsReturn(code) || code.in.mnemonic == ZYDIS_MNEMONIC_INT3 || !HasNext(i)) break;
                        if (jumped_[i + 1]) {
                            go(i + 1, state);
                            break;
                        }
                    }
                }
                done_ = todo.empty();
            }
            void NoteTakenAddresses() {
                for (std::size_t i = 0; i < code_.size(); ++i) {
                    if (code_[i].in.mnemonic != ZYDIS_MNEMONIC_LEA) continue;
                    const auto& from = code_[i].op[1].mem;
                    const int base = RegisterNumber(from.base);
                    if (from.index != ZYDIS_REGISTER_NONE || base < 0) continue;
                    if (const State* state = StateBefore(i); state && state->regs[base].kind == Value::kStack)
                        addressTaken_.insert(state->regs[base].id + from.disp.value);
                }
            }
            // Jumps that only run in another version of the game, as they bring that version's offset of a list. When no other jump leads
            // to an instruction, it counts as not jumped to, so that it can be replaced
            void IgnoreOtherVersionsJumps() {
                std::map<std::size_t, bool> only;  // whether all jumps to an instruction are such
                for (std::size_t i = 0; i < code_.size(); ++i) {
                    if (!MayJump(code_[i])) continue;
                    const auto to = at_.find(DirectTarget(code_[i]));
                    if (to == at_.end() || !states_[to->second]) continue;
                    const State* from = StateBefore(i);
                    bool other = !from;
                    for (int reg = 0; from && reg < 16; ++reg) {
                        const Value &with = from->regs[reg], &here = states_[to->second]->regs[reg];
                        other |= with.kind == Value::kConstant && IsListOffset(here) && !IsListOffset(with);
                    }
                    only.emplace(to->second, true).first->second &= other;
                }
                for (const auto& [to, other] : only)
                    if (other) jumped_[to] = false;
            }
            static Value FormIDOf(std::int64_t form) { return form & kForm ? Value{} : Value{Value::kOpaque, form | kForm}; }

            // What holds of a value where two ways meet, by what it is on the one and on the other. None when no rule
            // fits: then it is a new value
            std::optional<Value> Unite(const Value& value, const Value& with) {
                const auto constant = [](const Value& one) { return one.kind == Value::kConstant; };
                // Something of SkyrimVRESL's: on the other way it is not there yet
                if (IsOfVRESL(value) || IsOfVRESL(with)) return IsOfVRESL(value) ? value : with;
                // The offset of a list, and on the other way that of another list, or of the same one in another version of the game: only
                // one of these ways is ever taken. It counts as another version's also when it is not known. That does no harm: what is
                // replaced for a list looks first whether it has the game's data
                if (IsListOffset(value) && (constant(with) || with.kind == Value::kOpaque)) return value;
                if (IsListOffset(with) && (constant(value) || value.kind == Value::kOpaque)) return with;
                // The first byte of a FormID, and 0 for "no FormID"
                if (value.kind == Value::kFirstByte && with == Value{Value::kConstant, 0}) return value;
                if (with.kind == Value::kFirstByte && value == Value{Value::kConstant, 0}) return with;
                // An index, and a constant that says that there is no plugin. Or two indexes, and it is not known whose it is
                const auto several = [](const Value& one) { return one.kind == Value::kOneOfSeveral; };
                const auto index = [](const Value& one) { return one.kind == Value::kIndex; };
                if (several(value) && index(with) && value.id != with.id) mixed_.emplace(value.id, with.id);
                if (several(with) && index(value) && value.id != with.id) mixed_.emplace(with.id, value.id);
                if ((index(value) && constant(with)) || (several(value) && (index(with) || constant(with)))) return value;
                if ((index(with) && constant(value)) || (several(with) && (index(value) || constant(value)))) return with;
                if (index(value) && index(with)) {
                    if (value.id != with.id) mixed_.emplace(std::min(value.id, with.id), std::max(value.id, with.id));
                    return Value{Value::kOneOfSeveral, std::min(value.id, with.id)};
                }
                if (value.kind == Value::kIndexHigh && with.kind == Value::kIndexHigh) {
                    // Marked, so that only putting it together with a number counts, and not what is left in a register by chance
                    const auto one = static_cast<std::uint32_t>(value.id), other = static_cast<std::uint32_t>(with.id);
                    if (one != other) mixed_.emplace(one, other);
                    const bool either = one != other || (value.id | with.id) & kEither;
                    return Value{Value::kIndexHigh, std::min(one, other) | (either ? kEither : 0)};
                }
                // On the other way it is the slot of a light plugin, or something else that has nothing to do with it
                if (value.kind == Value::kIndexHigh || with.kind == Value::kIndexHigh)
                    return value.kind == Value::kIndexHigh ? value : with;
                if (index(value) && with.kind == Value::kSlot) return value;
                if (index(with) && value.kind == Value::kSlot) return with;
                if (AreNumberMasks(value, with)) return Value{Value::kConstant, 0xFFFFFF};
                return std::nullopt;
            }

            // Two ways lead to the instruction `head`. Changes `into`, what is known there, to what holds on both. True when that changed
            // anything. A value that differs, and for which Unite has no rule, becomes a new one that is named after the first place that
            // has it. Places that had the same value on both ways have the same new one.
            bool Merge(State& into, const State& other, std::size_t head) {
                bool changed = false;
                // The places, as they are in ids: those on the stack, and behind them the registers
                const auto slot = [](std::int64_t at) { return 0x1000 + at; };
                const auto reg = [](int number) { return std::int64_t{0xB0000} + number; };
                const auto here = [&](std::int64_t place) {
                    return Value{Value::kOpaque, kMerged | static_cast<std::int64_t>(head) << 20 | ((place + 0x40000) & 0xFFFFF)};
                };
                const auto madeHere = [&](const Value& value) {
                    return value.kind == Value::kOpaque && value.id >> 20 == here(0).id >> 20;
                };
                const auto each = [&](const auto& action) {  // the registers first
                    for (int i = 0; i < 16; ++i) action(into.regs[i], other.regs[i], reg(i));
                    for (auto& [at, value] : into.stack) action(value, other.stack.at(at), slot(at));
                };
                std::erase_if(into.stack, [&](const auto& one) {
                    const bool gone = !other.stack.contains(one.first);
                    changed |= gone;
                    return gone;
                });
                // A value that an earlier meeting here made for several places is divided when these differ now: the place it is named
                // after keeps it, or else the first that has it
                std::map<std::int64_t, Value> stands;
                each([&](const Value& value, const Value& with, std::int64_t place) {
                    if (value == here(place)) stands.emplace(value.id, with);
                });
                each([&](Value& value, const Value& with, std::int64_t place) {
                    if (!madeHere(value) || stands.emplace(value.id, with).first->second == with) return;
                    value = here(place);
                    changed = true;
                });
                std::map<std::pair<std::int64_t, std::int64_t>, Value>
                    made;  // kind and id on the one way and on the other -> the new value
                each([&](Value& value, const Value& with, std::int64_t place) {
                    if (value == with) return;
                    std::optional<Value> now = Unite(value, with);
                    if (!now) {
                        const auto key = std::pair(std::int64_t{value.kind} << 56 ^ value.id, std::int64_t{with.kind} << 56 ^ with.id);
                        now = made.emplace(key, madeHere(value) ? value : here(place)).first->second;
                        // On one way it is the first byte of a FormID
                        if (value.kind == Value::kFirstByte || with.kind == Value::kFirstByte || firstBytes_.contains(value.id) ||
                            firstBytes_.contains(with.id))
                            firstBytes_.insert(now->id);
                    }
                    changed |= *now != value;
                    value = *now;
                });
                return changed;
            }

            // An instruction writes a value to an operand
            static void Write(const Code& code, const ZydisDecodedOperand& op, Value value, State& state) {
                if (IsRegister(op)) {
                    const int reg = RegisterNumber(op);
                    if (reg < 0) return;
                    // The rest of the register stays as it was, so the whole is something new
                    if (op.size < 32 && value.kind != Value::kFirstByte && value.kind != Value::kIndex &&
                        value.kind != Value::kIndexPlus && value.kind != Value::kOneOfSeveral &&
                        !IsFromCaller(value))
                        value = Fresh(code.at);
                    state.regs[reg] = IsHighByte(op.reg.value) ? Fresh(code.at) : value;
                } else if (const auto at = StackAddress(op, state)) {
                    std::erase_if(state.stack, [&](const auto& slot) {
                        return slot.first > *at - 8 && slot.first < *at + op.size / 8 && slot.first != *at;
                    });
                    state.stack[*at] = value;
                }
            }

            // Whether these are FFFh and FFFFFFh: which part of a FormID is the number, for a light plugin and for a full one
            static bool AreNumberMasks(const Value& a, const Value& b) {
                return a.kind == Value::kConstant && b.kind == Value::kConstant &&
                       ((a.id == 0xFFF && b.id == 0xFFFFFF) || (a.id == 0xFFFFFF && b.id == 0xFFF));
            }

            // What two parts of a FormID make when they are added or joined with or. kNone when they are something else
            static Value Combine(std::pair<Value, Value> two) {
                auto [a, b] = two;
                if (b.kind == Value::kIndexHigh || (b.kind == Value::kSlotHigh && a.kind != Value::kIndexHigh)) std::swap(a, b);
                if (a.kind == Value::kIndexHigh && b.kind == Value::kSlotHigh) return a;
                if (b.kind == Value::kIndexMid || b.kind == Value::kIndexSort) std::swap(a, b);
                if ((a.kind == Value::kIndexMid || a.kind == Value::kIndexSort) && b.kind == Value::kSlot) return a;
                if (a.kind == Value::kSlotHigh && (b.kind == Value::kOpaque || b.kind == Value::kLowPart)) return {Value::kLowPart, b.id};
                return {};
            }

            // What a state is after an instruction
            void Execute(const Code& code, State& state) const {
                const auto& op = code.op;
                const auto write = [&](const Value& value) { Write(code, op[0], value, state); };
                const auto two = [&] { return std::pair(ValueOf(code, op[0], state), ValueOf(code, op[1], state)); };
                if (MakesListAddress(code, state)) return write({Value::kFiles, code.at});
                switch (code.in.mnemonic) {
                case ZYDIS_MNEMONIC_MOV:
                case ZYDIS_MNEMONIC_MOVZX:
                case ZYDIS_MNEMONIC_MOVSX:
                case ZYDIS_MNEMONIC_MOVSXD: {
                    Value value = ValueOf(code, op[1], state);
                    if (op[1].size < 32 && value.kind != Value::kFirstByte && value.kind != Value::kIndex &&
                        value.kind != Value::kIndexPlus && value.kind != Value::kSlot && value.kind != Value::kOneOfSeveral &&
                        !IsFromCaller(value))
                        value = Fresh(code.at);
                    if (op[0].size == 64 && value.kind == Value::kNone) value = Fresh(code.at);
                    return write(value);
                }
                case ZYDIS_MNEMONIC_XOR:
                    if (!IsClear(code)) break;
                    return write({Value::kConstant, 0});
                case ZYDIS_MNEMONIC_LEA: return write(AddressMade(code, state));
                case ZYDIS_MNEMONIC_PUSH:
                    if (state.regs[kRsp].kind == Value::kStack) {
                        state.regs[kRsp].id -= 8;
                        state.stack[state.regs[kRsp].id] = ValueOf(code, op[0], state);
                    }
                    return;
                case ZYDIS_MNEMONIC_POP: {
                    if (state.regs[kRsp].kind != Value::kStack) return;
                    const auto found = state.stack.find(state.regs[kRsp].id);
                    const Value value = found == state.stack.end() ? Fresh(code.at) : found->second;
                    state.regs[kRsp].id += 8;
                    return write(value);
                }
                case ZYDIS_MNEMONIC_SHR: {
                    const auto [value, by] = two();
                    const bool top = by == Value{Value::kConstant, 0x18} && op[0].size >= 32 &&
                                     (value.kind == Value::kOpaque || value.kind == Value::kFirstByteHigh);
                    return write(top ? Value{Value::kFirstByte, value.id} : Fresh(code.at));
                }
                case ZYDIS_MNEMONIC_SHL: {
                    const auto [value, by] = two();
                    const auto shifted = [&](Value::Kind from, std::int64_t bits) {
                        return value.kind == from && by == Value{Value::kConstant, bits};
                    };
                    if (shifted(Value::kIndex, 0x18)) return write({Value::kIndexHigh, value.id});
                    if (shifted(Value::kOneOfSeveral, 0x18)) return write({Value::kIndexHigh, value.id | kEither});
                    if (shifted(Value::kIndex, 0x10)) return write({Value::kIndexSort, value.id});
                    if (shifted(Value::kIndex, 0xC)) return write({Value::kIndexMid, value.id});
                    if (shifted(Value::kIndexMid, 0xC)) return write({Value::kIndexHigh, value.id});
                    if (shifted(Value::kSlot, 0xC)) return write({Value::kSlotHigh, value.id});
                    return write(Fresh(code.at));
                }
                case ZYDIS_MNEMONIC_AND: return write(Masked(code, two()));
                case ZYDIS_MNEMONIC_ANDN:
                    if (ValueOf(code, op[1], state).kind == Value::kIndexHigh && ValueOf(code, op[2], state).kind == Value::kOpaque)
                        return write({Value::kLowPart, ValueOf(code, op[2], state).id});
                    break;
                case ZYDIS_MNEMONIC_NOT:  // not (index << 18h) is the mask for a number of this plugin
                    return write(ValueOf(code, op[0], state).kind == Value::kIndexHigh ? Value{Value::kConstant, 0xFFFFFF}
                                                                                       : Fresh(code.at));
                case ZYDIS_MNEMONIC_OR:
                    if (const Value value = Combine(two()); value.kind != Value::kNone) return write(value);
                    if (const auto [value, with] = two(); value.kind == Value::kSlot && with.kind == Value::kConstant) return write(value);
                    break;
                case ZYDIS_MNEMONIC_INC:
                case ZYDIS_MNEMONIC_DEC:
                    if (const Value value = ValueOf(code, op[0], state); value.kind == Value::kIndex)
                        return write({Value::kIndexPlus, value.id});
                    break;
                case ZYDIS_MNEMONIC_ADD:
                case ZYDIS_MNEMONIC_SUB:
                    if (const Value value = Sum(code, two()); value.kind != Value::kNone) return write(value);
                    break;
                case ZYDIS_MNEMONIC_CALL: return ExecuteCall(code, state);
                default: break;
                }
                const bool chooses = code.in.meta.category == ZYDIS_CATEGORY_CMOV;
                if (chooses)
                    if (const Value value = Chosen(two()); value.kind != Value::kNone) return write(value);
                // Any other instruction: what it writes is a new value
                for (const auto& one : Operands(code)) {
                    if (!Writes(one)) continue;
                    if (IsRegister(one, kRsp))
                        state.regs[kRsp] = {};
                    else
                        Write(code, one, chooses ? Value{} : Fresh(code.at), state);
                }
            }
            // What a lea makes
            Value AddressMade(const Code& code, const State& state) const {
                const auto& from = code.op[1].mem;
                const std::int64_t disp = from.disp.value;
                if (vr && from.base == ZYDIS_REGISTER_RIP) {
                    const std::uint32_t place = OwnPlace(code, code.op[1], state);
                    return image_->VRESLAt(place).kind == Value::kExportName ? Value{Value::kExportName} : Value{Value::kOwnAddress, place};
                }
                const int base = RegisterNumber(from.base), index = RegisterNumber(from.index);
                if (base < 0) return Fresh(code.at);
                if (index >= 0) {  // an addition
                    const Value sum = from.scale == 1 ? Combine({state.regs[base], state.regs[index]}) : Value{};
                    return sum.kind != Value::kNone ? sum : Fresh(code.at);
                }
                const Value& value = state.regs[base];
                if (value.kind == Value::kStack) return {Value::kStack, value.id + disp};
                if (!disp) return value;
                if (disp == ListOffsets()[kFullList]) return {Value::kFilesAddress, code.at};
                if (value.kind == Value::kOpaque) {
                    if (disp == kIndexOffset) return {Value::kIndexAddress, code.at};
                    if (disp == kIndexOffset + 2) return {Value::kSlotAddress, code.at};
                    if (disp == 0x14 && !(value.id & (kForm | kInner))) return {Value::kFormIDAddress, value.id};
                }
                return Fresh(code.at);
            }
            // What an and makes of two values
            static Value Masked(const Code& code, const std::pair<Value, Value>& two) {
                const auto& [value, with] = two;
                if (value.kind == Value::kSlot && with == Value{Value::kConstant, 0xFFF}) return value;
                if ((value.kind == Value::kFirstByte || value.kind == Value::kIndex) && with.kind == Value::kConstant &&
                    (with.id & 0xFF) == 0xFF)
                    return value;
                if (code.op[0].size == 32) {
                    if (with.kind == Value::kOpaque && value == Value{Value::kConstant, 0xFFFFFF}) return {Value::kLowPart, with.id};
                    if (value.kind == Value::kOpaque && with.kind == Value::kConstant) {
                        if (with.id == 0xFFFFFF || with.id == 0xFFF) return {Value::kLowPart, value.id};
                        if (static_cast<std::uint32_t>(with.id) == 0xFF000000) return {Value::kFirstByteHigh, value.id};
                    }
                }
                return Fresh(code.at);
            }
            // What an add or a sub makes of two values. kNone: nothing that is known
            static Value Sum(const Code& code, const std::pair<Value, Value>& two) {
                const auto& [value, by] = two;
                const bool adds = code.in.mnemonic == ZYDIS_MNEMONIC_ADD;
                const auto &to = code.op[0], &from = code.op[1];
                if (adds)
                    if (const Value sum = Combine(two); sum.kind != Value::kNone) return sum;
                if (adds && to.size == 64 && IsConstant(from) && from.imm.value.s == ListOffsets()[kFullList] && IsRegister(to) &&
                    RegisterNumber(to) != kRsp)
                    return {Value::kFilesAddress, code.at};
                if (value.kind == Value::kIndex && by.kind == Value::kConstant) return {Value::kIndexPlus, value.id};
                if ((value.kind == Value::kSlot && by.kind == Value::kIndex) || (value.kind == Value::kIndex && by.kind == Value::kSlot))
                    return {Value::kOrder, code.at};
                if (value.kind == Value::kStack && by.kind == Value::kConstant)
                    return {Value::kStack, adds ? value.id + by.id : value.id - by.id};
                return {};
            }
            // What a cmov makes of two values. kNone: nothing that is known
            static Value Chosen(const std::pair<Value, Value>& two) {
                const auto& [value, with] = two;
                if (IsOfVRESL(value) || IsOfVRESL(with)) return IsOfVRESL(value) ? value : with;
                // The offset of a list, or another version's
                if (value.kind == Value::kConstant && with.kind == Value::kConstant && IsListOffset(value) != IsListOffset(with))
                    return IsListOffset(value) ? value : with;
                if (AreNumberMasks(value, with)) return {Value::kConstant, 0xFFFFFF};
                // The first byte of a FormID, or something for a light plugin: what replaces the use of the first looks whether it is that
                if ((value.kind == Value::kFirstByte) != (with.kind == Value::kFirstByte))
                    return value.kind == Value::kFirstByte ? value : with;
                return {};
            }
            void ExecuteCall(const Code& code, State& state) const {
                const Value first = state.regs[kRcx], second = state.regs[kRdx];
                // Called with the same offset of a list twice, one for each version of the game: it chooses
                // between the two, and returns this
                const bool chooses = first == second && IsListOffset(first);
                const Value given = vr ? GivenByCall(code, state) : Value{};
                // The message that asks for SkyrimVRESL's interface: the answer is written to where r8 leads
                const bool asks = vr && second.kind == Value::kConstant && static_cast<std::uint32_t>(second.id) == kVRESLMessage;
                const Value answer = asks ? state.regs[kR8] : Value{};
                // What a call leaves in a register, or writes to the stack, is a value from this instruction. A
                // number for each keeps them apart
                for (const int reg : kArguments)  // it can write where an address leads that it gets
                    if (state.regs[reg].kind == Value::kStack)
                        if (const auto slot = state.stack.find(state.regs[reg].id); slot != state.stack.end())
                            slot->second = Fresh(code.at + 0x20000000 + reg * 0x1000000);
                for (int reg = 0; reg < 16; ++reg)
                    if (IsVolatile(reg) && (!code.stackCheck || reg == kRcx))
                        state.regs[reg] = Fresh(code.at + (reg ? 0x40000000 + reg * 0x1000000 : 0));
                if (chooses) state.regs[kRax] = first;
                if (given.kind != Value::kNone) state.regs[kRax] = given;
                if (answer.kind == Value::kStack) state.stack[answer.id] = {Value::kInterfaceFunction};
            }

            std::vector<Code> code_;
            std::unordered_map<std::uint32_t, std::size_t> at_;
            std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> cases_;  // the cases of a switch, by the address of its jump
            std::vector<std::optional<State>> states_;
            std::size_t start_ = 0;
            std::vector<bool> jumped_;
            std::set<std::pair<std::int64_t, std::int64_t>> mixed_;
            // Ids of values that are the first byte of a FormID on one of two ways
            std::set<std::int64_t> firstBytes_;
            bool done_ = false;
            const Image* image_;
            std::set<std::int64_t> addressTaken_;  // places on the stack whose address is taken by a lea
            mutable State state_{};                // the state before the instruction last_: what StateBefore gives
            mutable std::size_t last_ = static_cast<std::size_t>(-1);
        };

        bool Image::TakesArgument(std::uint32_t function, int reg) const {
            for (int i = 0; i < 4 && function + 5 <= data_.size() && data_[function] == 0xE9; ++i)
                function += 5 + Get<std::uint32_t>(function + 1);
            return function + 5 > data_.size() || Flow(*this, function).TakesArgument(reg);
        }

        bool IsMove(const Code& code) {
            return code.in.mnemonic == ZYDIS_MNEMONIC_MOV || code.in.mnemonic == ZYDIS_MNEMONIC_MOVZX ||
                   code.in.mnemonic == ZYDIS_MNEMONIC_MOVSX;
        }
        Site Unknown(std::uint32_t at, std::uint8_t length, std::string text) {
            Site site{Use::kUnknown, at, length};
            site.text = std::move(text);
            return site;
        }
        void SetUnknown(Site& site, std::string text) {
            site.use = Use::kUnknown;
            site.text = std::move(text);
        }

        // What Examine finds out about a DLL's functions. Next to the sites it has what only a look at other functions can decide
        struct Found {
            // Only functions with the light list and nothing else are examined, for Search::AddLightLists. There every use of a list
            // counts: it is the game's data that is replaced, and what replaces it looks first whether the register has that
            bool lightOnly = false;
            std::vector<Site> sites;
            // By function: a comparison of the first byte of a FormID with something unknown, as text
            std::map<std::uint32_t, std::string> byteCompares;
            // By function and value: numbers taken out of what may be a FormID, or not
            std::map<std::uint32_t, std::map<std::int64_t, std::vector<Site>>> maybeNumbers;
            // Functions that return the index of a plugin that they find by name -> which of the sites reads it
            std::map<std::uint32_t, std::size_t> indexGivers;
            // Functions that take the plugin from the list at a place that the caller gives -> the register it comes in
            std::map<std::uint32_t, int> placeTakers;
            // Functions that find a plugin by an index -> the register it comes in
            std::map<std::uint32_t, int> pluginFinders;
            // By function: what may be the count of a list of plugins, with the value taken for the game's data
            std::map<std::uint32_t, std::vector<std::pair<std::int64_t, Site>>> maybeCounts;
            // Calls of a function that is not known here, with the first byte of a FormID in a register
            struct Hand {
                std::uint32_t root;  // the function that calls
                int reg;             // the register
                std::int64_t id;     // the FormID
                Site site;           // a kHand, for the case that the function called is one of placeTakers
            };
            std::vector<Hand> hands;
        };

        // Whether a function returns its first argument plus what the one function that it calls returns:
        // mov rcx, [rsp + ...]; add rcx, rax; mov rax, rcx
        bool AddsCallResult(const std::vector<Code>& all) {
            if (all.size() > 24 || std::ranges::count_if(all, IsCall) != 1) return false;
            for (std::size_t i = 1; i + 1 < all.size(); ++i) {
                const Code &load = all[i - 1], &add = all[i], &result = all[i + 1];
                if (load.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsRegister(load.op[0], kRcx) && IsMemory(load.op[1]) &&
                    RegisterNumber(load.op[1].mem.base) == kRsp && add.in.mnemonic == ZYDIS_MNEMONIC_ADD && IsRegister(add.op[0], kRcx) &&
                    IsRegister(add.op[1], kRax) && result.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsRegister(result.op[0], kRax) &&
                    IsRegister(result.op[1], kRcx))
                    return true;
            }
            return false;
        }

        // What is done with an index after an instruction has read it. Collected while all instructions of the function are looked at
        struct IndexRead {
            Site site;                 // the instruction that reads it
            std::size_t i;             // the same, as a place in the function's instructions
            std::int64_t plugin = -1;  // the value that is the plugin's TESFile. -1: not known

            // What it is used for. Several can be true
            bool plain = false;     // for something harmless
            bool number = false;    // it is put together with a record's number
            bool owner = false;     // it is compared with the first byte of a FormID
            bool finder = false;    // it is compared with a value that the caller gives: the function looks for a plugin by its index
            bool gives = false;     // the function returns it
            std::string problem{};  // it is used for something that is not understood: what that is

            // For number: the sums
            std::vector<std::size_t> sums{};  // the instructions that put it together with a number
            std::int64_t sumNumber = -1;      // the value of the number in the last of them
            std::vector<Site> joins{};        // those that can be replaced
            bool joinMissed = false;          // there is one that cannot
            std::int64_t lostNumber = -1;     // the value of the number there
            bool either = false;              // the sum has this index or another one, by the way that led there
            bool midShift = false;            // << 0Ch, as the slot of a light plugin
            bool secondShift = false;         // << 0Ch once more. After << 10h: it is compared with another index that is shifted so
            bool highShift = false;           // << 18h
            bool sortShift = false;           // << 10h, to compare plugins by their place in the load order
            bool makesMask = false;           // it is made into the mask that takes this index away from a FormID

            // For owner
            std::int64_t comparedWith = 0;  // the value of the FormID

            // Where it is kept
            std::string stored{};               // the instruction that writes it to memory, as text
            std::vector<std::size_t> stores{};  // all of these instructions
            bool addressGiven = false;          // a function gets the address of a copy
            bool knownName = false;             // it is kept for a plugin whose name is in the function
        };

        // Looks at one function of a DLL, and adds to Found what it does with indexes, FormIDs and the lists of plugins. Run has the steps
        // in their order. Almost all of them go by the values that Flow knows: a register "has" an index, a FormID and so on.
        struct Examination {
            Examination(const Image& image_, std::uint32_t root_, Found& found_, bool lists_)
                : image(image_),
                  root(root_),
                  found(found_),
                  lists(lists_),
                  flow(image_, root_),
                  all(flow.Instructions()),
                  begin(found_.sites.size()) {}

            const Image& image;
            const std::uint32_t root;  // the function
            Found& found;              // gets the results
            const bool lists;          // the function has the offset of an index or a list. False: only something that may be of a FormID
            const Flow flow;
            const std::vector<Code>& all;  // its instructions
            const std::size_t begin;       // the sites in found from here on are this function's

            std::map<std::uint32_t, IndexRead> reads{};  // by the address of the instruction that reads the index
            // Reads where a list of plugins is, or their count. Whether they count is decided at the end
            struct Shown {
                Site site;
                std::int64_t data;  // the value that is taken for the game's data
                bool sure;  // it is the list of full plugins, or its offset is chosen by the game's version. Others only count beside such
            };
            std::vector<Shown> shown{};
            bool asked = false;  // a list is read at a place that the caller gives: then it has to stay the game's own
            // Numbers taken out of what may be a FormID, by instruction: the value, and the site for it
            std::map<std::size_t, std::pair<std::int64_t, Site>> lows{};
            // By value: the first instruction that cuts it to FormID & FFFFFFh, in a register
            std::map<std::int64_t, std::size_t> cuts{};
            std::set<std::int64_t> shorts{};   // values of which the low three digits are taken somewhere
            std::set<std::int64_t> ofFiles{};  // FormIDs as they are in a plugin file: their first byte is a place in the list of masters
            std::set<std::int64_t> plugins{};  // FormIDs whose plugin is taken from the list
            // Reads from any table at the place that the first byte of a value says
            std::vector<std::pair<std::int64_t, Site>> tables{};
            // Reads whose index is put together with a number by the site of another read, see PairMixedReads
            std::set<std::uint32_t> second{};
            std::optional<bool> pluginName{};  // see HasPluginName
            static constexpr const char* kNear = "the list of plugins, near the first byte of a FormID";

            void Run() {
                FindReads();
                for (std::size_t i = 0; i < all.size(); ++i) {
                    const State* before = flow.StateBefore(i);
                    if (!before) continue;
                    const State state = *before;  // a copy, as Flow keeps one state only and the steps ask for others
                    LookAt({i, all[i], state});
                }
                AddShown();
                AddShownByCall();
                AddTables();
                AddNumbers();
                PairMixedReads();
                for (auto& [at, read] : reads) Decide(at, read);
                Finish();
            }

            // An instruction, and what is known before it runs
            struct Here {
                std::size_t i;
                const Code& code;
                const State& state;
            };
            void LookAt(const Here& here) {
                NoteShown(here);
                NoteListAddress(here);
                NoteFileFormID(here);
                NoteMixedPair(here);
                const auto mnemonic = here.code.in.mnemonic;
                if (mnemonic == ZYDIS_MNEMONIC_CMP || mnemonic == ZYDIS_MNEMONIC_TEST) {
                    NoteComparison(here);
                    return;
                }
                NoteSumByLea(here);
                NoteNumber(here);
                NoteUses(here);
                NoteCall(here);
                NoteReturn(here);
                if (vr) NoteListVR(here);
                NoteTable(here);
                NoteListRead(here);
            }

            // ---- What the steps share

            auto Own() const { return found.sites | std::views::drop(begin); }
            // The instructions around one: so many before it, and up to `behind` from it on
            std::span<const Code> Near(std::size_t i, std::size_t before, std::size_t behind) const {
                const std::size_t from = i > before ? i - before : 0;
                return std::span(all).subspan(from, std::min(all.size(), i + behind) - from);
            }
            IndexRead* ReadOf(const Value& value) {
                const auto read = reads.find(static_cast<std::uint32_t>(value.id));
                return read == reads.end() ? nullptr : &read->second;
            }
            // The text whose address an instruction takes. Empty: none
            std::string TextOf(const Code& code) const {
                if (code.in.mnemonic != ZYDIS_MNEMONIC_LEA || code.op[1].mem.base != ZYDIS_REGISTER_RIP) return {};
                return image.String(static_cast<std::uint32_t>(code.at + code.in.length + code.op[1].mem.disp.value));
            }
            // Whether the function has the file name of a plugin. Such a plugin keeps an index of its own
            bool HasPluginName() {
                if (!pluginName)
                    pluginName = std::ranges::any_of(all, [&](const Code& code) {
                        const std::string text = TextOf(code);
                        return text.size() > 4 && (text.ends_with(".esp") || text.ends_with(".esm") || text.ends_with(".esl"));
                    });
                return *pluginName;
            }
            // Whether there is a format for a number of three or six digits near an instruction, as for a
            // record's number in a name or a key
            bool HasDigitsNear(std::size_t i) const {
                return std::ranges::any_of(Near(i, 40, 40), [&](const Code& code) {
                    const std::string text = TextOf(code);
                    if (text.contains('#')) return false;  // a colour
                    return std::ranges::any_of(std::array{"03X}", "03x}", "06X}", "06x}", "%03X", "%03x", "%06X", "%06x", "X}~{", "x}~{"},
                                               [&](const char* digits) { return text.contains(digits); });
                });
            }
            // Fills in where the plugin is for a sum at instruction i: still at hand there, or remembered from where its index was read.
            // file of the site is none when it is neither
            void KeepPlugin(std::size_t i, const IndexRead& read, Site& site) const {
                if (!site.formID || !site.length) return;
                if (read.plugin >= 0) site.file = flow.Locate(i, read.plugin);
                if (site.file || read.site.length < 5 || flow.IsJumpedInto(read.i, read.site.length)) return;
                if (site.at < read.site.at + read.site.length && read.site.at < site.at + site.length) return;  // both need the same bytes
                const auto rise = flow.StackRise(read.i, i);
                if (!rise) return;
                site.rise = *rise;
                site.file = read.site.file;
                site.before = read.site.at;
                site.beforeLength = read.site.length;
                site.once = flow.CanBypass(read.i, i) && !flow.CanBypass(read.i, i, i);
            }

            // ---- Before the instructions one by one

            // Finds the instructions that read a plugin's index, for reads
            void FindReads() {
                for (std::size_t i = 0; i < all.size(); ++i)
                    for (const auto& op : VisibleOperands(all[i])) {
                        if (!IsMemory(op)) continue;
                        const Code& code = all[i];
                        const bool address = code.in.mnemonic == ZYDIS_MNEMONIC_LEA;
                        const int base = RegisterNumber(op.mem.base);
                        const bool list = op.mem.disp.value == ListOffsets()[kFullList] || op.mem.disp.value == ListOffsets()[kLightList];
                        if (list && op.size == 64 && !address && Reads(op) && base >= 0 && base != kRsp && !flow.StateBefore(i)) {
                            found.sites.push_back(Unknown(code.at, code.in.length, "a list of plugins, in code that nothing leads to"));
                            found.sites.back().function = flow.CheckSum();
                        }
                        if (op.mem.disp.value != kIndexOffset || op.mem.index != ZYDIS_REGISTER_NONE) continue;
                        if (op.size != 8 && !code.wideIndex && !address) continue;
                        if (!address && !Reads(op)) continue;
                        const State* state = flow.StateBefore(i);
                        if (!state && Writes(op)) continue;  // data taken for code: no DLL changes an index
                        if (IsOtherObject(i, op, state)) continue;
                        Site site{Use::kUnknown, code.at, code.in.length};
                        site.address = address;
                        site.file = InRegister(base);
                        site.disp = static_cast<std::int32_t>(op.mem.disp.value);
                        IndexRead read{site, i};
                        if (state && state->regs[base].kind == Value::kOpaque) read.plugin = state->regs[base].id;
                        if (!state) read.problem = "in code that nothing leads to";
                        reads.emplace(code.at, std::move(read));
                    }
            }
            // Whether what has something at 478h is no plugin's TESFile
            bool IsOtherObject(std::size_t i, const ZydisDecodedOperand& op, const State* state) const {
                const int base = RegisterNumber(op.mem.base);
                // The last: the stack of the function with the try
                if (base < 0 || base == kRsp || (base == kRbp && image.IsCatchBlock(root))) return true;
                if (state && state->regs[base].kind == Value::kStack) return true;
                // An object of the DLL's own, whose address the function called right before returns
                for (std::size_t before = i; base == kRax && before-- > (i > 3 ? i - 3 : 0);) {
                    const Code& one = all[before];
                    if (IsCall(one)) {
                        if (IsConstant(one.op[0]) && image.GivesOwnAddress(flow.DirectTarget(one))) return true;
                        break;
                    }
                    if (IsRegister(one.op[0], kRax)) break;
                }
                // The same is done with the byte at 480h of it, where a TESFile has none
                const auto beside = [&](const Code& one) {
                    return one.in.mnemonic == all[i].in.mnemonic && std::ranges::any_of(one.op, [&](const ZydisDecodedOperand& other) {
                               return IsMemory(other) && other.size == 8 && other.mem.base == op.mem.base &&
                                      other.mem.index == ZYDIS_REGISTER_NONE && other.mem.disp.value == kIndexOffset + 8;
                           });
                };
                if (std::ranges::any_of(Near(i, 4, 5), beside)) return true;
                // Something is done with the bytes at 479h or 47Ch, which a TESFile does not use
                const auto unused = [&](const Code& one) {
                    return std::ranges::any_of(one.op, [&](const ZydisDecodedOperand& other) {
                        return IsMemory(other) && one.in.mnemonic != ZYDIS_MNEMONIC_LEA && other.mem.base == op.mem.base &&
                               other.mem.index == ZYDIS_REGISTER_NONE &&
                               ((other.mem.disp.value == kIndexOffset + 1 && other.size == 8) || other.mem.disp.value == kIndexOffset + 4);
                    });
                };
                if (std::ranges::any_of(Near(i, 4, 5), unused)) return true;
                // It begins with a std::mutex: locking that compares the count of its owner's locks
                const auto locks = [&](const Code& one) {
                    const ZydisDecodedOperand& count = one.op[0];
                    return one.in.mnemonic == ZYDIS_MNEMONIC_CMP && IsMemory(count) && count.mem.base == op.mem.base &&
                           count.mem.index == ZYDIS_REGISTER_NONE && count.mem.disp.value == 0x4C && IsConstant(one.op[1], 0x7FFFFFFF);
                };
                if (std::ranges::any_of(Near(i, 10, 0), locks)) return true;
                // That byte of it is written nearby: no DLL changes an index
                const auto written = [&](const Code& one) {
                    const ZydisDecodedOperand& to = one.op[0];
                    return IsMemory(to) && Writes(to) && to.size == 8 && to.mem.base == op.mem.base &&
                           to.mem.index == ZYDIS_REGISTER_NONE && to.mem.disp.value == kIndexOffset;
                };
                if (std::ranges::any_of(Near(i, 4, 8), written)) return true;
                // The function's own part of the stack, whose address is put into rbp at the start and stays there
                const auto sets = [](const Code& one) {
                    return one.in.mnemonic == ZYDIS_MNEMONIC_LEA && RegisterNumber(one.op[0]) == kRbp &&
                           RegisterNumber(one.op[1].mem.base) == kRsp;
                };
                const auto changes = [](const Code& one) {
                    return IsRegister(one.op[0], kRbp) && Writes(one.op[0]) && one.in.mnemonic != ZYDIS_MNEMONIC_POP;
                };
                return base == kRbp && std::ranges::any_of(all | std::views::take(20), sets) &&
                       std::ranges::none_of(all | std::views::drop(20), changes);
            }

            // ---- For each instruction: the lists of plugins

            // An instruction that reads where a list of plugins is, or the count of one
            void NoteShown(const Here& here) {
                const auto& [i, code, state] = here;
                for (const auto& op : VisibleOperands(code)) {
                    if (!IsMemory(op)) continue;
                    int data = RegisterNumber(op.mem.base);  // the register with the game's data
                    std::int64_t offset = op.mem.disp.value;
                    if (data >= 0 && state.regs[data].kind == Value::kVRESLLists && op.mem.index == ZYDIS_REGISTER_NONE &&
                        std::ranges::contains(kVRESLOffsets, offset))
                        found.sites.push_back({Use::kList, code.at, code.in.length});
                    if (const int other = RegisterNumber(op.mem.index); other >= 0) {
                        // The offset is in one of the two registers
                        if (data < 0) continue;
                        if (vr && op.mem.scale == 8) {
                            if (state.regs[other].kind == Value::kFirstByte) continue;  // see NoteListVR
                        } else if (op.mem.scale != 1) {
                            continue;
                        } else if (state.regs[data].kind == Value::kConstant) {
                            offset += state.regs[data].id;
                            data = other;
                        } else if (state.regs[other].kind == Value::kConstant) {
                            offset += state.regs[other].id;
                        } else {
                            continue;
                        }
                    }
                    if (data < 0 || data == kRsp || state.regs[data].kind != Value::kOpaque) continue;
                    if (!std::ranges::contains(ListOffsets(), offset)) continue;
                    const bool list = offset == ListOffsets()[kFullList] || offset == ListOffsets()[kLightList];
                    const bool direct = op.mem.disp.value == offset;
                    if (code.in.mnemonic != ZYDIS_MNEMONIC_LEA) {
                        if (!Reads(op) || Writes(op)) continue;
                        if (direct && (list ? op.size != 64 || !IsMove(code) : op.size > 32)) continue;
                        if (offset == ListOffsets()[kLightList] && op.size != 64) continue;
                    }
                    Site site{Use::kShown, code.at};
                    site.byte = offset == ListOffsets()[kFullCount] && op.size == 8;
                    site.skip = code.in.length;
                    site.file = InRegister(data);
                    site.restores = !IsRegister(code.op[0], data) || !Writes(code.op[0]);
                    FindRoomForShown(here, op, offset, site);
                    shown.push_back({site, state.regs[data].id, found.lightOnly || offset == ListOffsets()[kFullList] || !direct});
                }
            }
            // Chooses the bytes to replace for a kShown: at the instruction itself, or else where the offset comes from, or behind it
            void FindRoomForShown(const Here& here, const ZydisDecodedOperand& op, std::int64_t offset, Site& site) const {
                const auto& [i, code, state] = here;
                const int data = site.file.reg;
                flow.FindRoom(i, site);
                // With the jump right after it
                if (!site.length && i + 1 < all.size() && !flow.IsJumpedInto(i, code.in.length + 1U) && IsJump(all[i + 1]) &&
                    code.in.length + all[i + 1].in.length >= 5)
                    if (const std::uint32_t to = flow.DirectTarget(all[i + 1])) {
                        site.length = static_cast<std::uint8_t>(code.in.length + all[i + 1].in.length);
                        site.then = to;
                    }
                const auto chooses = [&](const Code& source, std::int64_t made) {
                    site.at = source.at;
                    site.length = site.skip = 5;
                    site.disp = static_cast<std::int32_t>(made);
                    site.chooses = true;
                    site.restores = false;
                };
                // The offset is what a function returned that chooses it by the game's version: that call is replaced
                for (std::size_t k = i; !site.length && op.mem.disp.value != offset && k-- > 0 && i - k < 8;) {
                    if (flow.IsJumpedInto(k, code.at - all[k].at + 1)) break;
                    if (!IsCall(all[k]) || all[k].in.length != 5) continue;
                    const State* call = flow.StateBefore(k);
                    if (!call || call->regs[kRcx] != call->regs[kRdx]) break;
                    if (call->regs[kRcx] != Value{Value::kConstant, offset - op.mem.disp.value}) break;
                    site.disp = static_cast<std::int32_t>(offset - op.mem.disp.value);
                    site.file = flow.Locate(k, state.regs[data].id);
                    if (!site.file || site.file.form) break;
                    chooses(all[k], offset - op.mem.disp.value);
                }
                // Jumps come in right before it and right after it. Behind it a list can be told from anything
                // else that the register may have
                if (!site.length && IsMove(code) && op.size == 64) flow.FindRoomBehind(i, site);
                // For a count that is not possible. But the instruction before it can be replaced, mov eax, offset, when that is long
                // enough. The jump in between comes with the offset for another version of the game
                if (site.length || !i || op.mem.disp.value || !data) return;
                const Code& made = all[i - 1];
                if (made.in.mnemonic == ZYDIS_MNEMONIC_MOV && made.in.length == 5 && made.op[0].reg.value == ZYDIS_REGISTER_EAX &&
                    IsConstant(made.op[1]) && made.at + 5 == code.at && std::ranges::contains(ListOffsets(), made.op[1].imm.value.s))
                    chooses(made, made.op[1].imm.value.s);
            }
            // The game's data and the offset of the list of full plugins are added
            void NoteListAddress(const Here& here) {
                const auto& [i, code, state] = here;
                const auto &to = code.op[0], &from = code.op[1];
                if (code.in.mnemonic != ZYDIS_MNEMONIC_ADD || !IsRegister(to) || to.size != 64 || RegisterNumber(to) == kRsp) return;
                const bool list = IsConstant(from) ? from.imm.value.s == ListOffsets()[kFullList]
                                                   : IsRegister(from) &&  // one in memory cannot be moved with the instruction
                                                         flow.ValueOf(code, to, state) == Value{Value::kConstant, ListOffsets()[kFullList]} &&
                                                         flow.ValueOf(code, from, state).kind == Value::kOpaque;
                if (!list) return;
                Site site{Use::kShown, code.at};
                site.skip = code.in.length;
                const bool reversed = IsRegister(from);  // the offset is in the first register, and the game's data is added
                site.file = InRegister(RegisterNumber(reversed ? from : to));
                site.restores = reversed;
                flow.FindRoom(i, site);
                shown.push_back({site, 0, true});
            }
            // Skyrim VR has the entries of its list in the game's data itself: mov reg, [data + index * 8 + D78h], or
            // the address of the list first
            void NoteListVR(const Here& here) {
                const auto& [i, code, state] = here;
                std::size_t use = i;
                int index = -1, data = -1;
                if (Flow::MakesListAddress(code, state)) index = flow.IndexRegister(i, RegisterNumber(code.op[0]), &use);
                for (const auto& op : VisibleOperands(code))
                    if (IsMemory(op) && op.mem.scale == 8 && op.mem.disp.value == ListOffsets()[kFullList] && op.size == 64 &&
                        RegisterNumber(op.mem.base) >= 0 && state.regs[RegisterNumber(op.mem.base)].kind != Value::kStack) {
                        index = RegisterNumber(op.mem.index);
                        data = RegisterNumber(op.mem.base);
                    }
                const State* there = index < 0 ? nullptr : flow.StateBefore(use);
                if (!there) return;
                const Value place = there->regs[index];
                const bool given = Flow::IsFromCaller(place);
                if (data >= 0 && IsMove(code) && IsRegister(code.op[0]) && (place.kind == Value::kFirstByte || given)) {
                    Site site{Use::kPosition, code.at, code.in.length, RegisterOf(code.op[0])};
                    site.entry = true;
                    site.handed = given;
                    site.file = InRegister(data);
                    site.disp = static_cast<std::int32_t>(ListOffsets()[kFullList]);
                    site.position = static_cast<std::uint8_t>(index);
                    if (given) {
                        found.placeTakers[root] = static_cast<int>(place.id);
                    } else {
                        plugins.insert(place.id);
                        site.formID = flow.Locate(i, place.id);
                        if (!site.formID) flow.LocateEarlier(i, place.id, site);
                        if (!site.formID) SetUnknown(site, "a place in the list of plugins, from a FormID that is not at hand");
                    }
                    found.sites.push_back(site);
                } else if (place.kind != Value::kConstant && place.kind != Value::kIndex && place.kind != Value::kFirstByte &&
                           !flow.IsLoopCounter(place)) {  // NoteTable sees to a first byte
                    found.sites.push_back(
                        Unknown(code.at, code.in.length, "a place in the list of plugins of which it is not known where it comes from"));
                }
            }
            // Something is taken from a list at the place that the first byte of a FormID says. Of the game's list
            // NoteListRead knows what it is
            void NoteTable(const Here& here) {
                const auto& [i, code, state] = here;
                const auto mnemonic = code.in.mnemonic;
                const auto isTable = [&](const ZydisDecodedOperand& op) {
                    const int base = IsMemory(op) ? RegisterNumber(op.mem.base) : -1,
                              index = IsMemory(op) ? RegisterNumber(op.mem.index) : -1;
                    if (base < 0 || index < 0 || state.regs[index].kind != Value::kFirstByte || state.regs[base].kind == Value::kMasters)
                        return false;
                    if (lists ? op.mem.scale != 8 : !flow.IsOfForm(state.regs[index].id)) return false;
                    // A check sum has several tables with 256 numbers each, one behind the other
                    return std::ranges::none_of(Near(i, 8, 9), [&](const Code& one) {
                        const auto& other = one.op[1].mem;
                        return IsMemory(one.op[1]) && op.mem.scale == 4 && other.scale == 4 && other.base == op.mem.base &&
                               other.disp.value != op.mem.disp.value && op.mem.disp.value % 0x400 == 0 && other.disp.value % 0x400 == 0;
                    });
                };
                if (mnemonic != ZYDIS_MNEMONIC_XOR && mnemonic != ZYDIS_MNEMONIC_LEA && mnemonic != ZYDIS_MNEMONIC_NOP)
                    for (const auto& op : VisibleOperands(code))
                        if (isTable(op) && std::ranges::none_of(Own(), [](const Site& site) { return site.use == Use::kPosition; }))
                            found.sites.push_back(Unknown(code.at, code.in.length,
                                                          "takes something at the place of a FormID's first byte: " + image.Text(code)));

                const auto& from = code.op[1].mem;
                if (!IsMove(code) || !IsMemory(code.op[1]) || RegisterNumber(from.index) < 0 || RegisterNumber(from.base) < 0) return;
                if (state.regs[RegisterNumber(from.base)].kind == Value::kMasters) return;
                for (const auto by : {from.index, from.base})
                    if (const Value& value = state.regs[RegisterNumber(by)]; value.kind == Value::kFirstByte)
                        tables.emplace_back(value.id, Site{Use::kUnknown, code.at, code.in.length});
            }
            // Reads where the list of full plugins is, mov reg, [data + D70h], and takes an entry with that, [reg +
            // index * 8], maybe after a jump
            void NoteListRead(const Here& here) {
                const auto& [i, code, state] = here;
                if (!IsMove(code) || !IsRegister(code.op[0])) return;
                const auto& from = code.op[1];
                const int list = RegisterNumber(code.op[0]);
                if (IsMemory(from) && from.size == 64 && from.mem.disp.value == ListOffsets()[kLightList] && flow.ArgumentForPlace(i, list))
                    asked = true;
                if (flow.ValueOf(code, from, state) != Value{Value::kFiles, code.at}) return;
                Site site{Use::kList, code.at, code.in.length};
                site.to = static_cast<std::uint8_t>(list);
                site.file = InRegister(RegisterNumber(from.mem.base));
                site.disp = static_cast<std::int32_t>(from.mem.disp.value);
                if (from.mem.index != ZYDIS_REGISTER_NONE) {  // the offset of the list is in one of two registers
                    const auto other = static_cast<std::uint8_t>(RegisterNumber(from.mem.index));
                    site.sum = true;
                    site.offset = state.regs[other] == Value{Value::kConstant, ListOffsets()[kFullList]} ? other : site.file.reg;
                    if (site.offset == site.file.reg) site.file.reg = other;
                }
                const auto copyIfNoOffset = [&] {
                    if (site.disp) return;
                    site.copies = true;
                    site.length = flow.MovableLength(i);
                };
                std::size_t use = i;  // the instruction that takes the entry
                const int index = flow.IndexRegister(i, list, &use);
                const State* later = index >= 0 ? flow.StateBefore(use) : nullptr;  // it may be ready only after the list is read
                const Value byte = index >= 0 && state.regs[index].kind == Value::kFirstByte ? state.regs[index]
                                   : later                                                   ? later->regs[index]
                                                                                             : Value{};
                if (byte.kind == Value::kFirstByte) {
                    const std::int64_t formID = byte.id;
                    plugins.insert(formID);
                    site.position = static_cast<std::uint8_t>(index);
                    site.formID = flow.Locate(i, formID);
                    if (!site.formID) flow.LocateEarlier(i, formID, site);
                    copyIfNoOffset();
                    site.use = Use::kPosition;
                    if (!site.formID || !site.length) SetUnknown(site, "a place in the list of plugins, from a FormID that is not at hand");
                } else {
                    // Finish decides: a loop that compares the index of each plugin with the byte is understood where it compares
                    // Not a std::unordered_map's mask, whose buckets are 18h before it: the byte is a part of the key's hash there
                    const auto buckets = [&](const Code& one) {
                        const ZydisDecodedOperand& from = one.op[1];
                        return IsMove(one) && IsMemory(from) && from.mem.base == all[i].op[1].mem.base &&
                               from.mem.disp.value == ListOffsets()[kFullList] - 0x18;
                    };
                    if (index < 0 && std::ranges::none_of(Near(i, 0, 12), buckets) &&
                        std::ranges::any_of(state.regs, [](const Value& value) { return value.kind == Value::kFirstByte; }))
                        site.text = kNear;
                    if (const int reg = flow.ArgumentForPlace(i, list)) {
                        asked = true;
                        found.placeTakers[root] = reg;
                        const Place place = flow.Locate(i, reg);
                        copyIfNoOffset();
                        site.handed = true;
                        site.position = place.reg;
                        site.use = place.kind == Place::kRegister && site.length >= 5 ? Use::kPosition : Use::kUnknown;
                        site.text = "a place in the list of plugins that the caller gives";
                    }
                }
                if (site.use == Use::kList && index >= 0) {
                    const State* there = flow.StateBefore(use);
                    const Value place = there ? there->regs[index] : Value{};
                    if (place.kind != Value::kConstant && place.kind != Value::kIndex && !flow.IsLoopCounter(place) &&
                        all[use].in.mnemonic != ZYDIS_MNEMONIC_LEA)
                        SetUnknown(site,
                                   std::format("a place in the list of plugins of which it is not known where it comes from ({} {:X})",
                                               static_cast<int>(place.kind), place.id));
                }
                if (site.use == Use::kPosition)
                    if (const Code* other = flow.FindOtherUse(i + 1, use, list, index))
                        SetUnknown(site, "a list of plugins that is used at another place too: " + image.Text(*other));
                if (site.use != Use::kList || site.text == kNear) found.sites.push_back(site);
            }

            // ---- For each instruction: FormIDs

            // The first byte of a FormID as a place in a list of strings, which are 20h long: the names of a plugin file's masters. So the
            // FormID is one as it is in that file
            void NoteFileFormID(const Here& here) {
                const auto& [i, code, state] = here;
                if (!IsRegister(code.op[0]) || !IsShiftLeft(code, 5)) return;
                if (const Value value = flow.ValueOf(code, code.op[0], state); value.kind == Value::kFirstByte) ofFiles.insert(value.id);
            }
            // One FormID xor another, and then a look at the first byte: it is 0 when both are of one plugin
            void NoteMixedPair(const Here& here) {
                const auto& [i, code, state] = here;
                const auto &to = code.op[0], &from = code.op[1];
                if (code.in.mnemonic != ZYDIS_MNEMONIC_XOR || !IsRegister(to) || to.size != 32) return;
                const Value one = flow.ValueOf(code, to, state), other = flow.ValueOf(code, from, state);
                if (one.kind != Value::kOpaque || other.kind != Value::kOpaque || one.id == other.id) return;
                if (!flow.IsOfForm(one.id) && !flow.IsOfForm(other.id)) return;
                if (!flow.ChecksFirstByte(i, RegisterNumber(to))) return;
                Site site{Use::kPair, code.at, flow.MovableLength(i)};
                site.lead = code.in.length;
                site.mixes = true;
                site.to = RegisterOf(to);
                flow.LocateBothEarlier(i, one.id, other.id, site);
                const int base = IsMemory(from) ? RegisterNumber(from.mem.base) : -1;
                if (!site.formID && site.length && base >= 0 && base != kRsp && from.mem.index == ZYDIS_REGISTER_NONE) {
                    // The other is read from memory only by this instruction: both are at hand right before it
                    site.formID = InRegister(site.to);
                    site.copies24 = {InMemory(from)};
                    site.before = code.at;
                    site.beforeLength = site.length;
                }
                if (!site.length || !site.formID) SetUnknown(site, "compares two FormIDs: " + image.Text(code));
                found.sites.push_back(site);
            }
            // A FormID that an operand in memory is
            static Place InMemory(const ZydisDecodedOperand& op) {
                Place place = InRegister(RegisterNumber(op.mem.base));
                place.form = true;
                place.inner = static_cast<std::int32_t>(op.mem.disp.value);
                return place;
            }
            // A number is taken out of a FormID: and reg, FFFFFFh or FFFh, or with a register that has the mask
            void NoteNumber(const Here& here) {
                const auto& [i, code, state] = here;
                // andn number, index << 18h, FormID
                if (code.in.mnemonic == ZYDIS_MNEMONIC_ANDN && code.op[0].size == 32 && IsRegister(code.op[1])) {
                    const Value id = flow.ValueOf(code, code.op[2], state);
                    if (flow.ValueOf(code, code.op[1], state).kind != Value::kIndexHigh || id.kind != Value::kOpaque) return;
                    Site site{Use::kOriginal, code.at};
                    flow.FindRoom(i, site, true);
                    site.skip = code.in.length;
                    site.to = RegisterOf(code.op[0]);
                    site.formID = IsMemory(code.op[2]) ? InMemory(code.op[2]) : InRegister(RegisterNumber(code.op[2]));
                    site.mask = RegisterOf(code.op[1]);
                    site.inverse = true;
                    if (!site.length) SetUnknown(site, "takes a record's number out of its FormID: " + image.Text(code));
                    lows.emplace(i, std::pair(id.id, site));
                    return;
                }
                if (code.in.mnemonic != ZYDIS_MNEMONIC_AND || !IsRegister(code.op[0]) || code.op[0].size != 32) return;
                const std::array<Value, 2> value{flow.ValueOf(code, code.op[0], state), flow.ValueOf(code, code.op[1], state)};
                const Value six{Value::kConstant, 0xFFFFFF}, three{Value::kConstant, 0xFFF};
                for (int k = 0; k < 2; ++k)
                    if (value[k].kind == Value::kOpaque && value[1 - k] == three) shorts.insert(value[k].id);
                for (int k = 0; k < 2; ++k) {
                    if (value[k].kind != Value::kOpaque) continue;
                    if (value[1 - k] != six && (value[1 - k] != three || !HasDigitsNear(i))) continue;
                    const auto &from = code.op[k], &mask = code.op[1 - k];
                    Site site{Use::kOriginal, code.at};
                    flow.FindRoom(i, site, true);
                    site.skip = code.in.length;
                    site.to = RegisterOf(code.op[0]);
                    if (!IsMemory(from))
                        site.formID = InRegister(RegisterNumber(from));
                    else if (const int base = RegisterNumber(from.mem.base);
                             base >= 0 && base != kRsp && from.mem.index == ZYDIS_REGISTER_NONE)
                        site.formID = InMemory(from);
                    if (IsRegister(mask))
                        site.mask = RegisterOf(mask);
                    else
                        site.disp = static_cast<std::int32_t>(value[1 - k].id);
                    if (!site.length || !site.formID) SetUnknown(site, "takes a record's number out of its FormID: " + image.Text(code));
                    lows.emplace(i, std::pair(value[k].id, site));
                    if (IsRegister(from) && value[1 - k] == six) cuts.emplace(value[k].id, i);
                }
            }

            // ---- For each instruction: comparisons

            void NoteComparison(const Here& here) {
                const auto& [i, code, state] = here;
                const std::array<Value, 2> value{flow.ValueOf(code, code.op[0], state), flow.ValueOf(code, code.op[1], state)};
                if (NotePair(here, value)) return;
                for (int k = 0; k < 2; ++k) {
                    const Value &one = value[k], &with = value[1 - k];
                    if (one.kind == Value::kFirstByte && code.in.mnemonic == ZYDIS_MNEMONIC_CMP) {
                        // The other is the first byte of a FormID too, but on one of two ways only, as with a number for "no record"
                        if (flow.IsOfForm(one.id) && flow.MayBeFirstByte(with)) {
                            found.sites.push_back(
                                Unknown(code.at, code.in.length, "compares the first bytes of two FormIDs: " + image.Text(code)));
                            continue;
                        }
                        // The other may be an index that was kept
                        if (with.kind != Value::kConstant && with.kind != Value::kIndex) found.byteCompares[root] = image.Text(code);
                    }
                    if ((one.kind == Value::kIndexPlus || one.kind == Value::kIndexHigh) && with.kind != Value::kConstant)
                        if (IndexRead* read = ReadOf(one)) read->problem = "compared: " + image.Text(code);
                    if (one.kind == Value::kIndexSort && with.kind == Value::kIndexSort)
                        if (IndexRead* read = ReadOf(one)) read->secondShift = true;
                    if (one.kind == Value::kIndex)
                        if (IndexRead* read = ReadOf(one)) NoteIndexCompared(here, *read, k, one, with);
                }
            }
            // Compares the first bytes of two FormIDs. Whether it is that
            bool NotePair(const Here& here, const std::array<Value, 2>& value) {
                const auto& [i, code, state] = here;
                const auto& [one, other] = value;
                if (code.in.mnemonic != ZYDIS_MNEMONIC_CMP || one.kind != other.kind || one.id == other.id) return false;
                if (one.kind != Value::kFirstByte && one.kind != Value::kFirstByteHigh) return false;
                // Beside comparisons of the two bytes before it the question is whether it is the same number, whosever that is
                const auto comparesByte = [&](int before) {
                    const auto& op = code.op[0];
                    return IsMemory(op) && op.size == 8 && std::ranges::any_of(Near(i, 12, 12), [&](const Code& beside) {
                               return beside.in.mnemonic == ZYDIS_MNEMONIC_CMP && IsMemory(beside.op[0]) && beside.op[0].size == 8 &&
                                      beside.op[0].mem.base == op.mem.base && beside.op[0].mem.disp.value == op.mem.disp.value - before;
                           });
                };
                if (comparesByte(1) && comparesByte(2)) return false;
                Site site{Use::kPair, code.at};
                flow.FindRoom(i, site, true);
                site.skip = code.in.length;
                site.to = RegisterOf(code.op[0]);
                site.position = RegisterOf(code.op[1]);
                site.byte = code.op[0].size == 8;
                site.formID = flow.Locate(i, one.id);
                if (const Place place = flow.Locate(i, other.id)) site.copies24 = {place};
                if (!site.formID || site.copies24.empty()) {
                    site.formID = {};
                    site.copies24.clear();
                    flow.LocateBothEarlier(i, one.id, other.id, site);
                }
                const auto whole = [](const ZydisDecodedOperand& op) { return IsRegister(op) && !IsHighByte(op.reg.value); };
                if (!whole(code.op[0]) || !whole(code.op[1]) || !site.length || !site.formID)
                    SetUnknown(site, "compares the first bytes of two FormIDs: " + image.Text(code));
                // Both are of forms or a caller's. When only one is known to be a FormID, it counts if it can be replaced
                const auto known = [&](const Value& it) { return flow.IsOfForm(it.id) || (it.id > 0 && it.id < 16); };
                const bool sure = known(one) && known(other);
                const bool likely = site.use == Use::kPair && (flow.IsOfForm(one.id) || flow.IsOfForm(other.id));
                if ((sure || likely) && flow.IsEqualityTest(i)) found.sites.push_back(site);
                return true;
            }
            // An index, operand k of the instruction, is compared with something
            void NoteIndexCompared(const Here& here, IndexRead& read, int k, const Value& index, const Value& with) {
                const Code& code = here.code;
                if (with.kind == Value::kConstant || with == index) {
                    read.plain = true;
                } else if (with.kind == Value::kFirstByte) {
                    Place id = flow.Locate(read.i, with.id);
                    if (!id) {
                        flow.LocateEarlier(read.i, with.id, read.site);
                        id = read.site.formID;
                    }
                    const auto& other = code.op[1 - k];
                    const bool direct = code.at == read.site.at;  // cmp with the index in memory
                    if (!id || (direct && !IsRegister(other))) {
                        read.problem = "compared with a FormID that is not at hand: " + image.Text(code);
                        return;
                    }
                    if (const std::int64_t last = std::exchange(read.comparedWith, with.id); last && last != with.id)
                        read.problem = "compared with two FormIDs: " + image.Text(code);
                    read.owner = true;
                    read.site.formID = id;
                    if (direct) {
                        read.site.compares = true;
                        read.site.swapped = k == 1;
                        read.site.to = RegisterOf(other);
                        read.site.high = IsHighByte(other.reg.value);
                    }
                } else if (Flow::IsFromCaller(with)) {
                    read.finder = true;
                    found.pluginFinders[root] = static_cast<int>(with.id);
                } else {
                    read.problem = "compared: " + image.Text(code);
                }
            }

            // ---- For each instruction: an index is put together with a number

            // The site for a sum. The register with the number is changed before it, so the plugin has to be known there. Else the
            // number is changed where the index is read, when it is at hand there. k: which operand has the index; number: the operand
            // with the number; with: its value
            void AddJoin(const Here& here, IndexRead& read, std::size_t k, const ZydisDecodedOperand& number, const Value& with) {
                const auto& [i, code, state] = here;
                Site site{Use::kJoin, code.at};
                site.to = RegisterOf(code.op[k]);
                if (IsRegister(number))
                    site.formID = InRegister(RegisterNumber(number));
                else if (site.formID = flow.StackPlace(i, number); site.formID && !Writes(number))
                    site.sumLength = code.in.length;
                read.sums.push_back(i);
                read.sumNumber = with.kind == Value::kNone ? -1 : with.id;
                AddJoinSite(here, read, site);
                if (!site.file) read.lostNumber = with.id;
                if (with.kind == Value::kNone) return;  // one of several numbers: there is no place where it is at hand earlier
                if (read.site.formID || flow.RunsAgain(read.i, with.id)) return;
                std::vector<Place> places = flow.LocateAll(read.i, with.id);
                if (places.empty())
                    if (const Place place = flow.LocateOperand(read.i, i, number)) places.push_back(place);
                if (places.empty()) return;
                read.site.formID = places[0];
                read.site.copies24.assign(places.begin() + 1, places.end());
            }
            // Fills in the rest of a site for a sum, and adds it to the read's joins when the plugin is known there
            void AddJoinSite(const Here& here, IndexRead& read, Site& site) const {
                const auto& [i, code, state] = here;
                flow.FindRoom(i, site, true);
                if (site.formID.kind == Place::kRegister && RegisterNumber(code.op[0]) != site.formID.reg &&
                    flow.IsRegisterLive(i + 1, site.formID.reg))
                    site.sumLength = code.in.length;
                KeepPlugin(i, read, site);
                if (site.file)
                    read.joins.push_back(site);
                else
                    read.joinMissed = true;
            }
            // The same with a number that is a constant. to: the register that gets the FormID
            void AddFixedJoin(const Here& here, IndexRead& read, int to) const {
                Site site{Use::kJoin, here.code.at};
                site.fixed = true;
                site.skip = here.code.in.length;
                site.to = static_cast<std::uint8_t>(to);
                site.formID = InRegister(to);
                flow.FindRoom(here.i, site);
                KeepPlugin(here.i, read, site);
                if (site.file.kind == Place::kRegister && !site.before && site.file.reg == site.to)
                    site.file = {};  // overwritten by the sum
                if (site.file)
                    read.joins.push_back(site);
                else
                    read.joinMissed = true;
            }
            // lea reg, [index + number], with the index shifted up
            void NoteSumByLea(const Here& here) {
                const auto& [i, code, state] = here;
                const auto& from = code.op[1].mem;
                if (code.in.mnemonic != ZYDIS_MNEMONIC_LEA || RegisterNumber(from.base) < 0) return;
                if (from.index == ZYDIS_REGISTER_NONE) {
                    const Value& value = state.regs[RegisterNumber(from.base)];
                    if (from.disp.value <= 0 || from.disp.value > 0xFFFFFF || value.kind != Value::kIndexHigh) return;
                    if (IndexRead* read = ReadOf(value)) {
                        read->number = true;
                        read->either |= flow.IsEitherIndex(value.id);
                        AddFixedJoin(here, *read, RegisterNumber(code.op[0]));
                    }
                    return;
                }
                if (from.scale != 1) return;
                const std::array<int, 2> regs{RegisterNumber(from.base), RegisterNumber(from.index)};
                for (int k = 0; k < 2; ++k) {
                    const Value &index = state.regs[regs[k]], &with = state.regs[regs[1 - k]];
                    if (index.kind != Value::kIndexHigh || (with.kind != Value::kOpaque && with.kind != Value::kLowPart)) continue;
                    IndexRead* read = ReadOf(index);
                    if (!read) continue;
                    read->number = true;
                    read->either |= flow.IsEitherIndex(index.id);
                    Site site{Use::kJoin, code.at};
                    site.to = static_cast<std::uint8_t>(regs[k]);
                    site.formID = InRegister(regs[1 - k]);
                    AddJoinSite(here, *read, site);
                }
            }

            // ---- For each instruction: anything else that is done with an index

            void NoteUses(const Here& here) {
                const auto& [i, code, state] = here;
                if (code.in.mnemonic == ZYDIS_MNEMONIC_BTS && IsRegister(code.op[0]) && IsConstant(code.op[1]) && code.op[1].imm.value.u < 24)
                    if (const Value value = flow.ValueOf(code, code.op[0], state); value.kind == Value::kIndexHigh)
                        if (IndexRead* read = ReadOf(value)) {
                            read->number = true;
                            read->either |= flow.IsEitherIndex(value.id);
                            AddFixedJoin(here, *read, RegisterNumber(code.op[0]));
                        }
                const auto mnemonic = code.in.mnemonic;
                const bool adds = mnemonic == ZYDIS_MNEMONIC_OR || mnemonic == ZYDIS_MNEMONIC_ADD;
                for (std::size_t k = 0; k < VisibleOperands(code).size(); ++k) {
                    const auto& op = code.op[k];
                    if (IsMemory(op)) continue;
                    const Value value = flow.ValueOf(code, op, state);
                    IndexRead* read = IsIndex(value) ? ReadOf(value) : nullptr;
                    if (!read) continue;
                    if ((value.kind == Value::kIndexHigh || value.kind == Value::kIndexMid) && adds) {
                        const auto& number = code.op[k ? 0 : 1];
                        const Value with = flow.ValueOf(code, number, state);
                        read->number = true;
                        read->either |= flow.IsEitherIndex(value.id);
                        if (with == Value{Value::kConstant, 0xFFFFFF})
                            read->problem = "the last FormID with an index: " + image.Text(code);
                        else if (with.kind == Value::kConstant && with.id > 0 && with.id < 0xFFFFFF && IsRegister(code.op[0]))
                            AddFixedJoin(here, *read, RegisterNumber(code.op[0]));
                        // kNone: one of several numbers, such as one that was made with one of two masks
                        if (with.kind == Value::kOpaque || with.kind == Value::kLowPart || with.kind == Value::kNone)
                            AddJoin(here, *read, k, number, with);
                    }
                    if (value.kind == Value::kIndexHigh &&
                        (mnemonic == ZYDIS_MNEMONIC_NOT || (mnemonic == ZYDIS_MNEMONIC_ANDN && k == 1)))
                        read->makesMask = true;
                    if (value.kind == Value::kIndexMid && mnemonic == ZYDIS_MNEMONIC_SHL) read->secondShift = true;
                    if (value.kind == Value::kOneOfSeveral && Reads(op)) {
                        const bool stored = IsMove(code) && k == 1 && IsMemory(code.op[0]) && RegisterNumber(code.op[0].mem.base) != kRsp;
                        if (IsShiftLeft(code, 0x18))
                            read->highShift = read->number = true;
                        else if (mnemonic == ZYDIS_MNEMONIC_SHL || stored)
                            read->problem = "one of several plugins' indexes: " + image.Text(code);
                    }
                    if (value.kind == Value::kIndex && Reads(op)) NoteIndexUse(here, *read, k);
                }
            }
            // Whether a value is an index or made of one, so that its id says which instruction read it
            static bool IsIndex(const Value& value) {
                return value.kind == Value::kIndex || value.kind == Value::kIndexHigh || value.kind == Value::kIndexMid ||
                       value.kind == Value::kOneOfSeveral;
            }
            // An instruction reads an index, as it is, from its operand k. Comparisons are not among these
            void NoteIndexUse(const Here& here, IndexRead& read, std::size_t k) {
                const auto& [i, code, state] = here;
                const auto mnemonic = code.in.mnemonic;
                const auto& to = code.op[0];
                if (IsShiftLeft(code, 0x18)) {
                    read.highShift = read.number = true;
                } else if (IsShiftLeft(code, 0xC)) {  // a slot is added then, and both shifted once more
                    read.midShift = read.number = true;
                } else if (IsShiftLeft(code, 0x10)) {
                    read.plain = read.sortShift = true;
                } else if (mnemonic == ZYDIS_MNEMONIC_INC || mnemonic == ZYDIS_MNEMONIC_DEC ||
                           ((mnemonic == ZYDIS_MNEMONIC_ADD || mnemonic == ZYDIS_MNEMONIC_SUB) && k == 0 && IsConstant(code.op[1]))) {
                    // Decided by what is done with the result, a kIndexPlus
                } else if (mnemonic == ZYDIS_MNEMONIC_OR && to.size == 16) {
                    read.gives = true;  // std::optional<std::uint8_t>: 100h says that it has a value
                } else if (mnemonic == ZYDIS_MNEMONIC_ADD && flow.ValueOf(code, code.op[1 - k], state).kind == Value::kSlot) {
                    read.plain = true;
                } else if (IsMove(code) && IsRegister(to)) {
                    // Decided by what is done with the copy
                } else if (IsMove(code) && RegisterNumber(to.mem.base) >= 0 &&
                           state.regs[RegisterNumber(to.mem.base)].kind == Value::kStack) {
                    read.stored = image.Text(code);
                    read.stores.push_back(i);
                } else if ((IsMove(code) || mnemonic == ZYDIS_MNEMONIC_XCHG) && IsMemory(to) && RegisterNumber(to.mem.base) != kRsp &&
                           HasPluginName() && !flow.RunsAgain(i, 0)) {
                    read.plain = read.knownName = true;
                } else if (flow.IsFieldCopy(code)) {
                    read.plain = true;
                } else if (mnemonic != ZYDIS_MNEMONIC_XOR || to.reg.value != code.op[1].reg.value) {
                    read.problem = "used: " + image.Text(code);
                }
            }
            // What the registers for arguments have at a call
            void NoteCall(const Here& here) {
                const auto& [i, code, state] = here;
                const std::uint32_t target = flow.DirectTarget(code);
                const bool unknown = !target && (IsCall(code) || IsJump(code));
                if (IsCall(code))
                    for (const int reg : kArguments) {  // the address of an index that is on the stack
                        if (state.regs[reg].kind != Value::kStack) continue;
                        const auto slot = state.stack.find(state.regs[reg].id);
                        if (slot == state.stack.end() || slot->second.kind != Value::kIndex) continue;
                        if (IndexRead* read = ReadOf(slot->second)) read->addressGiven = true;
                    }
                if (IsCall(code) || unknown)
                    for (const int reg : kArguments) {
                        IndexRead* read = state.regs[reg].kind == Value::kIndex ? ReadOf(state.regs[reg]) : nullptr;
                        if (!read) continue;
                        // Often the index is only left there: when the function called does not use that register, or when that function is
                        // not known and the index went into a FormID before
                        if (target ? image.TakesArgument(target, reg) : !read->number) read->problem = "given on: " + image.Text(code);
                    }
                if (IsCall(code) && unknown)
                    for (const int reg : kArguments) {
                        if (state.regs[reg].kind != Value::kFirstByte) continue;
                        const std::int64_t formID = state.regs[reg].id;
                        Site site{Use::kHand, code.at};
                        flow.LocateEarlier(i, formID, site);
                        site.at = std::exchange(site.before, 0);
                        site.length = std::exchange(site.beforeLength, std::uint8_t{});
                        found.hands.push_back({root, reg, formID, site});
                    }
            }
            void NoteReturn(const Here& here) {
                const Value& result = here.state.regs[kRax];
                if (here.code.in.mnemonic != ZYDIS_MNEMONIC_RET) return;
                if (result.kind != Value::kIndex && result.kind != Value::kOneOfSeveral) return;
                if (IndexRead* read = ReadOf(result)) read->plain = read->gives = true;
            }

            // ---- After all instructions

            // Decides which of the reads of lists and counts are changed
            void AddShown() {
                // A function that takes plugins from the list by a FormID, or by a place that the caller gives, needs the game's own list
                if (std::ranges::any_of(Own(), [](const Site& site) { return site.use == Use::kPosition; })) return;
                for (const Shown& one : shown) {
                    const bool sure =
                        std::ranges::any_of(shown, [&](const Shown& other) { return other.sure && (one.sure || other.data == one.data); });
                    const bool twice = one.site.length && one.site.chooses && std::ranges::any_of(Own(), [&](const Site& site) {
                                           return site.use == Use::kShown && site.at == one.site.at;
                                       });
                    if (!asked && sure && !twice)
                        found.sites.push_back(one.site);
                    else
                        found.maybeCounts[root].emplace_back(one.data, one.site);
                }
            }
            // The offset of a list is passed with the game's data to a function that adds the two, as in builds without optimization
            void AddShownByCall() {
                for (std::size_t i = 0; i < all.size(); ++i) {
                    const Code& code = all[i];
                    if (code.in.mnemonic != ZYDIS_MNEMONIC_MOV || !IsRegister(code.op[0]) || !IsConstant(code.op[1])) continue;
                    const std::int64_t offset = code.op[1].imm.value.s;
                    if (offset != ListOffsets()[kFullList] && offset != ListOffsets()[kLightList]) continue;
                    if (const int reg = RegisterNumber(code.op[0]); reg != kRdx && reg != kR8) continue;
                    const auto next = Near(i, 0, 6);
                    const auto call = std::ranges::find_if(next, IsCall);
                    if (call == next.end() || call->in.length != 5) continue;
                    auto called = image.Decode(flow.DirectTarget(*call));
                    if (!called.empty() && called[0].in.mnemonic == ZYDIS_MNEMONIC_JMP) called = image.Decode(flow.DirectTarget(called[0]));
                    if (!AddsCallResult(called)) continue;
                    Site site{Use::kShown, call->at, call->in.length};
                    site.file = InRegister(kRcx);
                    site.target = flow.DirectTarget(*call);
                    site.given = true;
                    if (std::ranges::none_of(found.sites, [&](const Site& other) { return other.at == site.at; }))
                        found.sites.push_back(site);
                }
            }
            // A table of the DLL's own by a first byte, when a number is taken out of the same value: so it is a
            // FormID, and the byte an index
            void AddTables() {
                for (auto& [id, site] : tables) {
                    if (std::ranges::none_of(lows, [&](const auto& low) { return low.second.first == id; })) continue;
                    if (std::ranges::any_of(Own(), [&](const Site& other) { return other.at == site.at || other.use == Use::kPosition; }))
                        continue;
                    site.text = "takes something at the place of a first byte that a number belongs to";
                    found.sites.push_back(site);
                }
            }

            // Decides which of the numbers in lows are taken out of a FormID. The others go to maybeNumbers, as a caller or a function
            // called may still tell. A number that only may be a FormID can be changed without harm when it comes out of a file: only those
            // that the map gave are changed, and no number in a file has a shared index
            void AddNumbers() {
                // RaceMenu: colours of tints
                if (!lows.empty() && std::ranges::contains(std::array{0xAC9091ACu, 0x2BDF9209u, 0x7290D0E2u, 0xE8212201u}, flow.CheckSum()))
                    lows.clear();
                const auto masks = [](const auto& one) { return one.second.makesMask; };
                const bool writesName = WritesPluginName();
                for (auto& [i, low] : lows) {
                    auto& [id, site] = low;
                    const bool chosen = site.mask != 0xFF;           // the mask is in a register
                    if (!chosen && IsOnlyReckonedWith(i)) continue;  // with a chosen mask it is a number as settings have it
                    if (writesName && !flow.IsOfForm(id) && ofFiles.contains(id)) continue;
                    // A mask that is made of a plugin's index is for the records of plugins, wherever the FormID comes from
                    const auto count = chosen ? std::ranges::count_if(reads, masks) : 0;
                    site.files = count > 0;
                    if (count == 1)  // else it is not known whose index
                        if (const IndexRead& read = std::ranges::find_if(reads, masks)->second; read.plugin >= 0)
                            site.file = flow.Locate(i, read.plugin);
                    const bool byMask = IsMaskChosenNear(i) && (chosen || shorts.contains(id));
                    const bool byText = !PutsTogether() && HasDigitsNear(i);
                    const bool known = flow.IsOfForm(id) || plugins.contains(id) || (id > 0 && id < 16 && writesName);
                    if (count > 0 || ((byMask || byText) && (!IsJoinedAgain(i) || IsForPluginFile(i))) || known)
                        found.sites.push_back(site);
                    else
                        found.maybeNumbers[root][id].push_back(site);
                }
            }
            // Whether the function puts an index together with a number
            bool PutsTogether() const {
                return std::ranges::any_of(reads, [](const auto& one) { return one.second.number; });
            }
            // Whether the function takes the address of a plugin's name, file + 58h, and puts no FormID together. Then a value that it is
            // called with, and takes a number out of, is a FormID that it writes as name and number
            bool WritesPluginName() const {
                return !PutsTogether() && std::ranges::any_of(all, [](const Code& code) {
                    const auto& from = code.op[1].mem;
                    return code.in.mnemonic == ZYDIS_MNEMONIC_LEA && from.disp.value == 0x58 && RegisterNumber(from.base) >= 0 &&
                           RegisterNumber(from.base) != kRsp && from.index == ZYDIS_REGISTER_NONE;
                });
            }
            // Whether the function chooses near an instruction between the mask for a light plugin's records and the one for
            // others. Only a FormID is cut so
            bool IsMaskChosenNear(std::size_t i) const {
                return !PutsTogether() && std::ranges::any_of(Near(i, 40, 40), [](const Code& code) {
                    return std::ranges::any_of(VisibleOperands(code), [](const auto& op) {
                        const std::uint64_t value = IsConstant(op) ? op.imm.value.u & 0xFFFFFFFF : 0;
                        return value == 0xFFF || value == 0xFE000000;
                    });
                });
            }
            // Whether something is added right after a number was cut out at instruction `cut`: that makes a FormID out of a saved one
            bool IsJoinedAgain(std::size_t cut) const {
                const int reg = RegisterNumber(all[cut].op[0]);
                for (const Code& code : Near(cut + 1, 0, 8)) {
                    const auto mnemonic = code.in.mnemonic;
                    if ((mnemonic == ZYDIS_MNEMONIC_OR || mnemonic == ZYDIS_MNEMONIC_ADD) && !IsConstant(code.op[1]) &&
                        (IsRegister(code.op[0], reg) || IsRegister(code.op[1], reg)))
                        return true;
                    if (mnemonic == ZYDIS_MNEMONIC_LEA && code.op[1].mem.index != ZYDIS_REGISTER_NONE &&
                        (RegisterNumber(code.op[1].mem.base) == reg || RegisterNumber(code.op[1].mem.index) == reg))
                        return true;
                    if (mnemonic == ZYDIS_MNEMONIC_MOV && IsRegister(code.op[0], reg)) return false;
                }
                return false;
            }
            // Whether the mask near an instruction is chosen by a plugin's light flag, in a function that has no index. What is added then
            // is the place of a master in a plugin file that the DLL writes, and that file needs the number that the record has in its own
            bool IsForPluginFile(std::size_t i) const {
                return IsMaskChosenNear(i) && std::ranges::any_of(Near(i, 40, 40), [](const Code& code) {
                           const auto &flags = code.op[0], &bit = code.op[1];
                           if (code.in.mnemonic != ZYDIS_MNEMONIC_TEST || !IsMemory(flags)) return false;
                           return (flags.mem.disp.value == 0x438 && IsConstant(bit, 0x200)) ||
                                  (flags.mem.disp.value == 0x439 && IsConstant(bit, 2));
                       });
            }
            // Whether a number, cut out at instruction `cut`, is only multiplied and so on, as for a place in a hash table. It stays then,
            // as what else asks that table must come to the same place. A number that is also compared, or kept, is a key
            bool IsOnlyReckonedWith(std::size_t cut) const {
                const int reg = RegisterNumber(all[cut].op[0]);
                bool multiplied = false;
                for (std::size_t k = cut + 1; k < std::min<std::size_t>(all.size(), cut + 12); ++k) {
                    const Code& code = all[k];
                    const auto mnemonic = code.in.mnemonic;
                    if (MayJump(code) || IsCall(code) || IsReturn(code)) return multiplied && !flow.IsRegisterLive(k, reg);
                    const bool read = std::ranges::any_of(Operands(code), [&](const auto& op) { return IsRegister(op, reg) && Reads(op); });
                    const bool written =
                        std::ranges::any_of(Operands(code), [&](const auto& op) { return IsRegister(op, reg) && Writes(op); });
                    const bool now = mnemonic == ZYDIS_MNEMONIC_MUL || mnemonic == ZYDIS_MNEMONIC_IMUL || mnemonic == ZYDIS_MNEMONIC_DIV;
                    if (read && !now && mnemonic != ZYDIS_MNEMONIC_SUB && mnemonic != ZYDIS_MNEMONIC_SHR) return false;
                    multiplied |= now && read;
                    if (written) return multiplied;  // the number is gone
                }
                return false;
            }

            // Two reads of different plugins' indexes meet before one sum with a number that is at hand at both reads: it is changed there
            bool ChangeNumberAtReads(IndexRead& read, IndexRead& also) const {
                if (read.sums.size() != 1 || read.sumNumber < 0 || !(also.sums.empty() || also.sums == read.sums)) return false;
                // One read on the way to the other: the number would be changed twice, or by the map of a plugin whose index is not used
                if (flow.RunsAgain(read.i, read.sumNumber, also.i) || flow.RunsAgain(also.i, read.sumNumber, read.i)) return false;
                // A third read that meets them: it would stay as it is
                const std::int64_t at = all[read.i].at, with = all[also.i].at;
                for (const auto& [a, b] : flow.MixedIndexes())
                    if ((a == at || a == with || b == at || b == with) && !(a == at && b == with) && !(a == with && b == at))
                        return false;
                // A sum of its own, as with a constant: its site would be lost
                if (read.joins.size() + read.joinMissed != 1 || (also.sums.empty() && (!also.joins.empty() || also.joinMissed))) return false;
                for (IndexRead* one : {&read, &also})
                    if (flow.RunsAgain(one->i, read.sumNumber) || flow.LocateAll(one->i, read.sumNumber).empty()) return false;
                for (IndexRead* one : {&read, &also}) {
                    const std::vector<Place> places = flow.LocateAll(one->i, read.sumNumber);
                    one->site.formID = places[0];
                    one->site.copies24.assign(places.begin() + 1, places.end());
                    one->joins.clear();
                    one->joinMissed = one->number = true;
                    one->sums = read.sums;
                }
                return true;
            }
            // Two reads whose indexes meet before the sum with a number: the sum does not know which one it has. One site for it is enough
            // when the plugin is in the same register for both. Then the other read needs nothing
            void PairMixedReads() {
                for (const auto& [one, other] : flow.MixedIndexes())
                    for (const auto& [at, with] : {std::pair{one, other}, std::pair{other, one}}) {
                        IndexRead *read = ReadOf({Value::kIndex, at}), *also = ReadOf({Value::kIndex, with});
                        if (!read || !also || !read->either || (read->joins.empty() && !read->joinMissed)) continue;
                        const bool earlier = std::ranges::any_of(read->joins, [](const Site& join) { return join.before != 0; });
                        if (earlier || read->plugin < 0 || read->plugin != also->plugin) {
                            if (!ChangeNumberAtReads(*read, *also))
                                read->problem = also->problem = "one of two plugins' indexes, put together with a number";
                        }
                        else if (also->joins.empty() && !read->joinMissed)
                            second.insert(static_cast<std::uint32_t>(with));
                    }
            }

            // Decides what kind of use the read of an index is, at address `at`, and adds the site
            void Decide(std::uint32_t at, IndexRead& read) {
                Site& site = read.site;
                const Code& code = all[read.i];
                const bool loads = !site.compares && IsRegister(code.op[0]);
                if (loads) {
                    site.to = RegisterOf(code.op[0]);
                    site.byte = code.op[0].size < 32;
                    site.high = IsHighByte(code.op[0].reg.value);
                }
                if (read.sortShift && !read.secondShift && read.problem.empty())
                    read.problem = "<< 10h, and not compared with another plugin's";
                if (!read.problem.empty())
                    SetUnknown(site, read.problem);
                else
                    site.use = read.owner ? Use::kOwner : read.finder ? Use::kList : read.number ? Use::kNumber : Use::kPlain;
                CheckWhereItGoes(read);
                if (site.use == Use::kList) CheckFinder(site);
                site.gives |= read.knownName;
                if (read.gives && site.use == Use::kPlain) {
                    found.indexGivers[root] = found.sites.size();
                    site.function = flow.CheckSum();
                }
                if (read.owner && (read.number || read.finder)) SetUnknown(site, "both compared with a FormID and used otherwise");
                JoinAtCut(read);
                if (site.use == Use::kNumber && !read.joinMissed && !read.joins.empty()) {
                    site.formID = {};  // the sums are replaced, not the read
                    found.sites.insert(found.sites.end(), read.joins.begin(), read.joins.end());
                }
                if (site.address && site.use != Use::kPlain && site.use != Use::kNumber)
                    SetUnknown(site, "used through the index's own address");
                const bool paired = second.contains(at);
                if (paired) {
                    site.formID = {};
                    site.copies24.clear();
                }
                if (site.use == Use::kNumber) DecideNumber(read, loads, paired);
                found.sites.push_back(site);
            }
            // A kPlain or kNumber is only that when the index gets nowhere else
            void CheckWhereItGoes(IndexRead& read) const {
                Site& site = read.site;
                const bool forText = IsKeptForText(read);
                if (read.addressGiven && (site.use == Use::kPlain || site.use == Use::kNumber)) SetUnknown(site, "kept");
                if (!read.stored.empty() && site.use == Use::kPlain && !forText) SetUnknown(site, "stored: " + read.stored);
                if (site.use != Use::kUnknown && !read.sortShift) {
                    Flow::Allowed allowed;
                    allowed.chance = read.owner || read.number;
                    allowed.stored = read.gives || read.knownName;
                    allowed.returned = read.gives || read.owner || read.number;
                    if (forText) allowed.text = read.stores.front();
                    if (const Code* use = flow.FindEscape(read.i, allowed)) {
                        site.gives = true;
                        SetUnknown(site, "goes on: " + image.Text(*use));
                    }
                }
                const bool kept = read.addressGiven || read.gives || read.knownName || !read.stored.empty();
                if (read.owner && kept && site.use != Use::kUnknown) SetUnknown(site, "compared with a FormID, and kept");
            }
            // A function that finds a plugin by its index: only the plugin that it returns is changed, at its calls
            void CheckFinder(Site& site) const {
                const auto says = [](const Code& one) {  // sete al, or mov eax, 1
                    if (one.in.meta.category == ZYDIS_CATEGORY_SETCC) return RegisterNumber(one.op[0]) == kRax;
                    return one.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsRegister(one.op[0], kRax) && IsConstant(one.op[1], 1);
                };
                if (std::ranges::any_of(all, says))
                    SetUnknown(site, "says whether a plugin has an index");
                else if (image.IsExportedOrTaken(root))
                    SetUnknown(site, "finds a plugin by its index, for callers that are not known");
            }
            // Whether an index is only kept at one place on the stack for a sentence that is put together right after, as for a log: near
            // there is a format with words, and nothing else is done with that place than taking its address
            bool IsKeptForText(const IndexRead& read) const {
                if (read.stores.empty()) return false;
                const std::size_t at = read.stores.front();
                if (std::ranges::any_of(read.stores, [&](std::size_t one) { return one != at; })) return false;
                const std::size_t from = at > 40 ? at - 40 : 0;
                const auto around = std::span(all).subspan(from, std::min<std::size_t>(80, all.size() - from));
                const auto& slot = all[at].op[0].mem;
                const auto same = [&](const Code& code) {
                    return std::ranges::any_of(VisibleOperands(code), [&](const auto& op) {
                        return IsMemory(op) && op.mem.base == slot.base && op.mem.index == ZYDIS_REGISTER_NONE &&
                               op.mem.disp.value == slot.disp.value;
                    });
                };
                const auto isLea = [](const Code& code) { return code.in.mnemonic == ZYDIS_MNEMONIC_LEA; };
                return std::ranges::any_of(around, [&](const Code& code) { return isLea(code) && same(code); }) &&
                       std::ranges::none_of(around,
                                            [&](const Code& code) { return code.at != all[at].at && !isLea(code) && same(code); }) &&
                       std::ranges::any_of(around, [&](const Code& code) {
                           const std::string text = TextOf(code);
                           return text.contains("{:") && std::ranges::count(text, ' ') >= 2;
                       });
            }
            // The number is at hand neither at the sum nor where the index is read, but it was cut out of a FormID in
            // between: it is changed there
            void JoinAtCut(IndexRead& read) const {
                const auto cut = cuts.find(read.lostNumber);
                if (read.site.use != Use::kNumber || !read.joinMissed || read.site.formID) return;
                if (cut == cuts.end() || cut->second <= read.i) return;
                Site site{Use::kJoin, all[cut->second].at};
                site.alone = true;
                site.formID = InRegister(RegisterNumber(all[cut->second].op[0]));
                flow.FindRoom(cut->second, site);
                KeepPlugin(cut->second, read, site);
                if (!site.file) return;
                read.joins = {site};
                read.joinMissed = false;
            }
            // Where the number of a kNumber is changed. loads: the instruction puts the index into a register; paired: see PairMixedReads
            void DecideNumber(IndexRead& read, bool loads, bool paired) const {
                Site& site = read.site;
                const bool asSlot = read.midShift && !read.secondShift;
                site.wide = !site.address && asSlot && !read.highShift && loads && !site.byte && site.length >= 5 &&
                            !flow.IsJumpedInto(read.i, site.length);
                if (!site.formID && read.joins.empty() && !paired && !read.makesMask && loads && !site.address && !site.byte)
                    site.formID = flow.NumberBeside(read.i, site.to);
                if (site.formID) {
                    std::vector<Place> places = site.copies24;
                    places.push_back(site.formID);
                    for (const std::size_t sum : read.sums)
                        if (std::ranges::any_of(places, [&](const Place& place) { return flow.IsNumberReused(read.i, sum, place); }))
                            SetUnknown(site, "put together with a number that is needed again: " + image.Text(all[sum]));
                }
                site.missed = site.use == Use::kNumber && !paired && !site.formID &&
                              (read.joinMissed || (asSlot && !site.wide) || (read.joins.empty() && !read.makesMask));
            }

            // What holds for the function as a whole
            void Finish() {
                const auto own = found.sites | std::views::drop(begin);
                const auto has = [&](const auto& what) { return std::ranges::any_of(own, what); };
                // It looks for a record's plugin among the full ones: then every one that shares has to be there. A count in one byte, in
                // the game's data or in the loop, has no room for all
                const auto countsBytes = [](const Code& code) {
                    return (code.in.mnemonic == ZYDIS_MNEMONIC_INC || code.in.mnemonic == ZYDIS_MNEMONIC_ADD) && code.op[0].size == 8;
                };
                if (has([](const Site& site) { return site.use == Use::kOwner; }) &&
                    !has([](const Site& site) { return site.use == Use::kShown && site.byte; }) && std::ranges::none_of(all, countsBytes))
                    for (Site& site : own)
                        if (site.use == Use::kShown) site.whole = true;
                const bool nearByte = has([](const Site& site) { return site.use == Use::kList && site.text == kNear; });
                if (nearByte && std::ranges::none_of(reads, [](const auto& one) { return one.second.owner; }))
                    for (Site& site : own)
                        if (site.use == Use::kList && site.text == kNear) SetUnknown(site, kNear);
                // The new code keeps 256-bit registers where a function has them, but no longer ones
                const auto uses = [&](ZydisRegisterClass wanted) {
                    return std::ranges::any_of(all, [&](const Code& code) {
                        return std::ranges::any_of(code.op, [&](const ZydisDecodedOperand& op) {
                            return IsRegister(op) && ZydisRegisterGetClass(op.reg.value) == wanted;
                        });
                    });
                };
                const bool vectors = uses(ZYDIS_REGCLASS_YMM), longer = uses(ZYDIS_REGCLASS_ZMM);
                for (Site& site : own) {
                    site.vectors = vectors;
                    if (longer && Changes(site)) SetUnknown(site, "in a function with 512 bit registers");
                }
                if (!flow.IsComplete()) found.sites.push_back(Unknown(root, 0, "too long to follow"));
                // nearByte: understood, but a patch for the function comes first (RaceMenu 0.5.0)
                if (nearByte || std::ranges::any_of(Own(), [](const Site& site) { return site.use == Use::kUnknown; }))
                    for (Site& site : found.sites | std::views::drop(begin)) site.function = flow.CheckSum();
            }
        };

        void Examine(const Image& image, std::uint32_t root, Found& found, bool lists = true) {
            Examination(image, root, found, lists).Run();
        }

        // Whether an instruction has a constant, in any operand and as 32 bits
        bool HasConstant(const Code& code, std::uint32_t value) {
            return std::ranges::any_of(
                code.op, [&](const auto& op) { return IsConstant(op) && static_cast<std::uint32_t>(op.imm.value.u) == value; });
        }
        // Whether an instruction reads or writes at an offset from something
        bool HasOffset(const Code& code, std::int64_t offset) {
            return std::ranges::any_of(code.op, [&](const auto& op) { return IsMemory(op) && op.mem.disp.value == offset; });
        }

        // Looks at a whole DLL. Run has the steps in their order
        struct Search {
            Search(std::span<const std::uint8_t> data_, std::string_view name_) : data(data_), name(name_), image(data_) {}

            const std::span<const std::uint8_t> data;  // the DLL
            const std::string_view name;
            Image image;
            std::set<std::uint32_t> roots{};  // the functions that have the offset of an index or a list of plugins, or SkyrimVRESL's lists
            Found found{};                    // what is known up to now

            std::vector<Site> Run() {
                const bool unseen = vr && !FindVRESLLists();
                ExamineFunctions();
                AddNamesByFirstDigits();
                AddLightLists();
                CheckIndexGivers();
                AddPlaceTakerCalls();
                AddFinderCalls();
                AllowSKSE();
                AddScriptCounts();
                if (vr) AddCountingVR();
                DropUnused();
                if (unseen)
                    found.sites.push_back(Unknown(0, 0, "asks SkyrimVRESL for its lists of plugins, and where it has them is not known"));
                return std::move(found.sites);
            }

            bool Has(std::uint32_t at) const {
                return std::ranges::any_of(found.sites, [&](const Site& site) { return site.at == at; });
            }
            // Adds the numbers that were taken out of a FormID in a function, now that it is known to be one
            void AddNumbersOf(std::uint32_t root, std::int64_t formID) {
                const auto numbers = found.maybeNumbers.find(root);
                if (numbers == found.maybeNumbers.end()) return;
                if (const auto same = numbers->second.find(formID); same != numbers->second.end())
                    found.sites.append_range(std::exchange(same->second, {}));
            }

            // Skyrim VR: finds where the DLL has SkyrimVRESL's lists, by the name of the function that returns them or by the message that
            // asks for its interface. Follows them through the DLL's own variables and functions, and adds all functions that have to do
            // with them to roots. False: the DLL asks for them, but it is not known where they go
            bool FindVRESLLists() {
                constexpr std::string_view function = "GetCompiledFileCollectionExtern";
                for (const auto part : image.ReadableSections())
                    for (auto from = part.begin(); true; ++from) {
                        from = std::ranges::search(from, part.end(), function.begin(), function.end()).begin();
                        if (from == part.end()) break;
                        image.vresl.emplace(static_cast<std::uint32_t>(&*from - data.data()), Value::kExportName);
                    }
                std::set<std::uint32_t> todo;
                image.FunctionsWithNumber(kVRESLMessage, todo);
                image.FunctionsWithAddress(image.vresl, todo);
                bool known = todo.empty(), lost = false;
                while (!todo.empty()) {  // each time with more places that are known
                    std::map<std::uint32_t, Value::Kind> more;
                    for (const std::uint32_t root : todo) {
                        roots.insert(root);
                        FollowVRESL(root, more, known, lost);
                    }
                    std::erase_if(more, [&](const auto& one) { return image.vresl.contains(one.first); });
                    image.vresl.insert(more.begin(), more.end());
                    todo.clear();
                    image.FunctionsWithAddress(more, todo);
                }
                return known && !lost;
            }
            // Adds to `more` where a function puts something of SkyrimVRESL's, or itself when it returns that. known: it gets the lists or
            // the interface; lost: it writes them to where they cannot be followed
            void FollowVRESL(std::uint32_t root, std::map<std::uint32_t, Value::Kind>& more, bool& known, bool& lost) const {
                const Flow flow(image, root);
                for (std::size_t i = 0; i < flow.Instructions().size(); ++i) {
                    const Code& code = flow.Instructions()[i];
                    const State* state = flow.StateBefore(i);
                    if (!state) continue;
                    const bool leaves = IsJump(code) && flow.JumpsTo(code).empty();
                    const Value given = IsCall(code) || leaves ? flow.GivenByCall(code, *state)
                                        : IsReturn(code)       ? state->regs[kRax]
                                                               : Value{};
                    known |= given.kind == Value::kVRESLLists || given.kind == Value::kInterface;
                    if (!IsCall(code) && Flow::IsOfVRESL(given)) more.emplace(root, given.kind);
                    // Kept: mov, xchg or cmpxchg with a register
                    const auto& to = code.op[0];
                    if (!IsMemory(to) || to.size != 64 || !Writes(to)) continue;
                    const Value value = flow.ValueOf(code, code.op[1], *state);
                    if (!Flow::IsOfVRESL(value)) continue;
                    const int base = RegisterNumber(to.mem.base);
                    if (const std::uint32_t own = Flow::OwnPlace(code, to, *state))
                        more.emplace(own, value.kind);
                    else
                        lost |= base != kRsp && state->regs[std::max(0, base)].kind != Value::kStack;
                }
            }

            // Examines every function that can have to do with an index, a list of plugins or a FormID
            void ExamineFunctions() {
                image.FunctionsWithNumber(static_cast<std::uint32_t>(kIndexOffset), roots);
                image.FunctionsWithNumber(static_cast<std::uint32_t>(ListOffsets()[kFullList]), roots);
                std::set<std::uint32_t> more;
                image.FunctionsWithNumber(0xFFFFFF, more);
                image.FunctionsWithNumber(0xFFF, more);
                image.FunctionsWithNumber(0xFF000000, more);
                image.FunctionsWithNumber(0x1000000, more);  // two FormIDs are compared: a ^ b < 1000000h
                image.FunctionsWithFirstByte(more);
                for (const std::uint32_t root : roots) Examine(image, root, found);
                for (const std::uint32_t root : more)
                    if (!roots.contains(root)) Examine(image, root, found, false);
            }

            // The first digits of a FormID as a name for a plugin, with FE and the slot for a light one: plugins that share an index
            // have the same. Found by the mask FEFFF000h; by FFF000h with FE000000h close to it; or by FFFFF000h and FF000000h,
            // chosen by the first byte FEh
            void AddNamesByFirstDigits() {
                std::set<std::uint32_t> names;
                image.FunctionsWithNumber(0xFEFFF000, names);
                image.FunctionsWithNumber(0xFFF000, names);
                image.FunctionsWithNumber(0xFFFFF000, names);
                for (const std::uint32_t root : names) {
                    const Flow flow(image, root);
                    const auto& all = flow.Instructions();
                    const auto isMask = [&](std::size_t i) {
                        const auto mnemonic = all[i].in.mnemonic;
                        const bool slot = HasConstant(all[i], 0xFFF000);
                        const bool plugin =
                            HasConstant(all[i], 0xFFFFF000) && mnemonic != ZYDIS_MNEMONIC_ADD && mnemonic != ZYDIS_MNEMONIC_TEST;
                        for (std::size_t k = i < 4 ? 0 : i - 4; k < std::min(all.size(), i + 5); ++k) {
                            const Code& beside = all[k];
                            if (slot && HasConstant(beside, 0xFE000000) && beside.in.mnemonic != ZYDIS_MNEMONIC_CMP) return true;
                            if (plugin && (HasConstant(beside, 0xFE) || HasConstant(beside, 0xFFFFFFFE) || HasConstant(beside, 0xFE000000)))
                                return true;
                        }
                        return HasConstant(all[i], 0xFEFFF000);
                    };
                    for (std::size_t i = 0; i < all.size(); ++i) {
                        if (!isMask(i)) continue;
                        found.sites.push_back(Unknown(all[i].at, 0, "names plugins by the first digits of a FormID"));
                        found.sites.back().function = flow.CheckSum();
                    }
                }
            }

            // Functions that look for a plugin in the light list alone, for callers that cut a record's number to three digits when it is
            // there. A full plugin that shares can be in that list too, and its numbers have six digits. When the cut can be replaced,
            // that is done. Else the function gets a light list with light plugins only. This is done for Skyrim VR as well, as one DLL
            // for both has the same function
            void AddLightLists() {
                std::set<std::uint32_t> lists, all = roots, finders;
                image.FunctionsWithNumber(0xD80, all);
                for (const std::uint32_t at : {0xD88, 0xD98}) image.FunctionsWithNumber(at, lists);
                std::ranges::set_difference(lists, all, std::inserter(finders, finders.end()));
                std::erase_if(finders, [&](std::uint32_t root) { return FindsBySlot(Flow(image, root), root); });
                // Last Seed's needs widget has other record numbers in its light version, and chooses by the list
                bool instead = name.contains("needswidget") || name.contains("NeedsWidget");
                std::set<std::uint32_t> called = finders;
                for (int depth = 0; depth < 3 && !instead && !called.empty(); ++depth) {  // the callers, and theirs
                    std::set<std::uint32_t> next;
                    for (const auto& [root, targets] : image.Callers(called)) {
                        const Flow flow(image, root);
                        for (std::size_t i = 0; i < flow.Instructions().size(); ++i)
                            if (IsCall(flow.Instructions()[i]) && image.LeadsTo(flow.DirectTarget(flow.Instructions()[i])))
                                instead |= !AddCutsAfter(flow, i);
                        if (flow.Instructions().size() < 150 && !all.contains(root) && !FindsBySlot(flow, root)) next.insert(root);
                    }
                    called = std::move(next);
                }
                if (!instead || vr) return;
                Found own{.lightOnly = true};
                for (const std::uint32_t root : finders) Examine(image, root, own);
                for (Site& site : own.sites) {
                    if (site.use != Use::kShown) continue;
                    site.lights = true;
                    found.sites.push_back(site);
                }
            }
            // Whether a function takes a light plugin by its slot: by its place in the list, without a loop, or by a comparison of slots. A
            // full plugin is never what it gets
            static bool FindsBySlot(const Flow& flow, std::uint32_t root) {
                const auto comparesSlot = [](const Code& code) {
                    return code.in.mnemonic == ZYDIS_MNEMONIC_CMP && HasOffset(code, kIndexOffset + 2);
                };
                if (std::ranges::any_of(flow.Instructions(), comparesSlot)) return true;
                bool takes = false;
                for (const Code& code : flow.Instructions()) {
                    const std::uint32_t target = MayJump(code) ? flow.DirectTarget(code) : 0;
                    if (target >= root && target < code.at) return false;  // a loop
                    takes |= code.in.mnemonic == ZYDIS_MNEMONIC_MOV && std::ranges::any_of(code.op, [](const auto& op) {
                                 return IsMemory(op) && op.mem.scale == 8 && op.mem.index != ZYDIS_REGISTER_NONE;
                             });
                }
                return takes;
            }
            // Adds the instructions right after the call at `call`, of such a function, that cut a number to three digits. False:
            // one of them cannot be replaced, or the function did not return the plugin but something like its slot, for which
            // the list itself has to be right
            bool AddCutsAfter(const Flow& flow, std::size_t call) {
                const auto& all = flow.Instructions();
                const State* after = call + 1 < all.size() ? flow.StateBefore(call + 1) : nullptr;
                const Value given = after ? after->regs[kRax] : Value{};
                bool plugin = false;  // what was returned is tested as a pointer is
                std::vector<Site> cuts;
                for (std::size_t k = call + 1; k < std::min(all.size(), call + 12); ++k) {
                    const Code& code = all[k];
                    const auto mnemonic = code.in.mnemonic;
                    const auto& to = code.op[0];
                    if (IsCall(code) || HasOffset(code, 0x438))
                        break;  // the plugin's flags: the caller asks the plugin itself whether it is light
                    const State* state = flow.StateBefore(k);
                    if (!state) break;
                    if (mnemonic == ZYDIS_MNEMONIC_TEST && IsRegister(to) && to.size == 64)
                        plugin |= state->regs[RegisterNumber(to)] == given;
                    if ((mnemonic != ZYDIS_MNEMONIC_AND && mnemonic != ZYDIS_MNEMONIC_MOV) || !IsConstant(code.op[1], 0xFFF)) continue;
                    const auto file = std::ranges::find(state->regs, given);
                    Site site{Use::kOriginal, code.at};
                    if (IsRegister(to) && file != state->regs.end()) {
                        site.file = InRegister(static_cast<int>(file - state->regs.begin()));
                        site.length = flow.MovableLength(k);
                        site.to = RegisterOf(to);
                        site.mask = mnemonic == ZYDIS_MNEMONIC_MOV ? 0 : 0xFF;
                        site.cuts = true;
                        site.skip = code.in.length;
                    }
                    cuts.push_back(site);
                }
                bool good = true;
                for (const Site& site : cuts)
                    if (!plugin || !site.length)
                        good = false;
                    else if (!Has(site.at))
                        found.sites.push_back(site);
                return good;
            }

            // Functions that return the index of a plugin: their callers must do nothing with it that is not understood
            void CheckIndexGivers() {
                if (found.indexGivers.empty()) return;
                std::set<std::uint32_t> targets;
                for (const auto& [root, at] : found.indexGivers) {
                    targets.insert(root);
                    if (image.IsExportedOrTaken(root)) SetUnknown(found.sites[at], "gives a plugin's index to callers that are not known");
                }
                Found callers;
                for (const auto& [root, called] : image.Callers(targets)) {
                    Examine(image, root, callers);
                    for (const std::uint32_t target : called) found.sites[found.indexGivers[target]].gives = true;
                    const Flow flow(image, root);
                    for (std::size_t i = 0; i < flow.Instructions().size(); ++i) {
                        const Code& code = flow.Instructions()[i];
                        if (!IsCall(code) && !MayJump(code)) continue;
                        const auto target = image.LeadsTo(flow.DirectTarget(code));
                        if (!target || !targets.contains(*target) || !flow.StateBefore(i) || flow.OnlyTestsResult(i)) continue;
                        found.sites.push_back(Unknown(code.at, 0, "gets a plugin's index from another function"));
                        found.sites.back().function = flow.CheckSum();
                    }
                    if (const auto compare = callers.byteCompares.find(root);
                        compare != callers.byteCompares.end() && !Reviewed(flow.CheckSum(), name))
                        for (const std::uint32_t target : called)
                            SetUnknown(found.sites[found.indexGivers[target]], "given to a function that has: " + compare->second);
                }
            }

            // Functions that take a plugin from the list at a place that they are given: at every call the FormID is
            // kept that the place comes from
            void AddPlaceTakerCalls() {
                if (found.placeTakers.empty()) return;
                std::set<std::uint32_t> targets, known;  // known: those of which a call was found
                for (const auto& [root, reg] : found.placeTakers) targets.insert(root);
                const auto add = [&](const Found::Hand& hand, std::uint32_t target) {
                    known.insert(target);
                    found.sites.push_back(hand.site);
                    if (!hand.site.formID)
                        SetUnknown(found.sites.back(),
                                   "gives the first byte of a FormID that is not at hand to a function that finds a plugin by it");
                    AddNumbersOf(hand.root, hand.id);
                };
                for (const auto& [root, called] : image.Callers(targets)) {
                    const Flow flow(image, root);
                    for (std::size_t i = 0; i < flow.Instructions().size(); ++i) {
                        const Code& code = flow.Instructions()[i];
                        const auto target = IsCall(code) || IsJump(code) ? image.LeadsTo(flow.DirectTarget(code)) : std::nullopt;
                        const State* state = target ? flow.StateBefore(i) : nullptr;
                        if (!state) continue;
                        const int reg = found.placeTakers[*target];
                        const Value value = state->regs[reg];
                        Site site{Use::kHand, code.at};
                        if (value.kind == Value::kFirstByte) flow.LocateEarlier(i, value.id, site);
                        site.at = site.before ? site.before : code.at;
                        site.length = site.beforeLength;
                        site.before = 0;
                        site.beforeLength = 0;
                        add({root, reg, value.id, site}, *target);
                    }
                }
                // No call is known of these: it can be any with the first byte of a FormID in that register
                for (const auto& [root, reg] : found.placeTakers)
                    for (const Found::Hand& hand : found.hands)
                        if (hand.reg == reg && !known.contains(root)) add(hand, root);
                for (Site& site : found.sites)
                    if (site.handed && !known.contains(image.FunctionStart(site.at))) site.use = Use::kUnknown;
            }

            // The calls of functions that find a plugin by its index: the FormID that the index is from says which plugin it is
            void AddFinderCalls() {
                std::set<std::uint32_t> targets;
                for (const auto& [root, reg] : found.pluginFinders) targets.insert(root);
                for (const auto& [root, called] : image.Callers(targets)) {
                    const Flow flow(image, root);
                    for (std::size_t i = 0; i < flow.Instructions().size(); ++i) {
                        const Code& code = flow.Instructions()[i];
                        if ((!IsCall(code) && !IsJump(code)) || code.in.length != 5) continue;
                        const auto target = image.LeadsTo(flow.DirectTarget(code));
                        if (!target) continue;
                        const int reg = found.pluginFinders[*target];
                        Site site{Use::kList, code.at, code.in.length};
                        site.target = flow.DirectTarget(code);
                        site.to = static_cast<std::uint8_t>(reg);
                        if (const State* state = flow.StateBefore(i)) DecideFinderCall(flow, root, i, state->regs[reg], site);
                        if (site.use == Use::kUnknown) site.function = flow.CheckSum();
                        found.sites.push_back(site);
                    }
                }
            }
            // index: what the function is called with
            void DecideFinderCall(const Flow& flow, std::uint32_t root, std::size_t i, const Value index, Site& site) {
                if (index.kind == Value::kFirstByte) {
                    site.use = Use::kByIndex;
                    site.formID = flow.Locate(i, index.id);
                    if (!site.formID) flow.LocateEarlier(i, index.id, site);
                    AddNumbersOf(root, index.id);
                    if (!site.formID) SetUnknown(site, "finds a plugin by its index, from a FormID that is not at hand");
                } else if (!flow.IsLoopCounter(index)) {
                    if (index.kind != Value::kConstant && index.kind != Value::kIndex)
                        SetUnknown(site, std::format("finds a plugin by an index of which it is not known where it comes from ({} {:X})",
                                                     static_cast<int>(index.kind), index.id));
                } else if (const int counter = flow.CounterRegister(i, site.to); counter >= 0) {
                    site.use = Use::kByIndex;
                    site.counted = true;
                    AddLoopEnd(flow, root, counter);
                } else {
                    SetUnknown(site, "goes through the plugins by index, and uses that for more");
                }
            }
            // The end of a loop that finds each plugin by its index: the count that the counter is compared with
            // has to be the changed list's
            void AddLoopEnd(const Flow& flow, std::uint32_t root, int counter) {
                if (!found.maybeCounts.contains(root)) {
                    Found own;
                    Examine(image, root, own);
                    found.maybeCounts[root] = own.maybeCounts[root];
                }
                for (const auto& [data_, count] : found.maybeCounts[root]) {
                    const bool ends = std::ranges::any_of(flow.Instructions(), [&](const Code& code) {
                        return code.at == count.at + count.lead && code.in.mnemonic == ZYDIS_MNEMONIC_CMP &&
                               (IsRegister(code.op[0], counter) || IsRegister(code.op[1], counter));
                    });
                    if (ends && !Has(count.at)) found.sites.push_back(count);
                }
            }

            // SKSE's own DLL. Its source uses indexes in the same way in 2.0.20 to 2.3.1 and, for Skyrim VR, in 2.0.12, so what is unknown
            // there is known: scripts ask it for a plugin by an index and for a plugin's index, which stay the game's, and what asks for
            // those of a co-save is replaced elsewhere. Comparisons and numbers are changed as in other DLLs
            void AllowSKSE() {
                if (!name.starts_with("skse64_1_") && !name.starts_with("sksevr_1_")) return;
                const bool forVR = name.starts_with("sksevr_");
                const auto starts = [](const Site& site, std::initializer_list<const char*> texts) {
                    return std::ranges::any_of(texts, [&](const char* text) { return site.text.starts_with(text); });
                };
                for (Site& site : found.sites) {
                    if (site.use == Use::kShown || site.handed)
                        site.use = Use::kList;
                    else if (site.use == Use::kUnknown &&
                             (starts(site, {"given on", "gives", "goes on", "used through", "a place"}) ||
                              (forVR && starts(site, {"takes something", "a list of plugins, in code", "in code"}))))
                        site.use = Use::kPlain;
                }
            }
            // SKSE's Game.GetModCount, and GetModName and others that take a place in the list: scripts go through the list with these to
            // see whether a mod is there. The register with the game's data is replaced where the count is read: by GetModCount, and by the
            // others for the comparison before they read the list
            void AddScriptCounts() {
                if (!name.starts_with("skse64_1_")) return;
                const auto add = [&](std::uint32_t at, std::uint8_t length, std::uint8_t reg) {
                    Site site{Use::kShown, at, length};
                    site.file.reg = reg;
                    site.scripts = true;
                    found.sites.push_back(site);
                };
                const auto isCount = [&](std::uint32_t at) {
                    return data[at] == 0x80 && data[at + 1] == 0x0D && !data[at + 2] && !data[at + 3];
                };  // D80h
                // mov rax, [address]; mov reg, [rax]; mov eax, [reg + D80h]; ret
                for (std::uint32_t at = 0x1000; at + 0x20 < data.size(); ++at) {
                    const auto code = data.subspan(at, 0x20);
                    if (code[0] == 0x48 && code[1] == 0x8B && code[2] == 0x05 && code[7] == 0x48 && code[8] == 0x8B && !(code[9] & 0xC7) &&
                        code[10] == 0x8B && code[11] == (0x80 | code[9] >> 3) && isCount(at + 12) && code[16] == 0xC3)
                        add(at + 10, 6, code[11] & 7);
                }
                // cmp reg, [data + D80h] in the 20h bytes before mov rax, [data + D70h]
                for (std::size_t i = 0, count = found.sites.size(); i < count; ++i) {
                    const std::uint32_t list = found.sites[i].at;
                    if (found.sites[i].use != Use::kList || !found.sites[i].handed) continue;
                    if (data[list] != 0x48 || data[list + 1] != 0x8B || data[list + 3] != 0x70) continue;
                    const std::uint8_t reg = data[list + 2] & 7;
                    for (std::uint32_t at = list - 0x20; at < list; ++at) {
                        if (data[at] != 0x3B || (data[at + 1] & 0xC7) != (0x80 | reg) || !isCount(at + 2)) continue;
                        const bool prefix = data[at - 1] == 0x44;  // the count is compared with r8d to r15d
                        add(at - prefix, 6 + prefix, reg);
                        break;
                    }
                }
            }

            // SKSE for Skyrim VR counts the game's list of files up to a plugin, and takes that for the plugin's index. It only is when no
            // plugin shares. The functions with that list, at D60h, that do not read an index: mov node, [node + 8]; inc count
            void AddCountingVR() {
                std::set<std::uint32_t> counts;
                image.FunctionsWithNumber(0xD60, counts);
                for (const std::uint32_t root : counts) {
                    const Flow flow(image, root);
                    const auto& all = flow.Instructions();
                    const auto isList = [](const ZydisDecodedOperand& op) {
                        return IsMemory(op) && op.mem.disp.value == 0xD60 && op.mem.base != ZYDIS_REGISTER_RSP &&
                               op.mem.base != ZYDIS_REGISTER_RIP;
                    };
                    if (std::ranges::none_of(all, [&](const Code& code) { return std::ranges::any_of(code.op, isList); })) continue;
                    if (std::ranges::any_of(all, [](const Code& code) { return HasOffset(code, kIndexOffset); })) continue;
                    const auto isNext = [](const Code& code) {
                        const auto &to = code.op[0], &from = code.op[1];
                        return code.in.mnemonic == ZYDIS_MNEMONIC_MOV && IsMemory(from) && from.mem.disp.value == 8 && IsRegister(to) &&
                               to.reg.value == from.mem.base;
                    };
                    const auto counted = [](const Code& code) {
                        return code.in.mnemonic == ZYDIS_MNEMONIC_INC ||
                               (code.in.mnemonic == ZYDIS_MNEMONIC_ADD && IsConstant(code.op[1], 1));
                    };
                    for (std::size_t i = 0; i + 3 < all.size(); ++i) {
                        if (!isNext(all[i]) || std::ranges::none_of(std::span(all).subspan(i + 1, 3), counted)) continue;
                        found.sites.push_back(Unknown(all[i].at, 0, "counts the game's files to find a plugin's index"));
                        found.sites.back().function = flow.CheckSum();
                        break;
                    }
                }
            }

            // What is unknown does not matter in a function that nothing uses
            void DropUnused() {
                std::map<std::uint32_t, bool> used;  // by function
                for (Site& site : found.sites) {
                    if (site.use != Use::kUnknown || Reviewed(site.function, name)) continue;
                    const std::uint32_t root = image.FunctionStart(site.at);
                    if (!used.contains(root)) used[root] = image.IsUsed(root);
                    if (used[root]) continue;
                    site.use = Use::kPlain;
                    site.text = "in a function that nothing uses";
                }
            }
        };
    }

    std::vector<Site> Analyse(std::span<const std::uint8_t> image, std::string_view name) {
        auto sites = Search(image, name).Run();
        for (Site& site : sites) {
            // Where there is no room for a change, the DLL goes on with the game's own list. In Skyrim VR that has the plugins that share
            if (site.use == Use::kShown && (!site.length || vr))
                site.use = Use::kList;
            else if (name.starts_with("SkyrimPlatformImpl"))
                site.scripts = true;  // Game.GetModName and others for its scripts, as SKSE has them
        }
        return sites;
    }

    bool Changes(const Site& site) {
        switch (site.use) {
        case Use::kPlain:
        case Use::kList:
        case Use::kUnknown: return false;
        case Use::kNumber: return (site.formID && !site.formID.form) || site.wide;
        default: return true;
        }
    }

    std::uint32_t Overlap(const std::vector<Site>& sites) {
        struct Range {
            std::uint32_t end;
            Use use;
        };
        std::map<std::uint32_t, Range> ranges;  // by the first address
        std::set<std::uint32_t> behind;  // some of the instructions there run before the new code's answer: no other change can start there
        for (const Site& site : sites) {
            if (!Changes(site)) continue;
            const std::uint32_t end = site.at + site.length;
            if (const auto [there, added] = ranges.try_emplace(site.at, end, site.use); !added) {
                // Several sums at one place follow each other, all others do not
                if (site.use != Use::kJoin || there->second.use != Use::kJoin || site.lead || site.fixed || behind.contains(site.at))
                    return site.at;
                there->second.end = std::max(there->second.end, end);
            } else if (site.lead || site.fixed) {
                behind.insert(site.at);
            }
        }
        // What remembers a value for later only looks at it, and goes before another change at the same place
        for (const Site& site : sites) {
            if (!Changes(site) || !site.before) continue;
            auto& range = ranges[site.before];
            range.end = std::max(range.end, site.before + site.beforeLength);
        }
        std::uint32_t end = 0;
        for (const auto& [at, range] : ranges) {
            if (at < end) return at;
            end = range.end;
        }
        return 0;
    }

    const char* Reviewed(std::uint32_t function, std::string_view dll) {
        // The analysis does not understand these functions, but somebody has read them. function: the check sum of its code. That
        // does not cover the functions that it calls, so dll has to be in the DLL's name too, which is in small letters here.
        // does: what it does with an index
        struct Function {
            std::uint32_t function;
            std::string_view dll;
            const char* does;
        };
        static constexpr Function kReviewed[] = {
            // Functions that would be wrong for plugins that share an index. Redirect.cpp changes them, with code
            // for each (see Specials there)
            {.function = 0x6B8C7662, .dll = "sksevr_1_", .does = "the lists of a plugin's records"},
            {.function = 0x20262877, .dll = "jcontainersvr", .does = "a FormID from a name and a number"},
            {.function = 0x3F4A66F1, .dll = "jcontainersvr", .does = "a plugin's index for a FormID from a name and a number, 4.1.2"},
            {.function = 0xBE6ECFFA, .dll = "jcontainersvr", .does = "a plugin's index for a FormID from a name and a number, NG"},
            {.function = 0x5B7F0BD6, .dll = "immersiveequipmentdisplays", .does = "its table of plugins"},
            {.function = 0xCDF9D185, .dll = "additemmenuse", .does = "its list of plugins, with tags"},
            {.function = 0x3AEA6805, .dll = "additemmenuse", .does = "its list of plugins, with tags"},
            {.function = 0xB371E02C, .dll = "additemmenuse", .does = "its list of plugins, with tags"},
            {.function = 0x6451E266, .dll = "additemmenuse", .does = "a kind of item"},
            {.function = 0x4C7AA3E3, .dll = "skee64", .does = "finds a record's plugin, 0.5.0"},
            {.function = 0x6D7AB388, .dll = "skee64", .does = "a record's plugin and number, 0.5.0"},
            {.function = kSexLab, .dll = "sexlabutil", .does = "which index a plugin had in a co-save; what asks for it is replaced"},
            {.function = kFilter, .dll = "ssedisplaytweaks", .does = "its table of plugins"},
            {.function = kStorage, .dll = "papyrusutil", .does = "which index a plugin had in a co-save; what asks for it is replaced"},
            {.function = 0x4D5657C2, .dll = "papyrusutil", .does = "fills the table of which index each plugin had in a co-save, 3.9"},
            {.function = 0x919BBB34, .dll = "papyrusutil", .does = "fills the table of which index each plugin had in a co-save, 3.9"},
            {.function = 0x06A814BA, .dll = "papyrusutil", .does = "a record's plugin for its files, 3.9"},
            {.function = kQuests, .dll = "smarttalk", .does = "its quest filter's plugins, by names of their own"},
            {.function = kHarvest, .dll = "smartharvestse", .does = "its plugins, by names of their own; FormIDs of a save by its map"},
            {.function = kWet, .dll = "soakingwet", .does = "plugins by the names in its settings"},
            {.function = 0x21A1797B, .dll = "enhancedconsolesse", .does = "its tables of plugins"},
            {.function = 0x64DD270D, .dll = "swiftpotion-ng", .does = "a list out of its settings"},
            {.function = 0x14C7226F, .dll = "nffadventures", .does = "a record's plugin and number"},
            {.function = 0x6007425C, .dll = "maras", .does = "whether a faction is of its own plugin"},
            {.function = 0x486CE9E7, .dll = "po3_floatingsubtitles", .does = "its table of texts"},
            {.function = 0x274917FD, .dll = "po3_floatingsubtitles", .does = "its table of texts, built for 1.5.97"},
            {.function = 0xEE8DBF32, .dll = "po3_floatingsubtitles", .does = "its table of texts, for Skyrim VR"},
            {.function = 0x6A72851B, .dll = "dynamicformlists", .does = "numbers for a plugin file that it writes"},
            {.function = 0x603E8934, .dll = "outfitdistributor", .does = "its table of plugins"},
            {.function = 0x0A370F68, .dll = "outfitgallery", .does = "numbers beside a plugin's name"},
            {.function = 0x447F799C, .dll = "objectmanipulator", .does = "keys of its older files"},
            {.function = 0x35818607, .dll = "objectmanipulator", .does = "keys of its older files"},
            {.function = 0xC40B8627, .dll = "objectmanipulator", .does = "keys of its older files"},
            {.function = 0xE4DBDCE7, .dll = "scriptedgeardetector", .does = "which records are of one plugin"},
            {.function = 0x894A9A6D, .dll = "skyrimoutfitequipmentsystemng", .does = "a record's plugin; the order of its list"},
            {.function = 0xDCFCC56F, .dll = "skyrimoutfitequipmentsystemng", .does = "a record's plugin; the order of its list"},
            {.function = 0xC04017A7, .dll = "skyrimoutfitequipmentsystemng", .does = "a record's plugin; the order of its list"},
            {.function = 0xEF54775D, .dll = "esdplugin", .does = "whether a record is its own"},
            {.function = 0x0CA619D8, .dll = "esdplugin", .does = "whether a record is its own"},
            {.function = 0x86595946, .dll = "esdplugin", .does = "whether a record is its own"},
            {.function = 0x52EB2BF2, .dll = "esdplugin", .does = "whether a record is its own"},
            {.function = 0x5DD080AA, .dll = "esdplugin", .does = "whether a record is its own"},
            {.function = 0x4F5791BF, .dll = "dynamicleveledlists", .does = "sorts plugins"},
            {.function = 0xB4AAA0E8, .dll = "dynamicleveledlists", .does = "sorts plugins"},
            {.function = 0x7C8B3A02, .dll = "dynamicleveledlists", .does = "sorts plugins"},
            {.function = 0x21D6B650, .dll = "dynamicleveledlists", .does = "sorts plugins"},
            {.function = 0x2844A7F7, .dll = "dynamicleveledlists", .does = "sorts plugins"},
            {.function = 0x0DF3E80E, .dll = "dynamiccontainerloot", .does = "sorts plugins"},
            {.function = 0xEC1EBEB9, .dll = "dynamiccontainerloot", .does = "sorts plugins"},
            {.function = 0xEE4D18A3, .dll = "dynamiccontainerloot", .does = "sorts plugins"},
            {.function = 0x5D57013D, .dll = "dynamiccontainerloot", .does = "sorts plugins"},
            {.function = 0x49EE6C88, .dll = "dynamiccontainerloot", .does = "sorts plugins"},
            {.function = 0x53EB9548, .dll = "spelllearning", .does = "whether a quest is of one plugin"},
            {.function = 0x240C1C80, .dll = "factionwardrobe", .does = "a FormID put together"},
            {.function = 0x87091B3E, .dll = "skysavesystemultra", .does = "the index beside the plugin's name, to say that it is another"},
            {.function = 0x3DF1B1CF, .dll = "freecameraframework", .does = "a number for the mod that calls: its tag"},
            {.function = 0xB5F27934, .dll = "simplebleedoutko", .does = "its own plugin, with numbers in its code"},
            {.function = 0x616CA2FD, .dll = "simplebleedoutko", .does = "its own plugin, with numbers in its code, and the index as text"},
            {.function = 0x79656B94, .dll = "dovastash", .does = "its table of plugins"},
            {.function = 0x8424AAAD, .dll = "dovastash", .does = "a line for its log"},
            {.function = 0x262CC3D6, .dll = "qui", .does = "its table of plugins, 0.4.1"},
            {.function = 0x08ACC9DD, .dll = "qui", .does = "its table of plugins, 0.4.1"},
            {.function = 0x1EE29264, .dll = "ssedisplaytweaks", .does = "its table of plugins, 0.5.26"},
            {.function = 0xC1DB9F2E, .dll = "communityshaders", .does = "a FormID out of its settings"},
            {.function = 0xA1AD18C4, .dll = "communityshaders", .does = "a FormID out of its settings"},
            {.function = 0x18B5FAB6, .dll = "qui", .does = "its table of plugins"},
            {.function = 0xA7A6F057, .dll = "qui", .does = "its table of plugins"},
            {.function = 0x793C554F, .dll = "roadsbetween", .does = "its tables of plugins"},
            {.function = 0x80CAB050, .dll = "knowyourskyrim", .does = "its tables of plugins"},
            {.function = 0xC032717C, .dll = "stfu", .does = "its table of plugins"},
            {.function = 0x6604C56E, .dll = "whichplugin", .does = "a record's plugin, and texts"},
            {.function = 0x7A3F507B, .dll = "whichplugin", .does = "a record's plugin, and texts"},
            {.function = 0xAD69C98A, .dll = "whichplugin", .does = "a record's plugin, and texts"},
            {.function = 0xD303912E, .dll = "whichplugin", .does = "a record's plugin, and texts"},
            {.function = 0x32469B8E, .dll = "easyoutfit", .does = "a second try with the index"},
            {.function = 0x52BA2E82, .dll = "dragonbornvoicecontrol", .does = "a FormID from a name and a number"},
            {.function = 0x1A84F70B, .dll = "dynamicwetness", .does = "names and FormIDs in its file"},
            {.function = 0x6029A202, .dll = "heliosphan", .does = "a record's plugin and number"},
            {.function = 0x4416DF06, .dll = "wayfarer", .does = "a record's number"},
            {.function = 0x737311D3, .dll = "_rsl_core", .does = "whether a record is its own"},
            {.function = 0x11B12CD2, .dll = "homesweethomeng", .does = "the name of a record's plugin"},
            {.function = 0xB439E062, .dll = "gourmetautopatch", .does = "which of its plugins loads later"},
            {.function = 0x7704EBC0, .dll = "intelengine", .does = "its table of plugins"},
            {.function = 0x6176D203, .dll = "intelengine", .does = "a part of its own"},
            {.function = 0xEEDFCE9D, .dll = "intelengine", .does = "FormIDs of its own plugin that it names by number, 4.3.0"},
            {.function = 0x80065261, .dll = "intelengine", .does = "a part of its own, 4.3.0"},
            {.function = 0xC26A1A20, .dll = "intelengine", .does = "FormIDs of its own plugin that it names by number"},
            {.function = 0xE21CF7BD, .dll = "intelengine", .does = "FormIDs of its own plugin that it names by number"},
            {.function = 0x7CCBCBDF, .dll = "cinemaengine", .does = "its table of plugins"},
            {.function = 0x3CFF7788, .dll = "cinemaengine", .does = "a part of its own"},
            {.function = 0x19323098, .dll = "cinemaengine", .does = "its tables of plugins"},
            {.function = 0x748123BA, .dll = "ostimanchoralign", .does = "a field of its own object"},
            {.function = 0xE5868AC1, .dll = "soundrecorddistributor", .does = "whether a plugin is active"},
            {.function = 0xAFBFBA94, .dll = "morwha", .does = "a record's plugin"},
            {.function = 0xB307E0B7, .dll = "morwha", .does = "which plugin loads later"},
            {.function = 0x3CAA73DA, .dll = "morwha", .does = "which plugin loads later"},
            {.function = 0xE4D675A2, .dll = "morwha", .does = "a text for its reports"},
            {.function = 0x87D2B25D, .dll = "purplemapfix", .does = "sorts plugins"},
            {.function = 0xF5E9F642, .dll = "purplemapfix", .does = "sorts plugins"},
            {.function = 0xEDD7198B, .dll = "purplemapfix", .does = "sorts plugins"},
            {.function = 0xE673EF67, .dll = "purplemapfix", .does = "sorts plugins"},
            {.function = 0x40E094DD, .dll = "purplemapfix", .does = "sorts plugins"},
            {.function = 0xBA8E03EC, .dll = "purplemapfix", .does = "sorts plugins"},
            {.function = 0x5F27D60A, .dll = "markers3d", .does = "its tables of plugins"},
            {.function = 0x3C3382E3, .dll = "openanimationreplacer", .does = "goes through the plugins"},
            {.function = 0xA503127D, .dll = "npcsusepotions", .does = "its IDs of plugins"},
            {.function = 0xAEAB9066, .dll = "npcsusepotions", .does = "names for its log"},
            {.function = 0x6C075983, .dll = "npcsusepotions", .does = "its IDs of plugins"},
            {.function = 0x6E2E7D2E, .dll = "po3_equipmenttoggle", .does = "its file for a save"},
            {.function = 0xB166EABE, .dll = "po3_equipmenttoggle", .does = "its file for a save, built for 1.5.97"},
            {.function = 0x75B92BE6, .dll = "po3_equipmenttoggle", .does = "its file for a save, built for 1.5.97"},
            {.function = 0x92A99336, .dll = "po3_equipmenttoggle", .does = "its file for a save"},
            {.function = 0xA7D266FB, .dll = "dcmf", .does = "its lists of plugins"},
            {.function = 0x801372A4, .dll = "dcmf", .does = "its lists of plugins"},
            {.function = 0x478473DE, .dll = "dcmf", .does = "a sort order"},
            {.function = 0x6EA34C41, .dll = "aiagent", .does = "a list of plugins for its server"},
            {.function = 0x671AED89, .dll = "aiagent", .does = "a list of plugins for its server"},
            {.function = 0x011EC7E6, .dll = "aiagent", .does = "a line for its log"},
            {.function = 0x489C329A, .dll = "chim", .does = "a list of plugins for its server"},
            {.function = 0x9C7897F7, .dll = "chim", .does = "where each plugin's records are, for what it reads out of plugin files"},
            {.function = 0x3CD6AC14, .dll = "chim", .does = "where each plugin's records are, for what it reads out of plugin files"},
            {.function = 0x1C2BB1DD, .dll = "chim", .does = "numbers beside the names of plugins, for its server"},
            {.function = 0xE4A63D97, .dll = "itemfinder", .does = "its tables of plugins"},
            {.function = 0x6454B546, .dll = "itemfinder", .does = "its tables of plugins"},
            {.function = 0xE6E18879, .dll = "itemfinder", .does = "its tables of plugins"},

            // These use what a function above makes, such as its table of plugins. They are right because that one is changed
            {.function = 0x93D33D08, .dll = "sexlabutil", .does = "which index a plugin had in a co-save; what asks for it is replaced"},
            {.function = 0x84790849, .dll = "papyrusutil", .does = "fills the table of which index each plugin had in a co-save"},
            {.function = 0x17FF1DA2, .dll = "papyrusutil", .does = "the plugins' indexes in a co-save and its log"},
            {.function = 0x8822451C, .dll = "papyrusutil", .does = "the plugins' indexes in a co-save and its log, 3.9"},
            {.function = 0x92CF6B70, .dll = "smartharvestse", .does = "its plugins, by names of their own; FormIDs of a save by its map"},
            {.function = 0x3C328A0D, .dll = "smartharvestse", .does = "its plugins, by names of their own; FormIDs of a save by its map"},
            {.function = 0x29F7332B, .dll = "smartharvestse", .does = "its plugins, by names of their own; FormIDs of a save by its map"},
            {.function = 0xFAB0B5E0, .dll = "smarttalk", .does = "finds the plugins of its quest filter again, by the names that they got"},
            {.function = 0x6EA2EBBE, .dll = "roadsbetween", .does = "its tables of plugins"},
            {.function = 0xFE9BB798, .dll = "roadsbetween", .does = "its tables of plugins"},
            {.function = 0xFF3CEA24, .dll = "roadsbetween", .does = "its tables of plugins"},
            {.function = 0x8FBE9310, .dll = "knowyourskyrim", .does = "its tables of plugins"},
            {.function = 0x7984BB25, .dll = "cinemaengine", .does = "a FormID for a plugin file, by its table"},
            {.function = 0x469796C3, .dll = "itemfinder", .does = "its tables of plugins"},
            {.function = 0x940040EE, .dll = "itemfinder", .does = "its tables of plugins"},
            {.function = 0xD7ACDDCB, .dll = "itemfinder", .does = "its tables of plugins"},
            {.function = 0x04CD1667, .dll = "itemfinder", .does = "its tables of plugins"},

            // These are right as they are, for one of these reasons:
            // - The index is only shown, logged or sent as text, or it stands beside the plugin's name, and the name is what counts.
            // - The function only asks whether a plugin is loaded at all, which an index other than FFh says.
            // - It sorts plugins for a list on the screen.
            // - The FormIDs are of plugins that never share an index: the game's own, light ones, and those that the DLL names.
            // - It is no index at all: something of the DLL's own has the same offset, or a number is cut to 24 bits for another reason.
            {.function = 0xC7D554E1, .dll = "maras", .does = "a text for its menu"},
            {.function = 0x12D47042, .dll = "fashionpolice", .does = "a list of plugins as text"},
            {.function = 0x12D47042, .dll = "maras", .does = "a list of plugins as text"},
            {.function = 0x12D47042, .dll = "ostimnet", .does = "a list of plugins as text"},
            {.function = 0xD4B0E908, .dll = "maras", .does = "a setting of its own"},
            {.function = 0x41983C5C, .dll = "craftinginventoryextender", .does = "a line for its log, in Skyrim VR"},
            {.function = 0xBC8AA5D3, .dll = "craftinginventoryextender", .does = "a FormID of its own plugin, in Skyrim VR"},
            {.function = 0x2BEA7EB2, .dll = "craftinginventoryextender", .does = "a FormID of its own plugin, in Skyrim VR"},
            {.function = 0x225FD53C, .dll = "craftinginventoryextender", .does = "a FormID of its own plugin, in Skyrim VR"},
            {.function = 0xAD1E49C6, .dll = "craftinginventoryextender", .does = "a line for its log, in Skyrim VR"},
            {.function = 0xC028EC16, .dll = "craftinginventoryextender", .does = "a line for its log, in Skyrim VR"},
            {.function = 0x3B8C19CD, .dll = "skee64", .does = "the index beside a plugin's name in a preset; the name counts"},
            {.function = 0xAE93DC58, .dll = "skee64", .does = "a plugin's index for its menu, which only looks whether it is there at all"},
            {.function = 0x397EB187, .dll = "skee64", .does = "the index beside a plugin's name in its older preset files"},
            {.function = 0x9082C743, .dll = "truearmorskse", .does = "writes the names of all plugins to its log"},
            {.function = 0xAF8512DD, .dll = "skyrimplatformimpl", .does = "Game.GetModName: a name by its place in the list, as in SKSE"},
            {.function = 0x3EBB8DBD, .dll = "skee64", .does = "writes the index beside a plugin's name in a preset, 0.4.16"},
            {.function = 0x18BEDB29, .dll = "skee64", .does = "the index beside a plugin's name in its older preset files, 0.4.16"},
            {.function = 0xE6CD781B, .dll = "skee64", .does = "a plugin's index for its menu, 0.4.16"},
            {.function = 0x6A8B1276, .dll = "skee64", .does = "writes the index beside a plugin's name in a preset, 0.5.0"},
            {.function = 0x3E169220, .dll = "skee64", .does = "a plugin's index for its menu, 0.5.0"},
            {.function = 0xF70222A2, .dll = "skee64", .does = "a plugin's index for its menu, VR 2"},
            {.function = 0x5B851FDB, .dll = "skee64", .does = "writes the index beside a plugin's name in a preset, VR 2"},
            {.function = 0xA3DE3193, .dll = "skee64", .does = "writes the index beside a plugin's name in its older preset files, for 1.7.104"},
            {.function = 0x77F7F173, .dll = "skee64", .does = "writes the index beside a plugin's name in a preset, for 1.7.104"},
            {.function = 0xEA0504AE, .dll = "skee64", .does = "a plugin's index for its menu, for 1.7.104"},
            {.function = 0x733BC195, .dll = "helpextender", .does = "names of places for the console"},
            {.function = 0x7716D67B, .dll = "weaponcollision", .does = "the index of two plugins for Skyrim VR"},
            {.function = 0x0415F6E5, .dll = "weaponcollision", .does = "the index of two plugins for Skyrim VR"},
            {.function = 0x93ABAE2E, .dll = "homecloudstorageextended", .does = "FormIDs of its own plugin that it names by number"},
            {.function = 0x32B55141, .dll = "loseyourtemperng", .does = "FormIDs of its own plugin that it names by number"},
            {.function = 0xED17F0AA, .dll = "stationsng", .does = "whether its cache is of these plugins"},
            {.function = 0xCD7CD84E, .dll = "stationsngdetector", .does = "whether its cache is of these plugins"},
            {.function = 0x4936F1B3, .dll = "adminpanel", .does = "a colour"},
            {.function = 0x3EBE6108, .dll = "npcbmenu", .does = "a text for its reports"},
            {.function = 0xA50E78A3, .dll = "sage", .does = "a list of plugins as text"},
            {.function = 0xFEA115BF, .dll = "npa", .does = "the index beside a plugin's name in a preset; the name counts"},
            {.function = 0xAF990E25, .dll = "togethersync", .does = "FormIDs of its own plugin that it names by number"},
            {.function = 0x5B4B2ED8, .dll = "bfaremotebridge", .does = "FormIDs of plugins that it names, by number"},
            {.function = 0x0E8F4CBE, .dll = "activestartupsuite", .does = "whether its cache is right; what is not is looked up anew"},
            {.function = 0x247DF295, .dll = "activestartupsuite", .does = "whether its cache is right; what is not is looked up anew"},
            {.function = 0xCBFD036C, .dll = "activestartupsuite", .does = "which rules of KID to ask for a record; KID's test decides"},
            {.function = 0x93297B4F, .dll = "perfui", .does = "a part of its own menus"},
            {.function = 0xCD64F852, .dll = "perfui", .does = "a part of its own menus"},
            {.function = 0xA7DC4C5E, .dll = "smoothcam", .does = "a record of IFPVDetector.esl, which is light; its index is not used"},
            {.function = 0xC20C1FA0, .dll = "smoothcam", .does = "a record of IFPVDetector.esl, which is light; its index is not used"},
            {.function = 0x523FF4CC, .dll = "smoothcam", .does = "a record of IFPVDetector.esl, which is light; its index is not used"},
            {.function = 0xB1E3B4CB, .dll = "agh_moddoctor", .does = "an index for its window"},
            {.function = 0x367D283B, .dll = "dpf", .does = "the indexes of its own plugins, which never share"},
            {.function = 0xBFE841F8, .dll = "dpf", .does = "the indexes of its own plugins, which never share, 0.1.0"},
            {.function = 0xC64D1B39, .dll = "deviouscurses", .does = "whether a plugin is active"},
            {.function = 0x2C35A352, .dll = "deviousdevices", .does = "whether a plugin is active"},
            {.function = 0x7E950916, .dll = "dyndolod", .does = "the index of its own plugins, which never share"},
            {.function = 0x11E77649, .dll = "dyndolod", .does = "whether a plugin is active"},
            {.function = 0x0CDDE45B, .dll = "dynamicanimationreplacer", .does = "for FormIDs of records that its settings name"},
            {.function = 0x6640DEB3, .dll = "mmsf", .does = "the index of its own plugin, which does not share"},
            {.function = 0xA9313194, .dll = "mmsf", .does = "the index of its own plugin, which does not share"},
            {.function = 0xF774E02B, .dll = "completionist", .does = "the index as text for its menu"},
            {.function = 0xEC8A4AA1, .dll = "gearspreader", .does = "a plugin's index in its log"},
            {.function = 0x61DF5223, .dll = "gearspreader", .does = "a plugin's index in its log"},
            {.function = 0xD276D011, .dll = "needswidget", .does = "whether a plugin is there"},
            {.function = 0xEA3767B7, .dll = "animationinjector", .does = "a field of its own rows"},
            {.function = 0x46BD587C, .dll = "pluginbrowser", .does = "the index as text in its log"},
            {.function = 0x6401BFEE, .dll = "pluginbrowser", .does = "the order of a list on the screen"},
            {.function = 0x252BFD13, .dll = "pluginbrowser", .does = "the order of a list on the screen"},
            {.function = 0xC827826C, .dll = "pluginbrowser", .does = "the order of a list on the screen"},
            {.function = 0xCB5343DD, .dll = "pluginbrowser", .does = "the order of a list on the screen"},
            {.function = 0x316C1778, .dll = "immersivereading", .does = "sounds of the game's own, by the index of Skyrim.esm"},
            {.function = 0x4C930BD8, .dll = "windowsill", .does = "a field of its own object"},
            {.function = 0x9C0AC9A7, .dll = "ostimnet", .does = "whether a plugin is there"},
            {.function = 0xC21C119E, .dll = "ostimnet", .does = "the index as text"},
            {.function = 0xC18FE416, .dll = "isekaiheroskse", .does = "its plugin's records as text in its log"},
            {.function = 0xE8BF4587, .dll = "snapshot", .does = "the index as text"},
            {.function = 0x21357254, .dll = "sunthroughwindows", .does = "the index as text"},
            {.function = 0x5CB21678, .dll = "fashionpolice", .does = "the index as text"},
            {.function = 0x9E55AC43, .dll = "lsarng", .does = "the game's own plugins and its own, with numbers in its code"},
            {.function = 0x1D1E9655, .dll = "loadingflow", .does = "a sum over the load order, for a cache that is remade when it differs"},
            {.function = 0x345AABEB, .dll = "modex", .does = "sorts plugins by load order"},
            {.function = 0x9633F670, .dll = "modex", .does = "sorts plugins by load order, the other way around"},
            {.function = 0x915DF911, .dll = "oslaroused", .does = "the index of plugins it names, which do not share"},
            {.function = 0x8F0174AD, .dll = "skee64", .does = "writes the index beside a plugin's name in a preset"},
            {.function = 0x20D222EE, .dll = "po3_afterlife", .does = "the index of Dawnguard.esm, which never shares"},
            {.function = 0x1566D8BE, .dll = "po3_afterlife", .does = "the index of Dawnguard.esm, which never shares"},
            {.function = 0x4396EE7C, .dll = "beeingfemale", .does = "lists a plugin's quests, for its scripts"},
            {.function = 0x715A70EF, .dll = "beeingfemale", .does = "counts a plugin's quests, for its scripts"},
            {.function = 0x56586EBD, .dll = "mergemapper", .does = "writes a plugin's index in its log"},
            {.function = 0xCC730614, .dll = "devbench", .does = "lists the plugins with their indexes"},
            {.function = 0x0097D34D, .dll = "undaunted", .does = "a record of a plugin, for its scripts"},
            {.function = 0x0097D34D, .dll = "mundusform", .does = "a record of a plugin, for its scripts"},
            {.function = 0x6DBECDCB, .dll = "devbench", .does = "lists the plugins with their indexes, 1.43"},
            {.function = 0x27BD7979, .dll = "devbench", .does = "lists the plugins with their indexes, 1.43"},
            {.function = 0x8B461D73, .dll = "gourmetautopatch", .does = "which of its plugins loads later, 1.2.2"},
            {.function = 0x51A7173A, .dll = "smoothcam", .does = "a record of IFPVDetector.esl, which is light; its index is not used"},
            {.function = 0x67F3D602, .dll = "dyndolod", .does = "warns in its log when a plugin's index changed after the LOD was made"},
            {.function = 0x03F057E5, .dll = "vrfly", .does = "FormIDs of plugins that it names, in Skyrim VR"},
            {.function = 0x17470899, .dll = "vrfly", .does = "FormIDs of plugins that it names, in Skyrim VR"},
            {.function = 0x2A8ABDF2, .dll = "vrfly", .does = "FormIDs of plugins that it names, in Skyrim VR"},
            {.function = 0x31086089, .dll = "vrfly", .does = "FormIDs of plugins that it names, in Skyrim VR"},
            {.function = 0x320EC189, .dll = "vrfly", .does = "FormIDs of plugins that it names, in Skyrim VR"},
            {.function = 0x2B801681, .dll = "skyrimnet", .does = "a queue of its own"},
            {.function = 0x5C8CD239, .dll = "skyrimnet", .does = "letters, no FormID"},
            {.function = 0xEC6C02BB, .dll = "skyrimnet", .does = "letters, no FormID"},
            {.function = 0x4F4F1A76, .dll = "fellowship", .does = "records of its own plugin, whose numbers it has"},
            {.function = 0x8286A17A, .dll = "sexlabdefeat", .does = "whether a plugin it knows by name is active"},
            {.function = 0x68277773, .dll = "chim", .does = "an object of its own"},
        };
        // FreeCameraFramework uses an index as a number for the mod that calls it. It only compares that number with the one of the mod
        // that a camera path belongs to
        static constexpr std::uint32_t kHandles[] = {
            0x1E1F1855, 0x09F3495D, 0x49A393E4, 0x3B285B7C, 0xE6C3A84A, 0x07BDCE4F, 0x154CAB91, 0x4CFFE9AA, 0xDD94F961,
            0xF6815DE3, 0xDFC7C630, 0x35F43B1B, 0xBEBB71FD, 0x26445EEA, 0x7DA72064, 0x30763ADE, 0xA7085A40, 0x010F4BCA,
            0x8A3648B6, 0xF22A9312, 0x046C0B3E, 0x145CFD16, 0x13FC5F2F, 0x754BE298, 0xE8E37C15, 0x4A4D4873, 0xE69BC12D,
            0x428CBF8F, 0xCEB89CA9, 0xEC223927, 0x9586EC4B, 0x886AC39E, 0x4DAFA8BD, 0xCD6E01A7, 0xDBD20161, 0xDEBA6381,
            0x2DFAD26E, 0x7F312C4B, 0x1FB9BE31, 0x64836ACB, 0x4AF9F07A, 0x6D141B0B, 0x688074C8, 0x30ADEEBF, 0x1EA31699,
        };

        std::string name(dll);
        std::ranges::transform(name, name.begin(), [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (name.contains("freecameraframework") && std::ranges::contains(kHandles, function)) return "a number for the mod that calls";
        const auto* found =
            std::ranges::find_if(kReviewed, [&](const Function& one) { return one.function == function && name.contains(one.dll); });
        return found == std::end(kReviewed) ? nullptr : found->does;
    }
}
