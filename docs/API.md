# Using the API in your SKSE plugin

With Index Mapper NG several plugins can have the same index. The first two digits of a FormID no longer say which plugin a record is from, and
a record can have another number in the game than in its plugin file. The API answers both questions, for every plugin and every record.

You need one header and no library. Your plugin works as before for players without Index Mapper NG.

- [Do I need it?](#do-i-need-it)
- [Setup](#setup)
- [The functions](#the-functions)
- [Recipes](#recipes)
- [Tell Index Mapper NG that you use it](#tell-index-mapper-ng-that-you-use-it)
- [Rules](#rules)
- [Check your plugin](#check-your-plugin)
- [Questions](#questions)

## Do I need it?

Yes, if your plugin does one of these:

| Your code | Why it goes wrong |
|---|---|
| `formID >> 24`, or `(formID >> 12) & 0xFFF` for light plugins, to find the plugin | several plugins can have that index |
| `formID & 0xFFFFFF`, or `GetLocalFormID()`, to write a record into a file | the number can differ from the one in the plugin file |
| `(file->compileIndex << 24) \| number` to make a FormID | the record can have another number |
| `TESDataHandler::LookupForm(number, "MyMod.esp")` | the same |
| a table with a row for every index, or a sort by index | plugins that share would get the same row |
| a loop over `compiledFileCollection`, or `GetLoadedModCount()` | plugins that share are not in the game's own list |

No, if you only use forms you already have, `TESForm::LookupByID` with a FormID the game gave you, editor IDs, or `LookupModByName`.

Index Mapper NG changes most of these places in your DLL by itself, in memory. That is a workaround: it depends on how your DLL was compiled, and
your next build can look different to it. When it does not understand a place, it stops the game and names your DLL. It does not stop for a
DLL that uses the API: such a place is only a line in the log then, from version 1.0.1 on. Look there, and use the API for these places too.

## Setup

1. Copy [`IndexMapperNGAPI.h`](../include/IndexMapperNGAPI.h) into your project. It needs `<windows.h>`, C++11 and nothing else.
   The header is under the MIT license, so your project keeps its own. If the macros of `<windows.h>` are in your way, put `#undef GetObject`
   behind the include, and `#define NOMINMAX` before it.
2. Include it after CommonLib (or after your own declaration of `RE::TESFile`).
3. Ask for the API when SKSE sends `kDataLoaded`, or later:

```cpp
#include "IndexMapperNGAPI.h"

const IndexMapperNG::API* g_map = nullptr;  // null: not installed, do it as usual

void OnMessage(SKSE::MessagingInterface::Message* message) {
    if (message->type == SKSE::MessagingInterface::kDataLoaded) g_map = IndexMapperNG::Get();
}
```

`Get()` returns null when Index Mapper NG is not installed, and also when you ask before the plugins are loaded. So do not ask in
`SKSEPluginLoad` and keep that answer.

## The functions

| Function | Gives | When there is nothing to give |
|---|---|---|
| `FormID(plugin, number)` | the FormID a record has now, from the plugin's file name and the number in its file | `0`: the plugin is not active, or cannot have such a record |
| `Owner(formID)` | the plugin that a record belongs to | null: made in the game (`FF......`), or unknown |
| `Number(formID)` | the number the record has in its plugin file | |
| `Count()` | how many plugins are active, full and light together | |
| `Plugin(place)` | the plugin at that place, `0` to `Count() - 1`, in load order | null |
| `Place(plugin)` | the place of a plugin, different for every one | `0xFFFFFFFF`: not active |

- `FormID` takes the name in any case, and only the last six digits of the number count. You can pass `0x801` or `0x05000801`. For a light
  plugin the number is at most `0xFFF`: with a whole FormID of a light plugin (`FE123801`), pass `formID & 0xFFF`.
- `FormID` does not promise that the record exists: look it up and check for null, as always.
- `Owner` gives the plugin that *adds* a record, not the last one that changes it.
- `version` is 1. Later versions only add functions at the end. Check it before you use a function that came later.

## Recipes

Each has the usual way for players without Index Mapper NG beside it.

**A form from a plugin's name and a number**, as in a settings file:

```cpp
RE::TESForm* Find(const char* plugin, std::uint32_t number) {
    if (!g_map) return RE::TESDataHandler::GetSingleton()->LookupForm(number, plugin);
    const std::uint32_t formID = g_map->FormID(plugin, number);
    return formID ? RE::TESForm::LookupByID(formID) : nullptr;
}
```

**Write a form into a file**, so that it can be found again with any load order:

```cpp
std::string ToText(const RE::TESForm* form) {
    const RE::TESFile* file = g_map ? g_map->Owner(form->GetFormID()) : form->GetFile(0);
    if (!file) return {};  // made in the game: it has no plugin
    const std::uint32_t number = g_map ? g_map->Number(form->GetFormID()) : form->GetLocalFormID();
    return std::format("{}|0x{:X}", file->fileName, number);
}
```

**Is this record from that plugin?**

```cpp
bool IsFrom(const RE::TESForm* form, const RE::TESFile* file) {
    return g_map ? g_map->Owner(form->GetFormID()) == file : file->IsFormInMod(form->GetFormID());
}
```

**All active plugins**, as for a menu, and **a table with a row for each**:

```cpp
if (g_map) {
    std::vector<Row> rows(g_map->Count());
    for (std::uint32_t place = 0; place < g_map->Count(); ++place) rows[place].name = g_map->Plugin(place)->fileName;

    // the row of a record's plugin
    if (const RE::TESFile* file = g_map->Owner(formID)) rows[g_map->Place(file)].records.push_back(formID);
}
```

There can be more than 255 plugins: do not keep a place in one byte.

**A FormID in your co-save.** Do it as always. SKSE's `ResolveFormID` and `ResolveHandle` already use the map that belongs to the save:

```cpp
std::uint32_t saved = 0, formID = 0;
if (a_interface->ReadRecordData(saved) && a_interface->ResolveFormID(saved, formID)) { /* formID is right now */ }
```

Do not save an index, or a place, and use it in another session. Save the FormID, or the plugin's name with `Number`.

**A FormID on the screen.** Show the one the record has now. It is the one that works in the console. For a text that says which record it is in
its plugin, as in xEdit, show the plugin's name and `Number`.

## Tell Index Mapper NG that you use it

Using the API for some things is fine. Index Mapper NG goes on changing the rest of your DLL, and both work together.

Version 1.0.0 can still stop the game for a new build that uses the API for some things only, when it does not understand the rest. So start
the game once with your new build before you release it.

When you use it for *everything*, export this, and your code is left alone:

```cpp
extern "C" __declspec(dllexport) bool IndexMapperNG_Aware = true;
```

Then no code that runs with Index Mapper NG may use an index itself. That includes these functions of CommonLib:

- `TESForm::GetLocalFormID`
- `TESFile`: `IsFormInMod`, `GetFormID`, `GetRuntimeFormID`, `GetPartialIndex`, `GetCombinedIndex`, `GetCompileIndex`, `GetSmallFileCompileIndex`
- `TESDataHandler`: `LookupForm`, every other `Lookup...` except `LookupModByName`, `GetModIndex`, and every `GetLoaded...`

They are fine in the branch for players without Index Mapper NG, as in the recipes above.

## If you do not want to support it

Nobody has to. Export this, and Index Mapper NG never changes your code:

```cpp
extern "C" __declspec(dllexport) bool IndexMapperNG_NotSupported = true;
```

When plugins share an index already, or there are more than fit without that, the game then stops before it loads and tells the player to use
one of the two. Otherwise it starts without sharing, as without Index Mapper NG, and the log says why. You can also ask for this in an
[issue](https://github.com/ProxyNew/IndexMapperNG/issues), without a new version of your plugin.

Problems that players have with your plugin while Index Mapper NG is installed belong there too, not to you: send them on.

## If you make new records while the game runs

Records with a temporary FormID, `FF......`, need nothing. When you give new records FormIDs of your own full plugin, other plugins on the
same index could have those numbers. Export its name, and it gets an index that no other plugin has:

```cpp
extern "C" __declspec(dllexport) const char* IndexMapperNG_OwnIndex = "MyMod.esp";
```

- More than one: `"MyMod.esp|MyMod Copies.esp"`.
- It is read before the plugins are loaded, so it has to be there from the start: a constant, as above, not something you fill in later.
- Nothing else of the API is needed for it, and without Index Mapper NG nobody reads it.
- An index is taken for each of them. A light plugin has a slot of its own and does not need it, up to 4,096 light plugins.
- In a playthrough where the plugin shared before, it moves to an index of its own at the next start, and the saves follow. Records
  that your DLL made while it still shared are the exception: they are not kept. Nor are those from before a later move, which happens
  only when an update gives the plugin a record whose number another plugin had on that index.

## Rules

- **Ask from `kDataLoaded` on.** Before the plugins are loaded, the answer is null. If your code also runs earlier, call `Get()` each time there
  and do not keep a null.
- **You may keep the pointer** until the game is closed.
- **Ask again after the plugins are loaded again.** That only happens when the player downloads or removes Creations in the main menu. Places can
  change then, so do not keep them in a table that outlives the main menu.
- **Light plugins can share too**, with more than 4,096 of them. They then have a full FormID and not one with `FE`. Use `Owner` and `Number`, and no
  mask that depends on `FE`.
- **`RE::TESFile::fileName` is right for every plugin.** `compileIndex` of one that shares is the index it shares.

## Check your plugin

1. Start the game with Index Mapper NG and your plugin. Small full plugins that no DLL names share from the first start,
   you do not need 254 of them. One that your DLL names has an index of its own: take a record of another small plugin for step 3.
2. If you export `IndexMapperNG_Aware`, look into `Documents\My Games\Skyrim Special Edition\SKSE\IndexMapperNG.log`. It says how many places in your
   DLL still use an index. Those in the branch without Index Mapper NG are fine.
3. Try a record of a plugin that shares: find it by name and number, write it to your file, start again and read it back.
4. Start without Index Mapper NG once more. Everything must work as before.

## Questions

**Does my plugin depend on Index Mapper NG then?** No. `Get()` only looks whether the DLL is loaded.

**Does the GPL of Index Mapper NG apply to my plugin?** No. The header is under the MIT license, and nothing else is copied or linked.

**Is it slow?** The answers come from tables in memory. `FormID` looks the plugin up by name, so keep the FormID when you need it every frame.

**May I call it from another thread?** Yes, once the game is loaded. Nothing in the tables changes while playing.

**Does it work in Skyrim VR?** Yes, with SkyrimVRESL. It is the same header and the same functions.
