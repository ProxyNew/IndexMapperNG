"""Copies the active plugins and the DLL mods of a Mod Organizer 2 profile for a sealed launch; nothing is written there.

copy_mods.py <instance folder> <plugins folder> <files folder> [mod names to leave out, one per line in a file]
The first gets every active plugin and Creation but the base five, and Plugins.txt; the second, for WITH of run.sh, what DLL mods read:
Data's SKSE, Interface, MCM, Scripts and Seq folders and rule files (*_*.ini), and Engine Fixes' preloader. Of mods with
a DLL also all else they have, archives too; of others no meshes, textures or archives.
"""
import os
import re
import shutil
import struct
import sys
from pathlib import Path

base, plugins, files = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
left_out = {line.strip().lower() for line in Path(sys.argv[4]).read_text(encoding="utf-8").splitlines()} if sys.argv[4:] else set()
profile = base / "profiles" / "Default"
lines = lambda name: (profile / name).read_text(encoding="utf-8-sig").splitlines()
game = re.search(r"^gamePath=(?:@ByteArray\()?(.*?)\)?$", (base / "ModOrganizer.ini").read_text(encoding="utf-8"), re.M)[1].replace("\\\\", "\\")
mods = [base / "mods" / line[1:] for line in lines("modlist.txt") if line.startswith("+") and line[1:].strip().lower() not in left_out]

found, taken, preloader = {}, {}, None
for folder in [base / "overwrite", *mods, Path(game) / "Data"]:  # the first one wins
    if not folder.is_dir():
        continue
    if (folder / "Root" / "d3dx9_42.dll").is_file():
        preloader = folder / "Root" / "d3dx9_42.dll"
    dlls = any((folder / "SKSE" / "Plugins").glob("*.dll"))
    for entry in os.scandir(folder):
        low = entry.name.lower()
        if low.endswith((".esp", ".esm", ".esl")):
            found.setdefault(low, entry.path)
        elif folder == Path(game) / "Data":
            continue
        elif low in ("skse", "interface", "mcm", "scripts", "seq") and entry.is_dir():
            for path in Path(entry.path).rglob("*"):
                if path.is_file() and path.suffix.lower() not in (".psc", ".pdb", ".log", ".dmp"):
                    taken.setdefault(str(path.relative_to(folder)).lower(), (path, path.relative_to(folder)))
        elif dlls and entry.is_dir() and low not in ("root", "source", "fomod"):  # the assets of a DLL's own mod
            for path in Path(entry.path).rglob("*"):
                if path.is_file():
                    taken.setdefault(str(path.relative_to(folder)).lower(), (path, path.relative_to(folder)))
        elif dlls and low.endswith((".bsa", ".ini")) and low != "meta.ini":
            taken.setdefault(low, (Path(entry.path), Path(entry.name)))
        elif low.endswith(".ini") and "_" in low:
            taken.setdefault(low, (Path(entry.path), Path(entry.name)))

core = {"skyrim.esm", "update.esm", "dawnguard.esm", "hearthfires.esm", "dragonborn.esm"}
active = [line[1:].strip() for line in lines("plugins.txt") if line.startswith("*")]
# The game loads the Creations of Skyrim.ccc that are there without Plugins.txt, before its plugins
creations = [name.strip() for name in (Path(game) / "Skyrim.ccc").read_text(encoding="utf-8-sig").splitlines()]
active = list({name.lower(): name for name in creations + active if name.lower() not in core and name.lower() in found}.values())
known = core | {name.lower() for name in active}
for name in active:
    with open(found[name.lower()], "rb") as file:
        header = file.read(struct.unpack_from("<I", file.read(24), 4)[0])
    at = 0
    while at < len(header):
        kind, length = struct.unpack_from("<4sH", header, at)
        master = header[at + 6:at + 6 + length].rstrip(b"\0").decode("cp1252", "replace")
        if kind == b"MAST" and master.lower() not in known:
            sys.exit(f"{name} needs {master}, which is not active: the game would not start")
        at += 6 + length
plugins.mkdir(parents=True)
for name in active:
    shutil.copyfile(found[name.lower()], plugins / name)
(plugins / "Plugins.txt").write_text("".join(f"*{name}\n" for name in active), encoding="cp1252", newline="\r\n")
size = 0
for source, relative in taken.values():
    target = files / "Data" / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    size += source.stat().st_size
if preloader:
    shutil.copyfile(preloader, files / preloader.name)
count = sum(name.endswith(".dll") for name in taken)
print(f"{len(active)} plugins; {len(taken)} files, {count} DLLs, {size >> 20} MB")
