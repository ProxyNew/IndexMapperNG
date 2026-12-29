# Index Mapper NG

An SKSE plugin for Skyrim Special Edition 1.5.97, 1.6.640, 1.6.1170, 1.6.1179 (GOG) and 1.7.104, and for Skyrim VR with SkyrimVRESL, that lets the game load more than 254 full plugins (ESM and ESP) and
more than 4,096 light plugins (ESL). No plugin file and no DLL file is changed.

## How it works

The game gives a full plugin one of 254 indexes and a light plugin one of 4,096 slots. The index is the first two digits
of each of its FormIDs, the other six are the record's number in the plugin file. Most plugins use few of the 16 million
numbers they could have.

Small full plugins *share* indexes, however few there are, so that they do not change on the day a playthrough passes the limit.
Plugins with more than 4,096 records of their own, with a record numbered 0, or that a DLL names keep an index of their own. They share only
when there is no other way to stay within 254. A plugin that shares already in a playthrough goes on sharing.
Light plugins keep their slots, and share full indexes only when there are more than 4,096.
Records keep their numbers. Only where two plugins on one index have
the same number does one of the two records get another. The *map* says which record is whose, and which number it has in
its file. The game's own code, SKSE, scripts (`Game.GetFormFromFile`) and saves all go through the map.

- A record that a settings file, a script or a DLL names by its number keeps it. All records of a plugin that a DLL names
  keep theirs. When such a name turns up only after the record got another number (a new or updated mod), its plugin moves
  to where the record has its own number again. If there is no room for that, it stays, and the map answers with the right
  record. The same goes for a new plugin that fits nowhere else.
- A plugin whose script compares `Game.GetModByName` with a FormID keeps an index of its own. So do the base game's files and
  those a DLL makes records in while playing (Dynamic Persistent Forms), which any DLL [can ask for](docs/API.md#if-you-make-new-records-while-the-game-runs). When a plugin shares
  already and needs this later, after an update of a mod, it moves to an index without others.
- Scripts that go through all plugins with `Game.GetModCount` and `Game.GetModName` find those that share as well, 254 names in all, first those
  that anything names.
- In the game's list of plugins a shared index is an empty entry named `IndexMapperNG <...>.esm`. It exists in memory and in
  the plugin list of saves only.

## Other DLLs

Many SKSE plugins work with indexes themselves, without calling the game. When plugins share, Index Mapper NG reads the code
of every loaded SKSE plugin at the start and changes these places, in memory only:

| What the DLL does | What it gets |
|---|---|
| Asks whether a record is a plugin's (SPID, KID) | yes only for that plugin's records |
| Asks whether two records are of one plugin | yes only when they are |
| Looks up the plugin of a FormID by its index | the plugin that has the record |
| Makes a FormID of a plugin and a number | the FormID the record has now |
| Takes the number out of a FormID, to write or show it with the plugin's name | the number in the plugin file |

When a DLL uses an index in a way that Index Mapper NG does not understand, and does not use the [API](docs/API.md), the game stops before loading with a message that
names the DLL. Nothing has been changed then. As long as a playthrough has
no plugins that share and is below the limits, the game does not stop: it starts without sharing, and the log says why.

The log lists the DLLs that were changed. Please report a problem with one of them [here](https://github.com/ProxyNew/IndexMapperNG/issues)
first and not to its author, who has nothing to do with the change. An author who does not want it can
[turn it off](docs/API.md#if-you-do-not-want-to-support-it).

A crash log shows a changed place as an address outside of any DLL, and may list fewer callers below it.

### For authors of SKSE plugins

**Please update your plugin to use the API.** The changes in memory are a temporary workaround: they depend on how a DLL was compiled, and an
update of it can make them fail, which stops the game. A plugin that asks the map itself has no such problem, and works as before without
Index Mapper NG.

**[The guide to the API](docs/API.md)** has the setup, every function, examples to copy and how to check your plugin. In short: copy
[IndexMapperNGAPI.h](include/IndexMapperNGAPI.h), which is under the MIT license, into your project. From `kDataLoaded` on:

```cpp
if (const auto* map = IndexMapperNG::Get()) {                       // null without Index Mapper NG
    const std::uint32_t formID = map->FormID("MyMod.esp", 0x801);  // plugin and number to FormID
    const RE::TESFile* plugin = map->Owner(formID);                // whose record is it?
    const std::uint32_t number = map->Number(formID);              // the number to write into a file
}
```

`Count`, `Plugin` and `Place` list the active plugins with a place of its own for each: use it where you would keep an
index. The answers are right for every plugin, whether it shares or not, and also when nothing shares.

There are two ways to use it:

- **For some things only.** Index Mapper NG goes on changing the rest of the DLL's code. Both work together.
- **For everything.** Export `IndexMapperNG_Aware`, and the DLL's code is left alone:

  ```cpp
  extern "C" __declspec(dllexport) bool IndexMapperNG_Aware = true;
  ```

  With Index Mapper NG the DLL must not work with indexes itself then, nor through CommonLib's functions that do: the header lists
  them. `IndexMapperNG.log` says how many places in the DLL still use an index. Those that only run without Index Mapper NG are fine.

## The map

`IndexMapperNG.map` in the save folder remembers, by plugin name, which index and numbers each sharing plugin has. Every
save carries a copy in its SKSE file (`.skse`), so keep that file with the save.

- What a plugin was given it keeps, whatever happens to the load order. Records that an update adds are placed beside
  the others. The numbers of a removed plugin are not given to another.
- When the map is missing, damaged or older than the saves, the start of the game restores it from the newest that have
  it, and logs it. A damaged one is kept as `IndexMapperNG.map.damaged-<number>`. When none of them has a map, a missing one
  is started anew and a damaged one stops the game with a message.
- Each save names the map it was made with. With a map that lacks its plugins, those count as missing: its FormIDs are
  refused and never lead to another record.
- Saves from another PC or profile need a save folder without a map of its own: the start then takes the map from their
  `.skse` files. Beside another map they are reported as missing plugins.
- When the map is missing and a `.skse` file cannot be read, as with a cloud folder that is offline, the game stops with a message.

There is nothing to set. `Documents\My Games\Skyrim Special Edition\SKSE\IndexMapperNG.log` says how many plugins share, whether a
map was restored, and what went wrong when something did.

## Removing it

1. Deactivate plugins until there are no more than 254 full and 4,096 light ones. As in the normal game, what a save has of them is lost.
2. Put a file named `IndexMapperNG-remove.txt` into `Data\SKSE\Plugins`. Every plugin gets an index of its own at the next start.
3. Load each save you want to keep, and save it again. The game says that the new save does not need Index Mapper NG any more. Older
   saves still do.
4. Remove Index Mapper NG and that file.

Mods that keep FormIDs in files of their own can lose track, as after any change of the load order.

Do not go back from 1.0.1 or later to 1.0.0 in a playthrough: records that a DLL made while playing can be lost.

## Known limits

- `Game.GetModName` and the functions beside it, asked with an index taken from a FormID, give the name, author or description of the shared
  index and not of the plugin. `Game.GetLightModByName` does not find a light plugin that shares, which needs more than 4,096 light ones.
- A grass cache made before the load order changed works when it is complete. Beside cells without a cache a wrong kind of grass can show, as
  in the unmodded game: complete it or delete it.
- Not tested: grass in the distance that DynDOLOD makes from a grass cache. The game writes the numbers it uses itself into the cache.
- Where Base Object Swapper before 3.4 swaps something with a chance, the thing nearby and its distant model from DynDOLOD can differ.
- A volume slider that a mod adds to the menu can go back to its default once when the sound category gets another number. With Engine
  Fixes' `bSaveAddedSoundCategories` it does not.
- Loading a plugin with a console command while the game runs is not supported.
- CHIM 4 and its server know the records of a plugin that shares by the name of the shared index, `IndexMapperNG <index> <n>.esm`, and the
  number a record has now. What its server remembers of such a plugin's NPCs starts anew when Index Mapper NG is added or the
  plugin moves to another index. A setting of CHIM that names such a plugin finds nothing. It also reads the plugin files at every start,
  as it does not use its cache of them.
- A DLL that has room for 255 plugins only shows an incomplete list. It does not take one record for another. Miin's crash text
  has `IndexMapperNG <index>.esm` for a plugin that shares an index.
- A DLL that takes a plugin from the list by a FormID's first byte, with the list and the lookup in functions of their own, gets one of the
  plugins that share the index, without a warning. JContainers NG 0.2.1 and SkyrimNet did, and are changed; no other is known.
- The index that a mod manager shows beside a plugin is not the game's, also below the limits. For a console command, take the FormID that
  the game shows.
- Crash Logger looks up the objects of a Papyrus stack trace by the first two digits of their FormIDs: with a shared index its log can
  describe another record there.
- The console's `mfg` can leave plugins out of its list, and the `help` of HelpExtender's first version, from GitHub, names one of two rooms of the
  same name whose plugins share an index.
- Mods for playing together that send FormIDs to another PC, such as OStim Together, need the same map on both: copy `IndexMapperNG.map` with
  the save, or a record that has another number on one PC is taken for another there.
- The Save Doctor of Sky Save System Ultra does nothing while plugins share: it would take the entries of shared indexes in a save for missing
  plugins and repair the save.
- Above the limits, Mod Organizer 2, Vortex and LOOT keep every plugin active, by their source code; a start through one of them with
  so many was not tried. Vortex and LOOT warn: that can be ignored. LOOT before 0.20 can deactivate plugins when it sorts. Wrye Bash
  takes the plugins that load last off the active ones: do not use it above the limits.
- Not tested: what the game's Creations menu does to the list of active plugins above the limits. Keep a copy of `plugins.txt`.
- A DLL that uses indexes in a way that is not understood, and does not use the API, stops the game with a message. So does one that makes FormIDs
  where the map cannot be asked, when a record that files ask for by number has another one and there is no room to move
  its plugin. The mods that are known to stop it are [listed below](#mods-that-stop-the-game).
- xEdit, the Creation Kit, DynDOLOD and other tools keep their own limits.
- Tools that read saves show the entry of a shared index and not its plugins. [How to read them](docs/SAVES.md).
- The game opens every plugin file in Data at the start, also inactive ones: 8,189 open files at most, together with
  logs and other files. Index Mapper NG raises the open file limit to 8,192, as Engine Fixes' `bMaxStdIO` does.
- A DLL that is no SKSE plugin itself, but comes with one, is not changed.
- Other game versions are not supported: Index Mapper NG is off there, and says so when that matters.
- Skyrim VR needs SkyrimVRESL, which gives that game light plugins. Without it no plugin shares. This part is new and nobody has
  played with it: it was checked in an emulator against the game's file.
  In VR, scripts that go through all plugins with `Game.GetModName` do not find those that share; `Game.GetModByName` does.
- Scripts that cut a record's number out of a FormID themselves get the number that the record has now. SexLab Aroused NG's export for KID
  then writes a number that KID does not find.
- On 1.5.97 and 1.6.640 the game takes a full plugin's own records numbered 1 to 7FF for its own records, as it does without
  Index Mapper NG. With Backported Extended ESL Support, and in later versions, they are the plugin's.
- Index Mapper NG cannot simply be taken away during a playthrough: small plugins share from the first start with it. See *Removing it*.
- A playthrough from 1.0.0 or 1.0.1 keeps all plugins that share there already, also big ones. Giving them back an index of their own could break
  its saves. Only a new playthrough has the fewer sharing plugins of 1.1.0.
- When a load order grows until nothing else fits, some of the plugins that kept their index begin to share. That is safe for saves, but a
  record can get another number then, as when Index Mapper NG is added to a playthrough.
- A preset that RaceMenu saves has a list of plugins by index, which names one of those that share an index. RaceMenu reads
  it only from presets of old versions; new ones have the plugin's name with every face part.
- Some mods keep FormIDs in files that belong to no single save. When a plugin gets another index, also when Index Mapper NG is added to a
  playthrough, they lose what they kept or take another record for it, as after a change of the load order in the unmodded game: EasyHarvest (the
  places that are left out and the items on its whitelist), SKSEKnockback (races and weapon keywords in its settings), SN_SexualMemories (the
  relationship map that was made for a person), RumourEngine (what a rumour is about, when that is not a person SkyrimNet knows), Prosperous Alchemy
  NG (ingredients it holds back), Bobbing Framework (settings files named by a FormID), Skyrim Modern UI (pictures of items), Dynamic Book Framework
  (books made while playing), Home Auto Sort (items without an editor ID), Dynamic Wind (settings files
  named by a FormID), Kill Essentials (persons its settings leave out), Skyrim Fitting System (outfits of followers in an exported file), VR Custom Quickslots (what is on the slots) and Magic
  Tattoos UI (persons of a preview).
- A script that keeps a record's FormID as a number or a text in a variable has the old one after a plugin moved to another index, as after a
  change of the load order in the unmodded game. Variables that hold the record itself are right.
- OMilkEconomy and SunHelm Individual Follower Needs get their FormIDs carried over when the game loads. After such a change OMilkEconomy writes
  its own file only once the game is saved.
- An update that renumbers a mod's own records breaks saves, as in the unmodded game.

### Mods that stop the game

About 1,800 DLLs of SKSE plugins were looked at, and about 550 more in builds for other game versions. What these do with indexes is not
understood, or cannot be answered safely. The log names the place. Other versions of them may differ.

- Neuro-Skyrim Integration, which has FormIDs of one load order written into it, Skyrim Coop, OStim, JContainers NG and Costume Expansion Framework in other builds than the
  known ones when their code differs there, and Skyrim Platform as built for the Thornswood server (the one on Nexus works).
- On 1.5.97: Auto Harvest SE 1.0.6, Block Steal SE 0.8, GetWet 0.3.1, JContainers 4.0.0 alpha (4.1 and later work), QUI 0.2.1 and 0.3.0, a
  RaceMenu development build of 2019 (0.4.16 works), Survival Control Panel 1.0.3.

SexLab and OStim for 1.5.97 were not looked at.

## Building and testing

Copy `local-env-TEMPLATE.cmake` to `local-env.cmake`, fill it in, then `pwsh -NoProfile -File build.ps1`.

- `test/map.ps1`: the map, its file and its restoring alone, no game.
- `test/dlls.ps1 <folder>`: how the DLLs in a folder use plugin indexes, no game. Without a folder: uses that must be found.
- `test/twice.py`: runs what DLLs do with indexes in an emulator, with and without sharing, and compares.
- `build.ps1 -Verify`, `test/make_plugins.py` and `test/run.sh`: a sealed game that checks records, links, cells, names,
  saves and co-saves, and writes the counts to `IndexMapperNG.log`. `test/all.sh` is the whole series.

### Reading the source

Each file begins with a comment that says what it is for and in which order things happen. Start with the one in `src/Engine.cpp`, which goes from the start of the game to a loaded save. For other DLLs, start with `src/Redirect.cpp`.

- `src/main.cpp`: the entry point. Passes the messages of SKSE on.
- `src/Engine.cpp`: the game. Chooses which plugins share an index, and changes the game's functions that turn numbers in files into FormIDs.
- `src/Map.cpp`: the map. Which record of which plugin has which number on a shared index, and the file with that.
- `src/Named.cpp`: finds the plugins that settings and scripts of other mods name, so that these keep their numbers.
- `src/API.cpp`: the functions for authors of other DLLs, see [docs/API.md](docs/API.md).
- `src/Dlls.cpp`: reads the machine code of other DLLs and finds where they use an index. Changes nothing.
- `src/Redirect.cpp`: changes these places, so that they ask the map.
- `src/Handler.h`: what a C++ function gets that runs in such a place.
- `src/ModPatches.cpp`: patches for single mods, one row for each. `src/ModPatches.h` explains a row.
- `src/Verify.cpp`, `src/Graph.cpp`, `src/Kept.cpp`, `src/Watch.cpp`: checks in the game, only in the test build.

## State

Version 1.1.0. Tested in copies of the game of their own, from 26 to 29 December 2026: 1.6.1170 with everything below, 1.5.97 and
1.6.640 with the rows that name them. On 1.6.1179 and 1.7.104 every place that is changed was found and read in the game's file, but the game
was not started with it. The same goes for Skyrim VR. "Wrong" is a record,
owner, FormID, link, name or file that differs from what the plugin's file says; the test build compares them in the running game.

| Test | Result |
|---|---|
| A real load order with its DLL mods, about 1,200 plugins made to share | 353,673 records' owners, 18,456 voice and 4,173 face file names: 0 wrong |
| The same, 40 minutes of outdoor travel | no crash, 0 wrong |
| 1.1.0: a real load order with its DLL mods and 111 full plugins, of which 81 share; with 320 test plugins more; and a playthrough from 1.0.1 | 0 wrong; in the first no record has another number |
| 1,000 full and 6,000 light test plugins, saved and loaded again | 0 wrong |
| Saves after a changed load order, updated mods, a removed mod, a lost, damaged or older map, and Index Mapper NG added later | 0 wrong |
| 1.5.97 and 1.6.640: 320 full plugins on 13 shared indexes, saved, loaded after a restart | 0 wrong, but for the records below 800 that these versions take for their own, with and without Index Mapper NG |
| 1.5.97 with RaceMenu, PapyrusUtil, Immersive Equipment Displays and SkyPatcher, the same way | 0 wrong |
| Engine Fixes; OpenPapyrus, also added to a playthrough | no crash, 0 wrong |
| Backported Extended ESL Support 1.4 on 1.5.97 and 1.6.640 | 0 wrong |
| Frame time on the same outdoor trip, with and without sharing | 17.4 ms for a normal frame in both |
| Start to the main menu, 1,222 plugins of which 109 share, three starts each | 61.2 s, and 58.8 s without the mod |
| A plugin with an index of its own for records that a DLL makes, also when it shared before | the records are kept by saves, also when Index Mapper NG is removed |
| Taking Index Mapper NG out, then a start without shared indexes | 0 wrong |
| Smart Harvest: collections of items by plugin, saved, loaded, and loaded with another load order | each item in its own plugin's collection. The game can crash when it is quit: Smart Harvest's own thread still asks for the menus then, which are gone |

DLL mods are checked in batches that Index Mapper NG has not seen: its first answer is written down, then compared with the DLL's instructions.
Each mistake that was found is fixed or listed under the known limits. The game's own code was read twice in
the same way, by readers who did not know of each other's results: about 2,300 functions that can have to do with FormIDs or the list of plugins.
