// keep() on the real exe, without starting it: the finder of src\keep_root.h, then the engine's own code run on a
// made-up object in a mapped copy of the image (no entry point, no imports, nothing written to the file).
//   cl /nologo /O2 /EHsc /std:c++17 tools\keep_test.cpp /Fe:keep_test.exe
//   keep_test "<...>\MotorTown-Win64-Shipping.exe"
#include <windows.h>
#include <cstdio>
#include <vector>
#include "../src/keep_root.h"

static int failed;
static void check(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failed = 1;
}
static uint8_t* ripTarget(uint8_t* ins, int len) { return ins + len + *(int32_t*)(ins + len - 4); }
template <class T> static void put(void* at, T v) {
    DWORD old;
    VirtualProtect(at, sizeof v, PAGE_READWRITE, &old);
    *(T*)at = v;
}

int wmain(int ac, wchar_t** av) {
    if (ac < 2) { printf("keep_test <game exe>\n"); return 2; }
    auto base = (uint8_t*)LoadLibraryExW(av[1], nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!base) { printf("FAIL  cannot map the exe (%lu)\n", GetLastError()); return 1; }
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uint8_t* text = nullptr; size_t size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (!memcmp(sec[i].Name, ".text", 6)) { text = base + sec[i].VirtualAddress; size = sec[i].Misc.VirtualSize; }
    ULONGLONG t0 = GetTickCount64();
    keeproot::Found f = keeproot::findSetRootFlags(text, size);
    printf("      matches %d, AddToRoot callers %d, exe+%llx, %llu ms\n", f.matches, f.callers,
           f.fn ? (unsigned long long)(f.fn - base) : 0ull, GetTickCount64() - t0);
    if (!f.fn) { check(false, "SetRootFlags found"); return 1; }
    check(true, "SetRootFlags found");

    // fail safe: changed code, two copies, no callers -> nothing
    std::vector<uint8_t> a(f.fn, f.fn + 64);
    check(!keeproot::findSetRootFlags(a.data(), a.size()).fn, "no callers: refused");
    std::vector<uint8_t> b(a);
    for (int i = 0; i < 10; i++) {
        const uint8_t site[] = {0xBA, 0, 0, 0, 0x40, 0xE8};
        b.insert(b.end(), site, site + 6);
        int32_t rel = -(int32_t)(b.size() + 4);
        b.insert(b.end(), (uint8_t*)&rel, (uint8_t*)&rel + 4);
    }
    check(keeproot::findSetRootFlags(b.data(), b.size()).fn == b.data(), "the function with callers: found");
    std::vector<uint8_t> c(b), d(b);
    c[37] ^= 1;  // a byte of the RootFlags constant
    check(!keeproot::findSetRootFlags(c.data(), c.size()).fn, "changed code: refused");
    d.insert(d.end(), a.begin(), a.end());
    check(!keeproot::findSetRootFlags(d.data(), d.size()).fn, "two matches: refused");

    // Below is the layout of build 1146 only: the statics SetRootFlags uses, read out of its own instructions.
    auto fn = (uint8_t*)f.fn;
    uint8_t *lock = fn + 0x0f, *enter = fn + 0x18, *roots = fn + 0x4f, *leave = fn + 0x2a2;
    if (f.fn - base != 0x191ab50) { printf("      another build: the run on a made-up object is skipped\n"); return failed; }
    put(ripTarget(enter, 6), (void*)&EnterCriticalSection);
    put(ripTarget(leave, 6), (void*)&LeaveCriticalSection);
    InitializeCriticalSection((CRITICAL_SECTION*)ripTarget(lock, 7));
    auto set = ripTarget(roots, 7);  // TSet<int32> GRoots, as its constructor leaves it, with room so nothing allocates
    static int32_t elements[8 * 3];
    memset(set, 0, 0x50);
    *(void**)set = elements;
    *(int32_t*)(set + 0x0c) = 8;     // ArrayMax
    *(int32_t*)(set + 0x2c) = 128;   // MaxBits
    *(int32_t*)(set + 0x30) = -1;    // FirstFreeIndex

    struct Object { uint64_t vtable; int32_t flags, index; } o1{0, 0, 4242}, o2{0, 0, 7}, o3{0, 0, 99};
    struct Item { void* object; int32_t flags, cluster, serial, refs; };
    auto setRoot = (bool(__fastcall*)(Item*, int))fn;
    constexpr int kRootSet = 1 << 30, kNative = 1 << 25;
    auto num = [&] { return *(int32_t*)(set + 8); };

    Item byHand{&o2, kRootSet, 0, 0, 0};  // what keep() did up to loader v8
    setRoot(&byHand, kRootSet);
    check(num() == 0, "a bit set by hand: the engine then never adds it to GRoots (the bug)");

    Item kept{&o1, 1, 0, 0, 0};  // 1 = a reachability flag
    bool changed = setRoot(&kept, kRootSet);
    check(changed && kept.flags == (kRootSet | 1), "SetRootFlags sets RootSet and leaves the other flags");
    check(num() == 1 && elements[0] == 4242, "SetRootFlags puts the object's index into GRoots");
    check(!setRoot(&kept, kRootSet) && num() == 1, "twice: no second entry");

    Item native{&o3, kNative, 0, 0, 0};
    setRoot(&native, kRootSet);
    check(num() == 1 && (native.flags & kRootSet), "already a root by another flag: the bit only");
    auto cs = (CRITICAL_SECTION*)ripTarget(lock, 7);
    check(cs->RecursionCount == 0, "GRootsCritical released");
    return failed;
}
