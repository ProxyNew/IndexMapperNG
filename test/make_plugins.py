"""Writes full plugins for a load order over the limit: python -I test/make_plugins.py <out folder> <count>

LimitNNN.esp each hold (raw FormIDs, own index written as 01):
  000D62 GLOB LimitNNN_A = NNN        001D62 GLOB LimitNNN_B = NNN + 1000   (same low 12 bits: B leaves the first slot)
  000D63 FLST LimitNNN_List: A, B, and A and B of the plugin before (a master)
  002D62 MISC LimitNNN_Misc           0ABCDE GLOB LimitNNN_Far = NNN + 2000
LimitNNN also overrides A of the plugin before with NNN + 5000, and puts one new record into its range (00F123).
Every tenth plugin holds an interior cell (raw 003D65, LimitNNN_Cell) with one placed MISC (raw 004D66) and one placed
tree (raw 00F200 + NNN); the plugin after
it overrides the cell and adds a second one (own raw 004D67).

With "updated" after the count: the same plugins in the opposite order, each with the plugin after it as master instead of
the one before, and every fifth with a new record far beyond the others (2ABCDE), as after an update of the mod. What a
save made with the first set holds must still be right. Every sixteenth (3, 19, ...) is a light plugin now with only A left:
the save's other FormIDs of it must be refused, B's low 12 bits are A's. (The checks of values and links at the menu are for the first set.)

With "varied": the first set, but each plugin has record numbers of its own, as real mods do (varied() below, and in Verify.cpp).

With "light" after the count: LightNNNN.esp, light plugins. Every fourth (3, 7, ...) has no records of its own and sets the
global of the plugin before to NNNN + 50000. The others hold
  800 GLOB = NNNN    801 MISC    802 FLST: 800, 801, and 800 of the last such plugin before
and every hundredth an interior cell (803) with its MISC (804) and that plugin's (805) placed.

With "lands": <count> big plugins LandNN.esp as new lands are, which all use the same record numbers, and two add-ons for each:
  000800 QUST LandNN_Quest, started with the game, so in Data/SEQ/LandNN.seq too (the folder's Data goes beside the plugins)
  000801 to 007D30 MISC, worth NN * 100000 + number LandNN_AddM.esp: those from M * 100h + 1000h on, 256 of them, a billion more;
                                                     and an own FLST 000800 of these

With "stories": <count> plugins StoryNN.esp with the same record numbers, and an add-on for each:
  800 QUST   801 DLBR of 800   802 DIAL of 801 with INFO 803, linked to 802 and to 900, which only every other plugin has
  808 LTEX with the grass 809 and a missing one, 902
  804 NPC_ with one package of the game's and 901, as 900   805 WRLD with the named cell 806 (StoryNN_Out)   807 LCTN, where 804 is
  StoryNN_Add.esp: a DLBR 801 of its master's quest and topic, and 807 without 804
A game that takes 900 for the number it was made of never ends at the start

With "kept": <count> plugins KeepNN.esp with the same record numbers, for what a playthrough keeps (src/Kept.cpp does it all, and looks after a load):
  810 MGEF   811 SPEL   812 BOOK   813 FACT   814 FLST   815 WTHR   816 ALCH   817 MISC   818 CONT
  819 the cell KeepNN_Cell with 820, the container, and four things: 821 to disable, 822 to delete, 823 to own, 824 to leave alone
  825 NPC_, in the cell as 826   827 KEYM   828 LVLI, empty   829 QUST with one alias, empty
Every fourth (3, 7, ...) has the master flag: what is in its cell is in memory only while the player is there
With "dropped": the same after an update of Keep07 that has 814, 821, 822 and 823 no more
"""
import struct
import sys
from pathlib import Path


def sub(kind, data):
    return kind + struct.pack("<H", len(data)) + data


def rec(kind, form, body, flags=0):
    return kind + struct.pack("<IIIIHH", len(body), flags, form, 0, 44, 0) + body


def group(label, kind, body):
    return b"GRUP" + struct.pack("<I", len(body) + 24) + label + struct.pack("<III", kind, 0, 0) + body


def text(value):
    return value.encode() + b"\0"


def glob(form, name, value):
    return rec(b"GLOB", form, sub(b"EDID", text(name)) + sub(b"FNAM", b"f") + sub(b"FLTV", struct.pack("<f", value)))


def cell(form, name, refs):
    """refs: (FormID, base FormID, x), and ACHR behind them for a person"""
    body = sub(b"EDID", text(name)) + sub(b"DATA", struct.pack("<H", 1)) + sub(b"XCLL", bytes(92)) + sub(b"LTMP", bytes(4))
    placed = b"".join(rec(kind[0] if kind else b"REFR", ref, sub(b"NAME", struct.pack("<I", base)) + sub(b"DATA", struct.pack("<6f", x, 0, 0, 0, 0, 0)))
                      for ref, base, x, *kind in refs)
    children = group(struct.pack("<I", form), 6, group(struct.pack("<I", form), 9, placed))
    raw = form & 0xFFFFFF
    return group(struct.pack("<I", raw % 10), 2, group(struct.pack("<I", raw % 100 // 10), 3, rec(b"CELL", form, body) + children))


def compacted(number):
    head = sub(b"HEDR", struct.pack("<fII", 1.7, 1, 0xFFF)) + sub(b"CNAM", text("test")) + sub(b"MAST", text("Skyrim.esm")) + sub(b"DATA", bytes(8))
    return rec(b"TES4", 0, head, 0x200) + group(b"GLOB", 0, glob(0x01000D62, f"Limit{number:03}_A", number))


KEYS = [0x000D62, 0x000D63, 0x001D62, 0x002D62, 0x0ABCDE, 0x00F123, 0x003D65, 0x004D66, 0x004D67, 0x00F200]


def varied(number, raw):
    """The last three digits differ in every record of the set, and how far the numbers reach differs by plugin"""
    key = 9 if 0xF200 <= raw < 0xF400 else KEYS.index(raw)
    pages = [0, 0, 1 + number % 5, 2 + number % 7, 0x20 + number * 3 % 200, 0xF, 3, 4, 4, 0xF]
    return pages[key] << 12 | 0x100 + number * 12 + key


def plugin(number, count, updated, vary=False):
    if updated and number % 16 == 3:
        return compacted(number)
    near = number + 1 if updated else number - 1
    before = f"Limit{near:03}.esp" if 0 <= near < count and not (updated and near % 16 == 3) else None
    masters = ["Skyrim.esm"] + ([before] if before else [])
    of = varied if vary else lambda number, raw: raw
    own, last = len(masters) << 24, 1 << 24
    name = f"Limit{number:03}"
    globs = glob(own | of(number, 0x000D62), name + "_A", number) + glob(own | of(number, 0x001D62), name + "_B", number + 1000)
    globs += glob(own | of(number, 0x0ABCDE), name + "_Far", number + 2000)
    listed = [own | of(number, 0x000D62), own | of(number, 0x001D62)]
    if updated and number % 5 == 0:
        globs += glob(own | 0x2ABCDE, name + "_New", number + 3000)
    if before:
        globs += glob(last | of(near, 0x000D62), f"Limit{near:03}_A", number + 5000)
        globs += glob(last | of(near, 0x00F123), f"Limit{near:03}_From{number:03}", number + 6000)
        listed += [last | of(near, 0x000D62), last | of(near, 0x001D62)]
    body = group(b"GLOB", 0, globs)
    body += group(b"MISC", 0, rec(b"MISC", own | of(number, 0x002D62), sub(b"EDID", text(name + "_Misc")) + sub(b"OBND", bytes(12)) +
                                 sub(b"FULL", text(name + " thing")) + sub(b"MODL", text("Clutter\\Common\\Bucket02a.nif")) +
                                 sub(b"DATA", struct.pack("<If", number, 1))))
    if number % 10 == 0:
        body += group(b"CELL", 0, cell(own | of(number, 0x003D65), name + "_Cell", [(own | of(number, 0x004D66), own | of(number, 0x002D62), 0.0), (own | of(number, 0x00F200 + number), 0x00109716, 200.0)]))
    elif number % 10 == 1 and not updated:
        body += group(b"CELL", 0, cell(last | of(near, 0x003D65), f"Limit{number - 1:03}_Cell", [(own | of(number, 0x004D67), own | of(number, 0x002D62), 100.0)]))
    body += group(b"FLST", 0, rec(b"FLST", own | of(number, 0x000D63), sub(b"EDID", text(name + "_List")) +
                                 b"".join(sub(b"LNAM", struct.pack("<I", form)) for form in listed)))
    head = sub(b"HEDR", struct.pack("<fII", 1.7, 12, 0x2ABCDF if updated else 0x0ABCDF)) + sub(b"CNAM", text("test"))
    head += b"".join(sub(b"MAST", text(master)) + sub(b"DATA", bytes(8)) for master in masters)
    return rec(b"TES4", 0, head) + body


def light(number):
    name = f"Light{number:04}"
    before = number - (2 if number % 4 == 0 else 1)
    masters = ["Skyrim.esm"] + ([f"Light{before:04}.esp"] if number else [])
    own, last = len(masters) << 24, 1 << 24
    if number % 4 == 3:
        body = group(b"GLOB", 0, glob(last | 0x800, f"Light{before:04}_A", number + 50000))
    else:
        body = group(b"GLOB", 0, glob(own | 0x800, name + "_A", number))
        body += group(b"MISC", 0, rec(b"MISC", own | 0x801, sub(b"EDID", text(name + "_Misc")) + sub(b"OBND", bytes(12)) +
                                     sub(b"FULL", text(name + " thing")) + sub(b"MODL", text("Clutter\\Common\\Bucket02a.nif")) +
                                     sub(b"DATA", struct.pack("<If", number, 1))))
        if number % 100 == 0:
            body += group(b"CELL", 0, cell(own | 0x803, name + "_Cell", [(own | 0x804, own | 0x801, 0.0)] + ([(own | 0x805, last | 0x801, 50.0)] if number else [])))
        listed = [own | 0x800, own | 0x801] + ([last | 0x800] if number else [])
        body += group(b"FLST", 0, rec(b"FLST", own | 0x802, sub(b"EDID", text(name + "_List")) +
                                     b"".join(sub(b"LNAM", struct.pack("<I", form)) for form in listed)))
    head = sub(b"HEDR", struct.pack("<fII", 1.7, 12, 0x810)) + sub(b"CNAM", text("test"))
    head += b"".join(sub(b"MAST", text(master)) + sub(b"DATA", bytes(8)) for master in masters)
    return rec(b"TES4", 0, head, 0x200) + body


def head(masters, count, flags=0):
    data = sub(b"HEDR", struct.pack("<fII", 1.7, count, 0x7D31)) + sub(b"CNAM", text("test"))
    return rec(b"TES4", 0, data + b"".join(sub(b"MAST", text(master)) + sub(b"DATA", bytes(8)) for master in masters), flags)


def misc(form, name, value, kind=b"MISC"):
    return rec(kind, form, sub(b"EDID", text(name)) + sub(b"OBND", bytes(12)) + sub(b"DATA", struct.pack("<If", value, 0)))


def lands(out, count):
    names = []
    (out / "Data/SEQ").mkdir(parents=True, exist_ok=True)
    for land in range(count):
        name = f"Land{land:02}"
        quest = rec(b"QUST", 0x01000800, sub(b"EDID", text(name + "_Quest")) + sub(b"DNAM", struct.pack("<HBBII", 1, 50, 0, 0, 0)) + sub(b"NEXT", b"") + sub(b"ANAM", bytes(4)))
        things = b"".join(misc(1 << 24 | raw, f"{name}_{raw:X}", land * 100000 + raw) for raw in range(0x801, 0x7D31))
        (out / f"{name}.esp").write_bytes(head(["Skyrim.esm"], 0x7530) + group(b"MISC", 0, things) + group(b"QUST", 0, quest))
        (out / f"Data/SEQ/{name}.seq").write_bytes(struct.pack("<I", 0x01000800))
        names.append(name + ".esp")
        for add in range(2):
            of = range(0x1000 + add * 0x100, 0x1100 + add * 0x100)
            things = b"".join(misc(1 << 24 | raw, f"{name}_{raw:X}", land * 100000 + raw + 10**9) for raw in of)
            listed = rec(b"FLST", 0x02000800, sub(b"EDID", text(f"{name}_Add{add}_List")) + b"".join(sub(b"LNAM", struct.pack("<I", 1 << 24 | raw)) for raw in of))
            (out / f"{name}_Add{add}.esp").write_bytes(head(["Skyrim.esm", name + ".esp"], 260) + group(b"MISC", 0, things) + group(b"FLST", 0, listed))
            names.append(f"{name}_Add{add}.esp")
    (out / "Plugins.txt").write_text("".join(f"*{name}\n" for name in names), newline="\r\n")


PACKAGE = 0x10fb3f  # DefaultBardStayAtCurrentLocation


def stories(out, count):
    names = []
    def ids(*forms): return struct.pack(f"<{len(forms)}I", *forms)
    for story in range(count):
        name = f"Story{story:02}"
        own = lambda raw: 1 << 24 | raw
        quest = rec(b"QUST", own(0x800), sub(b"EDID", text(name + "_Quest")) + sub(b"DNAM", struct.pack("<HBBII", 0, 50, 0, 0, 0)) + sub(b"NEXT", b"") + sub(b"ANAM", bytes(4)))
        def branch(form, title): return rec(b"DLBR", form, sub(b"EDID", text(title)) + sub(b"QNAM", ids(own(0x800))) + sub(b"TNAM", ids(0)) + sub(b"DNAM", ids(0)) + sub(b"SNAM", ids(own(0x802))))
        info = rec(b"INFO", own(0x803), sub(b"ENAM", bytes(4)) + sub(b"CNAM", bytes(1)) + sub(b"TCLT", ids(own(0x802))) + sub(b"TCLT", ids(own(0x900))))
        topic = rec(b"DIAL", own(0x802), sub(b"EDID", text(name + "_Topic")) + sub(b"PNAM", struct.pack("<f", 50)) + sub(b"BNAM", ids(own(0x801))) + sub(b"QNAM", ids(own(0x800))) + sub(b"DATA", bytes(4)) +
                    sub(b"SNAM", b"CUST") + sub(b"TIFC", ids(1))) + group(ids(own(0x802)), 7, info)
        person = rec(b"NPC_", own(0x804), sub(b"EDID", text(name + "_Person")) + sub(b"OBND", bytes(12)) + sub(b"ACBS", bytes(24)) + sub(b"RNAM", ids(0x13746)) + sub(b"PKID", ids(PACKAGE)) + sub(b"PKID", ids(own(0x901))) +
                     sub(b"CNAM", ids(0x13176)) + sub(b"DNAM", bytes(52)))
        outside = rec(b"CELL", own(0x806), sub(b"EDID", text(name + "_Out")) + sub(b"DATA", bytes(2)) + sub(b"XCLC", bytes(12)))
        world = rec(b"WRLD", own(0x805), sub(b"EDID", text(name + "_World")) + sub(b"DATA", bytes(1)) + sub(b"NAM0", struct.pack("<2f", -4096, -4096)) + sub(b"NAM9", struct.pack("<2f", 8192, 8192))) + \
            group(ids(own(0x805)), 1, group(bytes(4), 4, group(bytes(4), 5, outside)))
        def place(more): return rec(b"LCTN", own(0x807), sub(b"EDID", text(name + "_Place")) + more)
        ground = rec(b"LTEX", own(0x808), sub(b"EDID", text(name + "_Ground")) + sub(b"TNAM", ids(0)) + sub(b"HNAM", bytes(2)) + sub(b"SNAM", bytes(1)) + sub(b"GNAM", ids(own(0x809))) + sub(b"GNAM", ids(own(0x902))))
        plant = rec(b"GRAS", own(0x809), sub(b"EDID", text(name + "_Grass")) + sub(b"OBND", bytes(12)) + sub(b"DATA", bytes(32)))
        only = b"".join(misc(own(raw), f"{name}_{raw:X}", raw) for raw in range(0x900, 0x904)) if story % 2 else b""
        (out / f"{name}.esp").write_bytes(head(["Skyrim.esm"], 20) + (group(b"MISC", 0, only) if only else b"") + group(b"LTEX", 0, ground) + group(b"GRAS", 0, plant) + group(b"QUST", 0, quest) + group(b"DLBR", 0, branch(own(0x801), name + "_Branch")) + group(b"DIAL", 0, topic) +
            group(b"NPC_", 0, person) + group(b"WRLD", 0, world) + group(b"LCTN", 0, place(sub(b"LCUN", ids(own(0x804), 0, own(0x807))))))
        (out / f"{name}_Add.esp").write_bytes(head(["Skyrim.esm", name + ".esp"], 4) + group(b"DLBR", 0, branch(2 << 24 | 0x801, name + "_Add_Branch")) + group(b"LCTN", 0, place(sub(b"RCUN", ids(own(0x804))))))
        names += [name + ".esp", name + "_Add.esp"]
    (out / "Plugins.txt").write_text("".join(f"*{name}\n" for name in names), newline="\r\n")


def kept(out, count, dropped):
    names = []
    for keep in range(count):
        name, own = f"Keep{keep:02}", lambda raw: 1 << 24 | raw
        def one(kind, raw, title, body): return group(kind, 0, rec(kind, own(raw), sub(b"EDID", text(f"{name}_{title}")) + body))
        bounds, full = sub(b"OBND", bytes(12)), sub(b"FULL", text(name))
        effect = sub(b"EFID", struct.pack("<I", own(0x810))) + sub(b"EFIT", struct.pack("<fII", 1 + keep, 0, 50000))
        data = bytearray(152)
        struct.pack_into("<IfIii", data, 0, 2, 1.0, 0, -1, -1)
        struct.pack_into("<IiII", data, 0x40, 0, 32, 0, 0)  # a value (carry weight) of whoever casts it, once
        struct.pack_into("<II", data, 0x50, 1, 0)
        struct.pack_into("<i", data, 0x58, -1)
        body = one(b"MGEF", 0x810, "Effect", full + sub(b"DATA", bytes(data))) + \
            one(b"SPEL", 0x811, "Spell", bounds + full + sub(b"SPIT", struct.pack("<IIIfIIffI", 1, 1, 0, 0, 1, 0, 0, 0, 0)) + effect) + \
            one(b"BOOK", 0x812, "Book", bounds + full + sub(b"DESC", text("x")) + sub(b"DATA", struct.pack("<BBHIIf", 0, 0, 0, 0, 1, 0))) + \
            one(b"FACT", 0x813, "Faction", sub(b"DATA", bytes(4)) + b"".join(sub(b"RNAM", struct.pack("<I", rank)) for rank in range(6))) + \
            (b"" if dropped and keep == 7 else one(b"FLST", 0x814, "List", b"")) + one(b"WTHR", 0x815, "Weather", sub(b"DATA", bytes(19))) + \
            one(b"ALCH", 0x816, "Drink", bounds + full + sub(b"DATA", bytes(4)) + sub(b"ENIT", bytes(20)) + effect) + \
            group(b"MISC", 0, misc(own(0x817), name + "_Misc", keep)) + one(b"CONT", 0x818, "Chest", bounds + sub(b"DATA", bytes(5))) + \
            one(b"NPC_", 0x825, "Person", bounds + sub(b"ACBS", struct.pack("<I10H", 0, 0, 0, 1, 0, 0, 100, 0, 0, 0, 0)) + sub(b"RNAM", struct.pack("<I", 0x13746)) +
                sub(b"CNAM", struct.pack("<I", 0x13176)) + sub(b"DNAM", bytes(52)) + sub(b"NAM6", struct.pack("<f", 1)) + sub(b"NAM7", struct.pack("<f", 50))) + \
            group(b"KEYM", 0, misc(own(0x827), name + "_Key", keep, b"KEYM")) + one(b"LVLI", 0x828, "Loot", bounds + sub(b"LVLD", bytes(1)) + sub(b"LVLF", bytes(1))) + \
            one(b"QUST", 0x829, "Quest", sub(b"DNAM", struct.pack("<HBBII", 0, 50, 0, 0, 0)) + sub(b"NEXT", b"") + sub(b"ANAM", struct.pack("<I", 1)) +
                sub(b"ALST", bytes(4)) + sub(b"ALID", text("Thing")) + sub(b"FNAM", struct.pack("<I", 2)) + sub(b"VTCK", bytes(4)) + sub(b"ALED", b""))  # the alias may stay empty
        refs = [(own(0x820), own(0x818), 0)] + [(own(raw), own(0x817), raw - 0x800) for raw in ((0x824,) if dropped and keep == 7 else (0x821, 0x822, 0x823, 0x824))]
        refs.append((own(0x826), own(0x825), 100, b"ACHR"))
        (out / f"{name}.esp").write_bytes(head(["Skyrim.esm"], 40, keep % 4 == 3) + body + group(b"CELL", 0, cell(own(0x819), name + "_Cell", refs)))
        names.append(name + ".esp")
    (out / "Plugins.txt").write_text("".join(f"*{name}\n" for name in names), newline="\r\n")


def main():
    out, count = Path(sys.argv[1]), int(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    if sys.argv[3:] == ["lands"]:
        lands(out, count)
        return
    if sys.argv[3:] == ["stories"]:
        stories(out, count)
        return
    if sys.argv[3:] in (["kept"], ["dropped"]):
        kept(out, count, sys.argv[3] == "dropped")
        return
    if sys.argv[3:] == ["light"]:
        for number in range(count):
            (out / f"Light{number:04}.esp").write_bytes(light(number))
        (out / "Plugins.txt").write_text("".join(f"*Light{number:04}.esp\n" for number in range(count)), newline="\r\n")
        return
    updated = sys.argv[3:] == ["updated"]
    vary = sys.argv[3:] == ["varied"]
    for number in range(count):
        (out / f"Limit{number:03}.esp").write_bytes(plugin(number, count, updated, vary))
    order = reversed(range(count)) if updated else range(count)
    (out / "Plugins.txt").write_text("".join(f"*Limit{number:03}.esp\n" for number in order), newline="\r\n")


main()
