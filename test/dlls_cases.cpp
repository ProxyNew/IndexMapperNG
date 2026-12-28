// Ways to use a plugin index that a mod's DLL can have. test/dlls.ps1 without a folder builds this file and looks at the result: each use
// has to be found, and to be either one that is changed or one that stops the game (UNKNOWN). The script has the numbers of each kind.
//
// The compiler's options are those of a release build. Each function marked CASE is one that a mod could have; the others are what cases
// call. __declspec(noinline) keeps functions apart, and the writes to sink keep the compiler from joining or leaving out code.
// CASES_VR: 1 are cases for Skyrim VR, 2 is one where it cannot be followed where the DLL keeps SkyrimVRESL's lists.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <immintrin.h>
#include <vector>

// The parts of the game's TESFile that are used: name at 58h, flags at 438h, index at 478h, slot at 47Ah
struct File {
    char a[0x58];
    char name[0x3E0];
    uint32_t flags;
    char b[0x3C];
    uint8_t index;
    char c;
    uint16_t slot;
};

// TESDataHandler: the list of full plugins at D70h, and how many there are at D80h
struct Data {
    char a[0xD70];
    File** files;
    char b[8];
    uint32_t n;
};

#define CASE extern "C" __declspec(dllexport) __declspec(noinline)
volatile int sink;
#ifdef CASES_VR

// Skyrim VR: the list itself is in the game's data, behind its size; and SkyrimVRESL hands out lists of its own
struct List {
    File* file;
    List* next;
};

// TESDataHandler of Skyrim VR
struct DataVR {
    char a[0xD60];
    List all;
    uint32_t n;
    File* files[255];
};

// What SkyrimVRESL hands out
struct Lists {
    File** files;
    uint32_t room[2];
    uint32_t n;
    File** lights;
    uint32_t lightRoom[2];
    uint32_t lightCount;
};
extern "C" __declspec(dllimport) void* __stdcall GetModuleHandleA(const char*);
extern "C" __declspec(dllimport) void* __stdcall GetProcAddress(void*, const char*);
extern "C" __declspec(dllexport) int SKSEPlugin_Version = 1;
extern "C" __declspec(dllexport) bool SKSEPlugin_Load(void*) { return true; }
Lists* lists;
__declspec(noinline) Lists** Itself(Lists** at) { return at; }  // as in builds that are not optimized

// SkyrimVRESL's lists by the function that it exports
__declspec(noinline) Lists* Get() {
    if (!*Itself(&lists))
        if (const auto give =
                reinterpret_cast<Lists* (*)()>(GetProcAddress(GetModuleHandleA("skyrimvresl"), "GetCompiledFileCollectionExtern")))
            *Itself(&lists) = give();
    return *Itself(&lists);
}
#if CASES_VR == 2  // where the lists are is not to be followed from here on
struct Holds {
    char a[0x30];
    Lists* lists;
};
CASE void Hidden(Holds* to) { to->lists = Get(); }
#else
struct Interface {
    virtual uint32_t Build() = 0;
    virtual Lists* Files() = 0;
};
struct Asks {
    Interface* (*get)(uint32_t) = nullptr;
};
Interface* vresl;

// SkyrimVRESL's interface by a message through SKSE
CASE void Asked(bool (*const* send)(uint32_t, uint32_t, void*, uint32_t, const char*)) {
    Asks asks;
    (*send)(1, 0xEACB2BEF, &asks, 8, "SkyrimVRESL");
    if (asks.get) vresl = asks.get(1);
}

// The lists from that interface
CASE const File* Light(uint32_t slot) { return vresl && slot < vresl->Files()->lightCount ? vresl->Files()->lights[slot] : nullptr; }

// Loops over the list, by index and by address
CASE const File* Search(DataVR* d, const char* name) {
    for (uint32_t i = 0; i < d->n; ++i)
        if (!std::strcmp(d->files[i]->name, name)) return d->files[i];
    return nullptr;
}
CASE int Count(DataVR* d) {
    int n = 0;
    for (File** at = d->files; at != d->files + d->n; ++at) n += (*at)->flags & 1;
    return n;
}

// The same with SkyrimVRESL's list
CASE const File* SearchHanded(const char* name) {
    const Lists* all = Get();
    for (uint32_t i = 0; i < all->n; ++i)
        if (!std::strcmp(all->files[i]->name, name)) return all->files[i];
    return nullptr;
}

// The plugin of a form, by the first byte of its FormID
CASE const char* PluginOf(DataVR* d, uint32_t* form) { return d->files[form[5] >> 24]->name; }
CASE const char* PluginHanded(uint32_t* form) {
    sink = 1;
    return lists->files[form[5] >> 24]->name;
}

// The same, where another function takes the plugin from the list
__declspec(noinline) const char* Name(DataVR* d, uint8_t i) {
    sink = 2;
    return i < d->n ? d->files[i]->name : nullptr;
}
CASE int Length(DataVR* d, uint32_t* form) {
    const char* name = Name(d, form[5] >> 24);
    return name ? int(std::strlen(name)) : 0;
}

// A plugin by a number that comes from anywhere
CASE File* Given(DataVR* d, uint32_t* wanted) {
    File** files = d->files;
    return files[*wanted];
}

// Takes the place of a plugin among all of the game's files for its index
CASE uint8_t Place(DataVR* d, const char* name) {
    uint8_t n = 0;
    for (List* at = &d->all; at; at = at->next, ++n)
        if (!std::strcmp(at->file->name, name)) return n;
    return 0xFF;
}
#endif
#else

// The index goes into a lambda, by value and by reference
__declspec(noinline) bool Run(const std::function<bool(uint32_t)>& f, uint32_t id) {
    sink = 1;
    return f(id);
}
CASE bool Lambda(File* f, uint32_t id) {
    uint8_t i = f->index;
    return Run(
        [=](uint32_t x) {
            sink = 2;
            return x >> 24 == i;
        },
        id);
}
CASE bool LambdaRef(File* f, uint32_t id) {
    uint32_t i = f->index;
    return Run(
        [&](uint32_t x) {
            sink = 2;
            return x >> 24 == i;
        },
        id);
}

// The index is kept in a list
struct P {
    File* f;
    uint8_t i;
};
CASE void Push(std::vector<P>& v, File* f) { v.push_back({f, f->index}); }

// The index is the fifth argument, which is on the stack
__declspec(noinline) bool Five(int a, int b, int c, int d, uint32_t i, uint32_t id) {
    sink = a + b + c + d;
    return id >> 24 == i;
}
CASE bool Fifth(File* f, uint32_t id) { return Five(sink, 2, 3, 4, f->index, id); }

// Whose record it is, by the first byte in its place
CASE bool Mask(File* f, uint32_t id) { return (id & 0xFF000000) == (uint32_t(f->index) << 24); }

// Whose record it is, by the first and the last FormID with an index
CASE bool Range(File* f, uint32_t id) {
    uint32_t base = uint32_t(f->index) << 24;
    return id >= base && id <= (base | 0xFFFFFF);
}

// A function that says whether a plugin has an index
__declspec(noinline) bool Is(File* f, uint32_t i) {
    sink = 3;
    return f->index == i;
}
CASE bool Finder(File* f, uint32_t id) { return Is(f, id >> 24); }

// The first byte is a FormID's only on one of two ways
CASE File* Merged(Data* d, uint32_t* form) {
    uint32_t i = 0xFF;
    if (form) {
        sink = 4;
        i = form[5] >> 24;
    }
    return d->files[i];
}
extern "C" __declspec(dllexport) int SKSEPlugin_Version = 1;
extern "C" __declspec(dllexport) bool SKSEPlugin_Load(void*) { return true; }

// Finds a plugin by its index: called by Search, SearchMade and Tail
__declspec(noinline) File* Get(Data* d, uint32_t i) {
    sink = 5;
    for (uint32_t k = 0; k < d->n; ++k)
        if (d->files[k] && d->files[k]->index == i) return d->files[k];
    return nullptr;
}

// A record's number for a plugin file that the DLL writes, behind the place of its plugin among that file's masters
CASE uint32_t Filed(const File* f, uint32_t formID, uint32_t place) {
    return (formID & (f->flags & 0x200 ? 0xFFF : 0xFFFFFF)) | place << 24;
}

// A plugin by the first digits of a FormID, FE and the slot for a light one
CASE bool Named(uint32_t formID, uint32_t name) { return name == (formID & (formID >> 25 == 0x7F ? 0xFEFFF000 : 0xFF000000)); }

// The index of a plugin that a loop finds by its name
CASE int Search(Data* d, const char* name) {
    for (uint32_t i = 0; i < d->n; ++i)
        if (File* f = Get(d, i); f && !std::strcmp(f->name, name)) return int(i);
    return -1;
}

// The same, and that number is put into a FormID
CASE uint32_t SearchMade(Data* d, const char* name, uint32_t raw) {
    for (uint32_t i = 0; i < d->n; ++i)
        if (File* f = Get(d, i); f && !std::strcmp(f->name, name)) return i << 24 | raw;
    return 0;
}

// The plugin of a form, by a function that finds it. The call is the last thing, so it is a jump
CASE File* Tail(Data* d, uint32_t* form) { return Get(d, form[5] >> 24); }

// The same with a function that takes it from the list
__declspec(noinline) File* At(Data* d, uint8_t i) {
    sink = 6;
    return d->files[i];
}
CASE const File* TailAt(Data* d, uint32_t id) { return At(d, id >> 24); }
bool seen[256];
uint8_t last;
uint32_t kept;
const char* names[256];

// A table with a place for each index
CASE void Seen(File* f) {
    sink = 7;
    seen[f->index] = true;
}

// Compared with a FormID, and kept as well
CASE bool OwnerKept(File* f, uint32_t id) {
    const uint8_t i = f->index;
    last = i;
    return id >> 24 == i;
}

// The index or something else
CASE bool Either(File* f, uint32_t id, uint32_t other) {
    const uint32_t i = f ? f->index : other;
    return id >> 24 == i;
}

// Reckoned with
CASE uint32_t Next(File* f) { return f->index + 1; }
CASE uint32_t Hash(File* f, uint32_t h) { return (h ^ f->index) * 16777619; }

// Kept shifted up
CASE void High(File* f) {
    sink = 8;
    kept = uint32_t(f->index) << 24;
}

// A table of the DLL's own by the first byte of a FormID
CASE const char* NameOf(uint32_t* form) {
    sink = 9;
    return names[form[5] >> 24];
}

// The table is in another function, which gets the plugin
__declspec(noinline) void Sorted(File* f) {
    sink = 11;
    seen[f->index] = true;
}
CASE void MaybeSorted(File* f) {
    if (f) Sorted(f);
}

// The index goes to a virtual function, or comes from one
struct Sender {
    virtual void Send(uint32_t) = 0;
};
CASE void Sends(File* f, Sender* to) {
    if (f->index != 0xFF) to->Send(f->index);
}
struct Gives {
    virtual uint8_t Index(File* f) { return f->index; }
};
CASE void* MakesGives() { return new Gives; }

// A list of indexes
CASE int AllBut(File** files, int count, uint8_t* out) {
    int n = 0;
    for (int i = 0; i < count; ++i)
        if (std::strcmp(files[i]->name, "Skyrim.esm")) out[n++] = files[i]->index;
    return n;
}

// A record's number as the key of a table: it is reckoned with for the place, and compared
struct Form {
    char a[0x14];
    uint32_t id;
};
struct Node {
    Node* next;
    uint32_t key;
    int value;
};
CASE int Keyed(Node** table, const Form* form) {
    const uint32_t key = form->id & 0xFFFFFF;
    for (Node* at = table[key * 0x9E3779B1u >> 20]; at; at = at->next)
        if (at->key == key) return at->value;
    return 0;
}

// A record as text, with its plugin's name
CASE int Writes(File* f, uint32_t id, char* out) { return std::sprintf(out, "%s|%06X", f->name, id & 0xFFFFFF); }

// The index as text, from another function
__declspec(noinline) uint8_t IndexOf(File* f) {
    sink = 12;
    return f ? f->index : 0xFF;
}
CASE int Text(File* f, char* out) { return std::sprintf(out, "%02X", IndexOf(f)); }

// Two ways meet between the read of the index and the sum, but the number is at hand where the index is read
CASE uint32_t Meets(File* f, uint32_t raw) {
    sink = 13;
    uint32_t slot;
    if (f->flags & 0x200) {
        slot = 0xFE000u | f->slot;
    } else {
        slot = f->index;
        sink = 14;
    }
    raw += slot << 12;
    sink = 15;
    return raw;
}

// Two entries of one list, of which only one is a FormID's
CASE bool TwoPlaces(Data* d, uint32_t* form, uint32_t other) {
    File** files = d->files;
    return files[form[5] >> 24] == files[other];
}

// The number is needed again as it was after the sum
CASE int Finds(File** files, int count, uint32_t raw, uint32_t* wanted) {
    for (int i = 0; i < count; ++i)
        if (((uint32_t(files[i]->index) << 24) | raw) == *wanted) return i;
    return -1;
}

// One of two plugins' indexes, put together with a number
CASE uint32_t EitherOfTwo(File* f, File* g, uint32_t raw, bool c) {
    uint32_t i;
    if (c) {
        sink = 16;
        i = uint32_t(f->index) << 24;
    } else {
        sink = 17;
        i = uint32_t(g->index) << 24;
    }
    sink = 18;
    return i | raw;
}

// The number out of a FormID that is in no form but a key. It is known for one as its mask is chosen by whether the plugin is light
int (*print)(char*, size_t, const char*, ...) = std::snprintf;
#define TEN     \
    sink += 1;  \
    sink += 2;  \
    sink += 3;  \
    sink += 4;  \
    sink += 5;  \
    sink += 6;  \
    sink += 7;  \
    sink += 8;  \
    sink += 9;  \
    sink += 10;
CASE void Exported(const uint32_t* key, const uint32_t* end, char* out) {
    for (; key != end; ++key) {
        TEN TEN
        print(out, 9, "%08X", *key & ((*key & 0xFF000000) == 0xFE000000 ? 0xFFF : 0xFFFFFF));
        TEN TEN
    }
}

// The first byte of a FormID, compared with that of another record or a number for "no record"
CASE int Tracked(Form* own, Form** all, int count) {
    const uint32_t top = own ? own->id >> 24 : 0xFE;
    int n = 0;
    for (int i = 0; i < count; ++i)
        if (all[i]->id && all[i]->id >> 24 != top) ++n;
    return n;
}

// Whether two records are of one plugin
CASE bool SamePlugin(uint32_t* a, uint32_t* b) {
    sink = 19;
    return a[5] >> 24 == b[5] >> 24;
}

// The list's offset depends on the version of the game. Jumps come in right before and after the read, so the only room is behind it
volatile uint8_t version;
CASE int Listed(Data* d, File** other) {
    File** files;
    Sorted(*other);
    if (version == 4) {
        sink = 20;
        files = other;
    } else {
        std::size_t at = 0xD70;
        if (version == 3) {
            Sorted(*other);
            at = 0;
        }
        files = *reinterpret_cast<File***>(reinterpret_cast<char*>(d) + at);
    }
    int found = 0;
    if (files)
        for (uint32_t i = 0; i < 9; ++i)
            if (files[i]) found += std::strcmp(files[i]->name, "Skyrim.esm") == 0;
    return found;
}

// The offset is chosen without a jump
CASE File* ListedAt(Data* d) {
    const std::size_t at = version == 3 ? 0 : 0xD70;
    sink = 21;
    return (*reinterpret_cast<File***>(reinterpret_cast<char*>(d) + at))[1];
}

// A FormID for another load order, by a table of the DLL's own
CASE uint32_t Moved(const uint8_t* table, uint32_t id) { return uint32_t(table[id >> 24]) << 24 | (id & 0xFFFFFF); }

// Two small functions with no padding between them. Nothing leads from the first into the second, which takes the number out of a FormID
CASE bool CutMade(uint32_t id) { return (id & 0xFF000000) == 0xFF000000; }
CASE uint32_t CutNumber(uint32_t id) { return id >> 24 == 0xFE ? id & 0xFFF : id & 0xFFFFFF; }

// Takes a plugin that is in the light list for a light one, whose numbers have three digits, as moreHUD does
__declspec(noinline) File* Light(char* d, const char* name) {
    sink = 23;
    File** files = *reinterpret_cast<File***>(d + 0xD88);
    for (uint32_t i = 0; i < *reinterpret_cast<uint32_t*>(d + 0xD98); ++i)
        if (std::strcmp(files[i]->name, name) == 0) return files[i];
    return nullptr;
}
CASE uint32_t LightNumber(char* d, const char* name, uint32_t id) { return Light(d, name) ? id & 0xFFF : id & 0xFFFFFF; }

// A record's number without its plugin's index, as compilers write it with /arch:AVX2: andn
CASE uint32_t LocalNumber(const File* f, const uint32_t* id) {
    sink = 24;
    uint32_t index = uint32_t(f->index) << 24;
    if (f->flags & 0x200) index += uint32_t(f->slot) << 12;
    return _andn_u32(index, *id);
}

// Whether two records are of one plugin, as Clang writes it: a ^ b < 1000000h
CASE bool OfOnePlugin(const uint32_t* a, const uint32_t* b) {
    sink = 25;
    return (a[5] ^ b[5]) < 0x1000000;  // at 14h in a form
}

// The first digits of a FormID, as a name for its plugin
CASE uint32_t Base(uint32_t id) {
    sink = 22;
    return id & (id >> 24 == 0xFE ? 0xFFFFF000 : 0xFF000000);
}
#endif
