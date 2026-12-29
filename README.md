# Index Mapper NG

An SKSE plugin for Skyrim Special Edition 1.5.97, 1.6.640, 1.6.1170, 1.6.1179 (GOG) and 1.7.104, and for Skyrim VR with SkyrimVRESL, that lets the game load more than 254 full plugins (ESM and ESP) and
more than 4,096 light plugins (ESL). No plugin file is changed, and no code of other mods.

**From version 1.2.0 on, every SKSE plugin that works with plugin indexes itself has to support Index Mapper NG. The game does not start with one that
does not, and a message lists them.** Hardly any does yet. Engine Fixes, MCM Helper, PapyrusUtil, RaceMenu, SPID and Base Object Swapper are among
those that stop the game now, so most load orders cannot use this version. It is there for authors who want to add support.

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

Many SKSE plugins work with indexes themselves, without calling the game. That goes wrong when plugins share an index. Versions before 1.2.0 changed the
code of such DLLs in memory. This one does not: Index Mapper NG reads the code of every loaded SKSE plugin at the start and changes none of it. Besides the
game it changes two DLLs, in memory: SKSE's own, and in Skyrim VR also SkyrimVRESL, which it needs there.

An SKSE plugin can be used when

- it does nothing with an index that would be wrong for plugins that share, or
- it says that it asks the map itself, through the [API](docs/API.md).

With any other one the game stops before it loads, also below the limits. Your saves have not been touched then. The message names up to 30 of them.
`IndexMapperNG.log` has all, with the reason for each.

**Please do not ask the authors of these mods for support.** Nothing is wrong with their mods, and nobody has to support this one.

If you play with 1.0.0 to 1.1.0 and have such a DLL, do not update: stay on the version you have, or [remove it](#removing-it) with that version.

### For authors of SKSE plugins

With the API your plugin asks the map which plugin a record is from, and works as before without Index Mapper NG.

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

When your plugin asks the map for everything, say so, or the game still stops:

```cpp
extern "C" __declspec(dllexport) bool IndexMapperNG_Aware = true;
```

With Index Mapper NG the DLL must not work with indexes itself then, nor through CommonLib's functions that do: the header lists them.
`IndexMapperNG.log` says how many places in the DLL still use an index. Those that only run without Index Mapper NG are fine.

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

**A playthrough from 1.1.0 or earlier with SKSE plugins that this version does not support: do this with 1.1.0, before you install 1.2.0.** Some of
these mods keep FormIDs in your saves, and only the versions before 1.2.0 can carry them over. 1.2.0 stops the game instead of losing them.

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
- A volume slider that a mod adds to the menu can go back to its default once when the sound category gets another number. With Engine
  Fixes' `bSaveAddedSoundCategories` it does not.
- Loading a plugin with a console command while the game runs is not supported.
- A DLL that takes a plugin from the list by a FormID's first byte, with the list and the lookup in functions of their own, gets one of the
  plugins that share the index, without a warning. Two that do are known, and stop the game.
- The index that a mod manager shows beside a plugin is not the game's, also below the limits. For a console command, take the FormID that
  the game shows.
- Crash Logger looks up the objects of a Papyrus stack trace by the first two digits of their FormIDs: with a shared index its log can
  describe another record there.
- The console's `mfg` can leave plugins out of its list, and the `help` of HelpExtender's first version, from GitHub, names one of two rooms of the
  same name whose plugins share an index.
- Mods for playing together that send FormIDs to another PC need the same map on both: copy `IndexMapperNG.map` with
  the save, or a record that has another number on one PC is taken for another there.
- The Save Doctor of Sky Save System Ultra does nothing while plugins share: it would take the entries of shared indexes in a save for missing
  plugins and repair the save.
- Above the limits, Mod Organizer 2, Vortex and LOOT keep every plugin active, by their source code; a start through one of them with
  so many was not tried. Vortex and LOOT warn: that can be ignored. LOOT before 0.20 can deactivate plugins when it sorts. Wrye Bash
  takes the plugins that load last off the active ones: do not use it above the limits.
- Not tested: what the game's Creations menu does to the list of active plugins above the limits. Keep a copy of `plugins.txt`.
- xEdit, the Creation Kit, DynDOLOD and other tools keep their own limits.
- Tools that read saves show the entry of a shared index and not its plugins. [How to read them](docs/SAVES.md).
- The game opens every plugin file in Data at the start, also inactive ones: 8,189 open files at most, together with
  logs and other files. Index Mapper NG raises the open file limit to 8,192, as Engine Fixes' `bMaxStdIO` does.
- A DLL that is no SKSE plugin itself, but comes with one, is not looked at.
- A DLL that uses an index in a way that would be right can stop the game all the same, when its code is not understood. Its author can export
  `IndexMapperNG_Aware`.
- Other game versions are not supported: Index Mapper NG is off there, and says so when that matters.
- Skyrim VR needs SkyrimVRESL, which gives that game light plugins. Without it no plugin shares. This part is new and nobody has
  played with it: it was checked in an emulator against the game's file.
  In VR, scripts that go through all plugins with `Game.GetModName` do not find those that share; `Game.GetModByName` does.
- Scripts that cut a record's number out of a FormID themselves get the number that the record has now.
- On 1.5.97 and 1.6.640 the game takes a full plugin's own records numbered 1 to 7FF for its own records, as it does without
  Index Mapper NG. With Backported Extended ESL Support, and in later versions, they are the plugin's.
- Index Mapper NG cannot simply be taken away during a playthrough: small plugins share from the first start with it. See *Removing it*.
- A playthrough from 1.0.0 or 1.0.1 keeps all plugins that share there already, also big ones. Giving them back an index of their own could break
  its saves. Only a new playthrough has the fewer sharing plugins of 1.1.0.
- When a load order grows until nothing else fits, some of the plugins that kept their index begin to share. That is safe for saves, but a
  record can get another number then, as when Index Mapper NG is added to a playthrough.
- Some mods keep FormIDs in files that belong to no single save. When a plugin gets another index, also when Index Mapper NG is added to a
  playthrough, they lose what they kept or take another record for it, as after a change of the load order in the unmodded game: EasyHarvest (the
  places that are left out and the items on its whitelist), SKSEKnockback (races and weapon keywords in its settings), SN_SexualMemories (the
  relationship map that was made for a person), RumourEngine (what a rumour is about, when that is not a person SkyrimNet knows), Prosperous Alchemy
  NG (ingredients it holds back), Bobbing Framework (settings files named by a FormID), Skyrim Modern UI (pictures of items), Dynamic Book Framework
  (books made while playing), Home Auto Sort (items without an editor ID), Kill Essentials (persons its settings leave out), Skyrim Fitting System (outfits of followers in an exported file), VR Custom Quickslots (what is on the slots) and Magic
  Tattoos UI (persons of a preview).
- A script that keeps a record's FormID as a number or a text in a variable has the old one after a plugin moved to another index, as after a
  change of the load order in the unmodded game. Variables that hold the record itself are right.
- An update that renumbers a mod's own records breaks saves, as in the unmodded game.

## Building and testing

Copy `local-env-TEMPLATE.cmake` to `local-env.cmake`, fill it in, then `pwsh -NoProfile -File build.ps1`.

- `test/map.ps1`: the map, its file and its restoring alone, no game.
- `test/dlls.ps1 <folder>`: how the DLLs in a folder use plugin indexes, no game. Without a folder: uses that must be found.
- `test/twice.py`: runs what DLLs do with indexes in an emulator, to test that what was found about them is right. The plugin itself does not change them.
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
- `src/Redirect.cpp`: finds the DLLs that cannot be used, and changes SKSE's own code, so that it asks the map.
- `src/Handler.h`: what a C++ function gets that runs in such a place.
- `src/ModPatches.cpp`: the patch for SKSE for Skyrim VR, and what the reading of the code cannot say about single DLLs.
- `src/Verify.cpp`, `src/Graph.cpp`, `src/Kept.cpp`, `src/Watch.cpp`: checks in the game, only in the test build.

## State

Version 1.2.0. Tested on 29 December 2026 in a copy of the game 1.6.1170 of its own, with test plugins and without other DLL mods, as those are what this
version refuses. "Wrong" is a record, owner, FormID, link, name or file that differs from what the plugin's file says; the test build compares them in the
running game.

| Test of 1.2.0 | Result |
|---|---|
| Test plugins that share, saved, and loaded after a restart with more of them sharing | 0 wrong |
| A real load order with its DLL mods | the game stops before it loads, and lists 145 DLLs |
| Engine Fixes | the game stops, and names it |
| Taking Index Mapper NG out, then a start without shared indexes | 0 wrong |
| Taking it out with a DLL that is not supported | the game stops, and nothing is changed |

The code that shares indexes is the same as in 1.1.0, which was tested further, from 26 to 29 December 2026: 1,000 full and 6,000 light plugins; saves after a
changed load order, updated and removed mods and a lost or damaged map; and the game versions 1.5.97 and 1.6.640, where the records below 800 that
these versions take for their own were wrong, with and without Index Mapper NG. These were not repeated with 1.2.0. On 1.6.1179, 1.7.104 and Skyrim VR
every place that is changed was found and read in the game's file, but the game was not started.
