// Motor Town native plugin loader -- version.dll.
//
// The game exe imports version.dll and Windows looks beside the exe first, so
// this file forwards every export to the real System32 DLL and, on load:
//
//   1. loads Binaries\Win64\plugins\mt_plugin_*.dll in alphabetical order and
//      calls each one's PluginInit(api), one log per plugin beside it;
//   2. finds the engine once -- name pool, object table, reflection layout --
//      by shape, not signatures, and shares it through the api;
//   3. owns the single ProcessEvent hook, which runs queued game-thread work;
  //   4. keeps the .usmap export ([Mappings] Export=1 in mt_loader.ini);
  //   5. exports the game's console variables to Binaries\Win64\mt_loader_cvars.txt
  //      ([Mappings] ExportCvars=1 in mt_loader.ini).
//
// Engine discovery, the layout detection, the .usmap writer and the hook are
// lifted from capitalist_economy\src\dllmain.cpp, where they were proven on
// 0.7.20 (ProcessEvent is vtable entry 79 there; it is found, not assumed).

#include <thread>
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../include/mt_plugin_api.h"
#include "ini_merge.h"
#include "keep_root.h"

// ---- version.dll forwarding: every export goes to the real system DLL ----
#define FWD(n) __pragma(comment(linker, "/export:" #n "=C:\\Windows\\System32\\version." #n))
FWD(GetFileVersionInfoA) FWD(GetFileVersionInfoByHandle) FWD(GetFileVersionInfoExA)
FWD(GetFileVersionInfoExW) FWD(GetFileVersionInfoSizeA) FWD(GetFileVersionInfoSizeExA)
FWD(GetFileVersionInfoSizeExW) FWD(GetFileVersionInfoSizeW) FWD(GetFileVersionInfoW)
FWD(VerFindFileA) FWD(VerFindFileW) FWD(VerInstallFileA) FWD(VerInstallFileW)
FWD(VerLanguageNameA) FWD(VerLanguageNameW) FWD(VerQueryValueA) FWD(VerQueryValueW)

static HMODULE g_self;
static DWORD g_gameThread;
static FILE* g_log;

// A line is formatted where it is logged and written by logWriter, so a plugin logging from the
// game thread never waits on the disk. The writer wakes per line: a crash loses at most what it
// had not reached yet.
static CRITICAL_SECTION g_logLock;
static std::vector<std::pair<FILE*, std::string>> g_logQueue;
static HANDLE g_logWake;
static DWORD WINAPI logWriter(LPVOID) {
    std::vector<std::pair<FILE*, std::string>> lines;
    std::vector<FILE*> touched;
    for (;;) {
        WaitForSingleObject(g_logWake, INFINITE);
        EnterCriticalSection(&g_logLock); lines.swap(g_logQueue); LeaveCriticalSection(&g_logLock);
        for (auto& l : lines) {
            fputs(l.second.c_str(), l.first);
            if (std::find(touched.begin(), touched.end(), l.first) == touched.end()) touched.push_back(l.first);
        }
        for (FILE* f : touched) fflush(f);
        lines.clear(); touched.clear();
    }
}
static void vlog(FILE* f, const char* fmt, va_list a) {
    if (!f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    char head[16];
    snprintf(head, sizeof head, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
    va_list b; va_copy(b, a);
    int n = vsnprintf(nullptr, 0, fmt, b);
    va_end(b);
    std::string s(head);
    size_t at = s.size();
    s.resize(at + (n > 0 ? n : 0) + 1);
    if (n > 0) vsnprintf(s.data() + at, n + 1, fmt, a);
    s.back() = '\n';
    EnterCriticalSection(&g_logLock); g_logQueue.emplace_back(f, std::move(s)); LeaveCriticalSection(&g_logLock);
    SetEvent(g_logWake);
}
// [General] Logging=1 in mt_loader.ini. Off, no log file is even created.
static bool logsOn() {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    wcscpy_s(wcsrchr(p, L'\\') + 1, MAX_PATH - (wcsrchr(p, L'\\') + 1 - p), L"mt_loader.ini");
    ini::stripBom(p);
    return GetPrivateProfileIntW(L"General", L"Logging", 0, p) != 0;
}
// [Logging] <Plugin>=0 in mt_loader.ini (EcuTuning, SearchBox ...): that one plugin writes no log.
static bool pluginLogs(const std::wstring& who) {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    wcscpy_s(wcsrchr(p, L'\\') + 1, MAX_PATH - (wcsrchr(p, L'\\') + 1 - p), L"mt_loader.ini");
    ini::stripBom(p);
    return GetPrivateProfileIntW(L"Logging", who.c_str(), 1, p) != 0;
}
static void logf(const char* fmt, ...) { va_list a; va_start(a, fmt); vlog(g_log, fmt, a); va_end(a); }

static std::wstring exeDir() {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(g_self, p, MAX_PATH);
    *(wcsrchr(p, L'\\') + 1) = 0;
    return p;
}

// plugins\logs\<who>\<game start, to the minute>.log, made if missing. A second start in the same
// minute gets _1, _2 ... up to _100, which is reused past that.
static std::wstring logFile(const std::wstring& who) {
    static wchar_t stamp[32];
    if (!stamp[0]) {
        SYSTEMTIME t; GetLocalTime(&t);
        swprintf_s(stamp, L"%04d-%02d-%02d_%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    }
    std::wstring dir = exeDir() + L"plugins\\logs\\";
    CreateDirectoryW((exeDir() + L"plugins").c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += who + L"\\";
    CreateDirectoryW(dir.c_str(), nullptr);
    for (int n = 0;; n++) {
        std::wstring f = dir + stamp + (n ? L"_" + std::to_wstring(n) : L"") + L".log";
        if (n == 100 || GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) return f;
    }
}

// UTF-8 in, UTF-16 out (the ini files are wide, like the profile API).
static std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

// UTF-16 out, UTF-8 in.
static std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// ---- ini files: the loader owns them ----
// Every plugin writes its settings through here, so two plugins that set
// different keys of the same file cannot overwrite each other, and a plugin's
// write cannot land in the middle of the game's own config.
static ini::Store g_ini;
static void iniLog(const wchar_t* m) {
    char b[512];
    int n = WideCharToMultiByte(CP_UTF8, 0, m, -1, b, sizeof b, nullptr, nullptr);
    logf("%s", n > 0 ? b : "?");
}

// Every read of game memory goes through here: a stale pointer is a skipped
// value, never a crash.
static bool rd(uintptr_t p, void* out, size_t n) {
    if (p < 0x10000) return false;
    __try { memcpy(out, (const void*)p, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool wr(uintptr_t p, const void* in, size_t n) {
    if (p < 0x10000) return false;
    __try { memcpy((void*)p, in, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template <class T> static T get(uintptr_t p, T def = T{}) { T v; return rd(p, &v, sizeof v) ? v : def; }

// ---- sections of the game exe ----
struct Range { uintptr_t lo, hi; };
static Range section(const char* want) {
    auto base = (uintptr_t)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if (!strncmp((const char*)s->Name, want, 8))
            return { base + s->VirtualAddress, base + s->VirtualAddress + s->Misc.VirtualSize };
    return { 0, 0 };
}

// ---- FName pool: Blocks[0] begins with the entries "None", "ByteProperty" ----
static uintptr_t g_blocks;

static bool isNoneBlock(uintptr_t b) {
    char e[24];
    if (!rd(b, e, sizeof e)) return false;
    uint16_t h0 = *(uint16_t*)e, h1 = *(uint16_t*)(e + 6);
    return (h0 >> 6) == 4 && !(h0 & 1) && !memcmp(e + 2, "None", 4)
        && (h1 >> 6) == 12 && !memcmp(e + 8, "ByteProperty", 12);
}
static bool findNamePool() {
    Range d = section(".data");
    for (uintptr_t a = d.lo; a + 8 <= d.hi; a += 8)
        if (isNoneBlock(get<uintptr_t>(a))) { g_blocks = a; return true; }
    return false;
}
static std::string name(uint32_t idx) {
    uintptr_t blk = get<uintptr_t>(g_blocks + 8ull * (idx >> 16));
    uintptr_t e = blk + 2ull * (idx & 0xFFFF);
    uint16_t h = get<uint16_t>(e);
    int len = h >> 6;
    if (!blk || len <= 0 || len > 1024) return {};
    std::string s(len, '\0');
    if (h & 1) {  // wide entry: narrow it
        for (int i = 0; i < len; i++) s[i] = (char)get<uint16_t>(e + 2 + 2ull * i);
    } else if (!rd(e + 2, s.data(), len)) return {};
    return s;
}
static std::string fname(uintptr_t at) {
    std::string s = name(get<uint32_t>(at));
    int num = get<int>(at + 4);
    if (num > 0) s += "_" + std::to_string(num - 1);
    return s;
}

// The reverse of name(): walk the pool and find the index of a name string.
// Pool entries are 2-byte aligned, so an entry's index is (block << 16) | (offset / 2).
static uint32_t nameIndexOf(const char* want) {
    if (!want) return 0;
    for (uintptr_t b = 0; b < 4096; b++) {
        uintptr_t blk = get<uintptr_t>(g_blocks + 8ull * b);
        if (!blk) break;
        for (uintptr_t off = 0; off < 0x20000; ) {
            uint16_t h = get<uint16_t>(blk + off);
            int len = h >> 6;
            bool wide = (h & 1) != 0;
            if (len > 1024) break;                 // garbage: end of block
            if (len == 0) { off += 2; continue; }  // an empty entry: skip it
            std::string s;
            if (wide) {
                for (int i = 0; i < len; i++) s += (char)get<uint16_t>(blk + off + 2 + 2ull * i);
            } else {
                s.resize(len);
                if (!rd(blk + off + 2, s.data(), len)) break;
            }
            if (s == want) return (uint32_t)((b << 16) | (off / 2));
            uintptr_t adv = 2 + (wide ? 2ull * len : (uint64_t)len);
            if (adv & 1) adv++;
            off += adv;
        }
    }
    return 0;
}

  // Walk the name pool: every name the game registered, one at a time. This is
  // where the engine's console variables live -- they are registered by FName,
  // so their names are pool entries and not strings in the binary.
  static int poolNames(int (*fn)(const char*, void*), void* ctx) {
      if (!g_blocks || !fn) return 0;
      int count = 0;
      for (uintptr_t b = 0; b < 4096; b++) {
          uintptr_t blk = get<uintptr_t>(g_blocks + 8ull * b);
          if (!blk) break;
          for (uintptr_t off = 0; off < 0x20000; ) {
              uint16_t h = get<uint16_t>(blk + off);
              int len = h >> 6;
              bool wide = (h & 1) != 0;
              if (len > 1024) break;                 // garbage: end of block
              if (len == 0) { off += 2; continue; }  // an empty entry: skip it
              std::string s;
              bool ok = true;
              if (wide) {
                  for (int i = 0; i < len; i++) s += (char)get<uint16_t>(blk + off + 2 + 2ull * i);
              } else {
                  s.resize(len);
                  if (!rd(blk + off + 2, s.data(), len)) break;
              }
              uintptr_t adv = 2 + (wide ? 2ull * len : (uint64_t)len);
              if (adv & 1) adv++;
              off += adv;
              if (!ok) continue;
              count++;
              if (fn(s.c_str(), ctx)) return count;
          }
      }
      return count;
  }

  // ---- GUObjectArray: found by its own invariants ----
static uintptr_t g_chunks; static int g_stride;
static uintptr_t g_numAddr;
constexpr int kChunk = 64 * 1024;
constexpr int oFlags = 0x08, oIndex = 0x0C, oClass = 0x10, oName = 0x18, oOuter = 0x20;

static bool findObjectArray() {
    Range d = section(".data");
    for (uintptr_t a = d.lo; a + 0x20 <= d.hi; a += 8) {
        int mx = get<int>(a + 0x10), num = get<int>(a + 0x14), mc = get<int>(a + 0x18), nc = get<int>(a + 0x1C);
        if (mx < 100000 || num < 1000 || num > mx || mc != (mx + kChunk - 1) / kChunk || nc < 1 || nc > mc) continue;
        uintptr_t chunks = get<uintptr_t>(a), c0 = get<uintptr_t>(chunks);
        if (!c0) continue;
        for (int stride : { 24, 16, 32 }) {  // FUObjectItem size varies by engine version
            int ok = 0;
            for (int i = 1; i < 64; i++) {
                uintptr_t o = get<uintptr_t>(c0 + (uintptr_t)i * stride);
                if (o && get<int>(o + oIndex, -1) == i) ok++;
            }
            if (ok > 50) { g_chunks = chunks; g_stride = stride; g_numAddr = a + 0x14; return true; }
        }
    }
    return false;
}
static int numObjects() { return get<int>(g_numAddr); }
// FUObjectItem's internal flags (2026-11-12, crash hunt): an actor or component the game destroyed is marked Garbage at
// once but stays in the table until a GC purges it, up to a minute later. Every plugin's alive check (object(i) == ptr)
// passed for it, and their calls on it are what the engine tripped over later. So object() hides it. The flag word's
// place is learnt at start (native classes carry Native and RootSet); -1 = not learnt, nothing hidden.
// 22 Nov 2026: also hidden, an object a GC found unreachable. It waits for the purge, and a plugin that handed one back
// to the engine in that window gave it an object about to be freed (the swim montages).
static int g_itemFlags = -1;
static volatile uint32_t g_tickIdx;  // FName index of ReceiveTick, learnt with the flags
constexpr int kGarbage = 1 << 21, kNative = 1 << 25, kUnreachable = 1 << 28, kRootSet = 1 << 30;  // EInternalObjectFlags, UE 5.5
static uintptr_t itemOf(int i) {
    uintptr_t c = get<uintptr_t>(g_chunks + 8ull * (i / kChunk));
    return c ? c + (uintptr_t)(i % kChunk) * g_stride : 0;
}
static uintptr_t object(int i, int hide = kGarbage | kUnreachable) {
    uintptr_t it = itemOf(i);
    if (!it) return 0;
    uintptr_t o = get<uintptr_t>(it);
    if (o && g_itemFlags >= 0 && (get<int>(it + g_itemFlags) & hide)) return 0;
    return o;
}
static std::string objName(uintptr_t o) { return name(get<uint32_t>(o + oName)); }
static uintptr_t findObject(const char* cls, const char* nm, const char* outer) {
    for (int i = 0, n = numObjects(); i < n; i++) {
        uintptr_t o = object(i);
        if (o && objName(o) == nm && objName(get<uintptr_t>(o + oClass)) == cls
            && objName(get<uintptr_t>(o + oOuter)) == outer) return o;
    }
    return 0;
}

// ---- reflection: UStruct / FField offsets detected, not assumed ----
// MTCargo is the reference class: any of these names proves a pointer is one of
// its FFields. A set, not "the first property", because order is not guaranteed.
static int oSuper = -1, oChildProps = -1, fNext = -1, fName = -1, fOffset = -1;

static bool cargoField(const std::string& s) {
    static const char* k[] = { "bCanPickup", "bCanAutoload", "Mesh", "Net_CargoKey", "Net_Weight", "Net_Damage",
        "Net_Payment", "Net_SingleCargoPayment", "Net_DeliveryId", "Net_DestinationLocation",
        "Net_SenderAbsoluteLocation", "EmptyContainerMass", "Marker", "DroppedMarker" };
    for (auto n : k) if (s == n) return true;
    return false;
}
static void hexdump(const char* what, uintptr_t p, int n) {
    for (int i = 0; i < n; i += 8) {
        uintptr_t v = get<uintptr_t>(p + i);
        logf("  %s+%02x = %016llx  %s", what, i, v, name(get<uint32_t>(p + i)).c_str());
    }
}
static bool learnLayout(uintptr_t cargoCls, uintptr_t actorCls, bool verbose) {
    for (int s = 0x28; s <= 0x80 && oSuper < 0; s += 8)
        if (actorCls && get<uintptr_t>(cargoCls + s) == actorCls) oSuper = s;
    // The chain with the most known MTCargo names on it, not the one whose first property is known: 0.7.21 put two new
    // properties in front (SecuredPalletMesh, LoosePalletMesh) and the loader waited here for good.
    int best = 0;
    for (int c = 0x28; c <= 0xC0; c += 8) {
        uintptr_t first = get<uintptr_t>(cargoCls + c);
        if (!first) continue;
        for (int n = 0x08; n <= 0x48; n += 4)
            for (int x = 0x08; x <= 0x40; x += 8) {
                int hits = 0, steps = 0;
                for (uintptr_t f = first; f && steps < 128; f = get<uintptr_t>(f + x), steps++)
                    if (cargoField(name(get<uint32_t>(f + n)))) hits++;
                if (hits > best) { best = hits; oChildProps = c; fName = n; fNext = x; }
            }
    }
    if (oSuper < 0 || oChildProps < 0) {
        if (verbose) hexdump("MTCargo", cargoCls, 0xC8);
        return false;
    }
    logf("layout: super+%x childprops+%x name+%x next+%x, %d of 14 known MTCargo fields", oSuper, oChildProps, fName, fNext, best);
    if (best < 10 && verbose) hexdump("FField", get<uintptr_t>(cargoCls + oChildProps), 0x60);
    return best >= 10;
}
static std::unordered_map<std::string, uintptr_t> fields(uintptr_t cls) {
    std::unordered_map<std::string, uintptr_t> m;
    for (uintptr_t f = get<uintptr_t>(cls + oChildProps); f && m.size() < 512; f = get<uintptr_t>(f + fNext))
        m[name(get<uint32_t>(f + fName))] = f;
    return m;
}
// Offset_Internal: the int32 at which Net_Payment sits exactly 16 bytes past
// Net_SingleCargoPayment (two adjacent MTShadowedInt64) -- unique in practice.
static bool learnOffset(std::unordered_map<std::string, uintptr_t>& m) {
    uintptr_t a = m["Net_SingleCargoPayment"], b = m["Net_Payment"], w = m["Net_Weight"], d = m["Net_Damage"];
    if (!a || !b || !w || !d) return false;
    for (int x = 0x20; x <= 0x80; x += 4) {
        int pa = get<int>(a + x), pb = get<int>(b + x), pw = get<int>(w + x), pd = get<int>(d + x);
        if (pa > 0x200 && pb == pa + 16 && pd == pw + 4) { fOffset = x; return true; }
    }
    hexdump("Net_Payment", b, 0x80);
    return false;
}
static bool isA(uintptr_t cls, uintptr_t target) {
    for (int i = 0; cls && i < 32; i++, cls = get<uintptr_t>(cls + oSuper))
        if (cls == target) return true;
    return false;
}
static uintptr_t fieldOf(uintptr_t cls, const char* n) {
    for (int i = 0; cls && i < 32; i++, cls = get<uintptr_t>(cls + oSuper)) {  // inherited ones live on the super
        auto fm = fields(cls);
        auto it = fm.find(n);
        if (it != fm.end()) return it->second;
    }
    return 0;
}

// ---- .usmap export (version 4, uncompressed: what UAssetAPI and our tools read) ----
struct Usmap {
    std::vector<std::string> names; std::unordered_map<std::string, int> idx;
    std::string body;
    int D = -1, enumNames = -1;            // FProperty subclass data start, UEnum::Names
    uintptr_t enumCls = 0, structCls = 0, funcCls = 0;
    std::unordered_map<std::string, int> unknownTypes;
    int n(const std::string& s) {
        auto it = idx.find(s); if (it != idx.end()) return it->second;
        idx[s] = (int)names.size(); names.push_back(s); return (int)names.size() - 1;
    }
    template <class T> void put(T v) { body.append((const char*)&v, sizeof v); }
    static std::string fieldClass(uintptr_t f) { return name(get<uint32_t>(get<uintptr_t>(f + 8))); }
    void type(uintptr_t f, int depth = 0) {
        static const std::unordered_map<std::string, uint8_t> ids = {
            {"ByteProperty",0},{"BoolProperty",1},{"IntProperty",2},{"FloatProperty",3},{"ObjectProperty",4},
            {"ObjectPtrProperty",4},{"ClassProperty",4},{"ClassPtrProperty",4},{"NameProperty",5},{"DelegateProperty",6},
            {"DoubleProperty",7},{"ArrayProperty",8},{"StructProperty",9},{"StrProperty",10},{"TextProperty",11},
            {"InterfaceProperty",12},{"MulticastDelegateProperty",13},{"MulticastInlineDelegateProperty",13},
            {"MulticastSparseDelegateProperty",13},{"WeakObjectProperty",14},{"LazyObjectProperty",15},
            {"AssetObjectProperty",16},{"SoftObjectProperty",17},{"SoftClassProperty",17},{"UInt64Property",18},
            {"UInt32Property",19},{"UInt16Property",20},{"Int64Property",21},{"Int16Property",22},{"Int8Property",23},
            {"MapProperty",24},{"SetProperty",25},{"EnumProperty",26},{"FieldPathProperty",27},{"OptionalProperty",28},
            {"Utf8StrProperty",29},{"AnsiStrProperty",30} };
        std::string c = f && depth < 8 ? fieldClass(f) : "";
        auto it = ids.find(c);
        if (it == ids.end()) { unknownTypes[c]++; put<uint8_t>(0xFF); return; }
        uint8_t id = it->second;
        if (id == 0) {  // an enum-typed byte is written as EnumProperty(ByteProperty, Enum)
            uintptr_t e = get<uintptr_t>(f + D);
            if (e && isA(get<uintptr_t>(e + oClass), enumCls)) { put<uint8_t>(26); put<uint8_t>(0); put<int>(n(fname(e + oName))); }
            else put<uint8_t>(0);
            return;
        }
        put<uint8_t>(id);
        switch (id) {
        case 9: put<int>(n(fname(get<uintptr_t>(f + D) + oName))); break;
        case 8: type(get<uintptr_t>(f + D + 8), depth + 1); break;  // FArrayProperty: ArrayFlags, then Inner
        case 25: case 28: type(get<uintptr_t>(f + D), depth + 1); break;
        case 24: type(get<uintptr_t>(f + D), depth + 1); type(get<uintptr_t>(f + D + 8), depth + 1); break;
        case 26: type(get<uintptr_t>(f + D), depth + 1); put<int>(n(fname(get<uintptr_t>(f + D + 8) + oName))); break;
        }
    }
    bool write(const wchar_t* path, int& nEnums, int& nStructs) {
        std::vector<uintptr_t> enums, structs;
        for (int i = 0, c = numObjects(); i < c; i++) {
            uintptr_t o = object(i);
            if (!o || (get<uint32_t>(o + oFlags) & 0x10)) continue;
            uintptr_t k = get<uintptr_t>(o + oClass);
            if (isA(k, enumCls)) enums.push_back(o);
            else if (isA(k, structCls) && !isA(k, funcCls)) structs.push_back(o);
        }
        put<int>((int)enums.size());
        for (uintptr_t e : enums) {
            put<int>(n(fname(e + oName)));
            uintptr_t data = get<uintptr_t>(e + enumNames); int cnt = get<int>(e + enumNames + 8);
            if (cnt < 0 || cnt > 32767) cnt = 0;
            put<int16_t>((int16_t)cnt);
            for (int j = 0; j < cnt; j++) {
                std::string v = fname(data + 16ull * j);
                auto sep = v.rfind("::"); if (sep != std::string::npos) v = v.substr(sep + 2);
                put<int64_t>(get<int64_t>(data + 16ull * j + 8)); put<int>(n(v));
            }
        }
        put<int>((int)structs.size());
        for (uintptr_t st : structs) {
            put<int>(n(fname(st + oName)));
            uintptr_t sup = get<uintptr_t>(st + oSuper);
            put<int>(sup ? n(fname(sup + oName)) : -1);
            std::vector<uintptr_t> props;
            for (uintptr_t f = get<uintptr_t>(st + oChildProps); f && props.size() < 4096; f = get<uintptr_t>(f + fNext)) props.push_back(f);
            int total = 0;
            for (uintptr_t f : props) { int d = get<int>(f + 0x30); total += d > 0 && d < 256 ? d : 1; }
            put<uint16_t>((uint16_t)total); put<uint16_t>((uint16_t)props.size());
            int at = 0;
            for (uintptr_t f : props) {
                int d = get<int>(f + 0x30); if (d <= 0 || d >= 256) d = 1;
                put<uint16_t>((uint16_t)at); put<uint8_t>((uint8_t)d); put<int>(n(fname(f + fName)));
                type(f); at += d;
            }
        }
        nEnums = (int)enums.size(); nStructs = (int)structs.size();
        std::string out, nm;
        uint32_t count = (uint32_t)names.size(); nm.append((const char*)&count, 4);
        for (auto& s2 : names) { int16_t l = (int16_t)s2.size(); nm.append((const char*)&l, 2); nm += s2; }
        std::string payload = nm + body;
        uint32_t sz = (uint32_t)payload.size();
        out += "\xC4\x30"; out += (char)4;                // magic, version ExplicitEnumValues
        int32_t noVer = 0; out.append((const char*)&noVer, 4);
        out += (char)0;                                   // no compression
        out.append((const char*)&sz, 4); out.append((const char*)&sz, 4);
        out += payload;
        FILE* fp = _wfopen(path, L"wb");
        if (!fp) return false;
        fwrite(out.data(), 1, out.size(), fp); fclose(fp);
        return true;
    }
};

static void dumpMappings(std::unordered_map<std::string, uintptr_t>& cargoFields) {
    Usmap u;
    u.enumCls = findObject("Class", "Enum", "/Script/CoreUObject");
    u.structCls = findObject("Class", "Struct", "/Script/CoreUObject");
    u.funcCls = findObject("Class", "Function", "/Script/CoreUObject");
    uintptr_t np = cargoFields["Net_Payment"];
    for (int x = 0x48; x <= 0xA0 && u.D < 0; x += 8)
        if (fname(get<uintptr_t>(np + x) + oName) == "MTShadowedInt64") u.D = x;
    uintptr_t eSpace = findObject("Enum", "EMTCargoSpaceType", "/Script/MotorTown");
    for (int x = 0x30; x <= 0x80 && u.enumNames < 0 && eSpace; x += 8) {
        uintptr_t data = get<uintptr_t>(eSpace + x); int cnt = get<int>(eSpace + x + 8);
        for (int j = 0; j < cnt && j < 64; j++)
            if (fname(data + 16ull * j).find("Flatbed") != std::string::npos) { u.enumNames = x; break; }
    }
    logf("mappings: enum %p struct %p function %p | property data+%x, enum names+%x",
         (void*)u.enumCls, (void*)u.structCls, (void*)u.funcCls, u.D, u.enumNames);
    if (!u.enumCls || !u.structCls || !u.funcCls || u.D < 0 || u.enumNames < 0) { logf("mappings: FAILED, layout not recognised"); return; }
    std::wstring path = exeDir() + L"Mappings.usmap";
    int ne = 0, ns = 0;
    bool ok = u.write(path.c_str(), ne, ns);
    logf("mappings: %s Mappings.usmap: %d enums, %d structs, %zu names", ok ? "wrote" : "FAILED to write", ne, ns, u.names.size());
    for (auto& kv : u.unknownTypes) logf("mappings: unknown property type '%s' x%d", kv.first.c_str(), kv.second);
}

// ---- the one ProcessEvent hook, and the game-thread queue it drains ----
typedef void(__fastcall* ProcessEventFn)(uintptr_t self, uintptr_t func, void* parms, uintptr_t r9);
static ProcessEventFn g_pe;
static int g_peIndex = -1;
static CRITICAL_SECTION g_queueLock;
static std::vector<std::pair<MtGameThreadFn, void*>> g_queue;
static volatile LONG g_queued;
// The game is on its way out. Set by the world watcher below: the world is gone and no new one
// comes (a map travel brings one within a second or two, the exit brings none).
static volatile LONG g_stopping;

static bool inText(uintptr_t a) { Range t = section(".text"); return a >= t.lo && a < t.hi; }

// ProcessEvent is the vtable entry whose code tests UFunction::FunctionFlags for both
// FUNC_Native (0x400) and FUNC_HasOutParms (0x400000) at the same offset.
static int findProcessEvent(uintptr_t anyObject) {
    uintptr_t vt = get<uintptr_t>(anyObject);
    for (int i = 0; i < 0x180; i++) {
        uintptr_t fn = get<uintptr_t>(vt + 8ull * i);
        if (!inText(fn)) break;
        for (int j = 0; j < 2 && get<uint8_t>(fn) == 0xE9; j++) fn = fn + 5 + get<int32_t>(fn + 1);
        uint8_t code[0x400];
        if (!rd(fn, code, sizeof code)) continue;
        int dNative = -1, dOut = -2;
        for (int k = 0; k + 10 <= (int)sizeof code; k++) {
            if (code[k] != 0xF7) continue;
            uint8_t m = code[k + 1];
            if ((m >> 6) != 2 || ((m >> 3) & 7) != 0 || (m & 7) == 4) continue;  // test [reg+disp32], imm32
            int32_t disp = *(int32_t*)(code + k + 2); uint32_t imm = *(uint32_t*)(code + k + 6);
            if (imm == 0x400) dNative = disp;
            if (imm == 0x400000) dOut = disp;
        }
        if (dNative == dOut && dNative > 0x40 && dNative < 0x200) return i;
    }
    return -1;
}

// ---- function watchers: a plugin gets called back when a UFunction fires ----
// A fixed table, published by count: the game thread reads it without a lock.
// Plugins register from their own threads, so appends take g_watchLock. Cheap
// enough for the hot path -- one compare per watcher, and only when a watcher
// is armed.
static CRITICAL_SECTION g_watchLock;
static MtPeHookFn g_watchFn[4096];
static void* g_watchCtx[4096];
static uint32_t g_watchIdx[4096];
static uint32_t g_watchNum[4096];
static volatile LONG g_watchCount = 0;
// One bit per (FName index & 0xFFFF) of a watched function: ProcessEvent runs tens of thousands of times a second and
// the watch loop (71 entries, 2026-11-24) cost ~6% of the game thread; a clear bit skips it with one test.
static volatile uint64_t g_watchBits[65536 / 64];
static inline bool watchMaybe(uint32_t idx) { return (g_watchBits[(idx & 0xFFFF) >> 6] >> (idx & 63)) & 1; }

// The FName of a UFunction, found through the object table: a UFunction's class
// is /Script/CoreUObject.Function, and the function's own name is the pool
// index the hook compares against.
static bool funcFName(const char* nm, uint32_t* idx, uint32_t* num) {
    uintptr_t fc = findObject("Class", "Function", "/Script/CoreUObject");
    if (!fc) return false;
    for (int i = 0, n = numObjects(); i < n; i++) {
        uintptr_t o = object(i);
        if (!o || get<uintptr_t>(o + oClass) != fc) continue;
        uint32_t ix = get<uint32_t>(o + oName);
        if (name(ix) != nm) continue;
        *idx = ix; *num = get<uint32_t>(o + oName + 4);
        return true;
    }
    return false;
}

// Plugin work, queued from the plugins' threads, run on the game thread.
//
// Not while queued work is already running: a plugin's work calls ProcessEvent itself (making a widget, say), and
// draining there would run the next queued call inside the current one -- the same plugin's tick re-entered under its
// own lock, which threw and took the game down.
static bool g_draining;
static HHOOK g_pumpHook;
static ULONGLONG g_pumpAsked;     // when the pump was asked to run the queue; 0: not asked
static bool g_noPump;             // a dedicated server that never pumps: work runs at the next call, as before 12-22
static const UINT kPumpMsg = WM_APP + 0x4D54;
static bool gameWindowUp();

static void drainQueue() {
    if (g_draining || !InterlockedExchange(&g_queued, 0)) return;
    std::vector<std::pair<MtGameThreadFn, void*>> work;
    EnterCriticalSection(&g_queueLock); work.swap(g_queue); LeaveCriticalSection(&g_queueLock);
    // The game is closing: no plugin work runs any more (2026-11-17: the game hung on "stopping" -- a plugin's tick ran
    // inside the teardown and waited for a lock one of its own threads held while it was inside the engine).
    if (InterlockedCompareExchange(&g_stopping, 0, 0)) return;
    g_draining = true;
    // Each plugin's game-thread work is timed, so a stall in the log names the plugin that
    // caused it -- or, when no plugin is named, it was the game's own (GC, streaming).
    static LARGE_INTEGER hz;
    if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
    for (auto& w : work) {
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        w.first(w.second);
        QueryPerformanceCounter(&b);
        double ms = (b.QuadPart - a.QuadPart) * 1000.0 / hz.QuadPart;
        if (ms > 8) {
            HMODULE m = nullptr;
            char file[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)w.first, &m))
                GetModuleFileNameA(m, file, MAX_PATH);
            const char* base = strrchr(file, '\\');
            logf("slow game-thread work: %s took %.1f ms", base ? base + 1 : file, ms);
        }
    }
    g_draining = false;
}

// The game's message pump: once a frame, between the engine's own work, never inside a map load or a teardown.
static LRESULT CALLBACK onPump(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && w == PM_REMOVE && ((MSG*)l)->message == kPumpMsg) {
        g_pumpAsked = 0;
        drainQueue();
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// A watched function: true when a watcher blocked the call. `from` is where the call came from: the native code a detour
// would have to target.
static __forceinline bool watchersBlock(uintptr_t self, uintptr_t func, void* parms, void* from) {
    LONG n = g_watchCount;
    if (n <= 0 || !watchMaybe(get<uint32_t>(func + oName))) return false;
    uint32_t idx = get<uint32_t>(func + oName), num = get<uint32_t>(func + oName + 4);
    for (LONG i = 0; i < n; i++)
        if (g_watchIdx[i] == idx && g_watchNum[i] == num) {
            // Once a watcher, and only with a log: name() allocates, and this is the game thread.
            static bool said[4096];
            if (g_log && !said[i]) { said[i] = true; logf("watch fire: %s from %p", name(idx).c_str(), from); }
            if (g_watchFn[i](self, func, parms, g_watchCtx[i])) return true;
        }
    return false;
}

// Actors have their own ProcessEvent on 0.7.21, which calls the engine's directly: hookPE never sees them, so nothing a
// player controller sends or receives reached a watcher (2026-12-23, the island's cells were reported on a join after
// all). Watchers only: queued work stays at the message pump.
static ProcessEventFn g_peActor;
static void __fastcall hookActorPE(uintptr_t self, uintptr_t func, void* parms, uintptr_t r9) {
    if (!InterlockedCompareExchange(&g_stopping, 0, 0) && watchersBlock(self, func, parms, _ReturnAddress())) return;
    g_peActor(self, func, parms, r9);
}

static void __fastcall hookPE(uintptr_t self, uintptr_t func, void* parms, uintptr_t r9) {
    // Work runs at an actor's ReceiveTick, the normal place for it. Draining inside ANY ProcessEvent (until 11-12) ran
    // the plugins' component and widget work in the middle of whatever the engine was doing (an EndPlay, an overlap, a
    // Slate paint), and until 12-22 it still did whenever no ReceiveTick came -- on 0.7.21 that is always. So the
    // message pump runs it, once a frame. Asked for at every call, not after a wait: a wait of 100 ms made every
    // plugin tick 9 times a second (the slow wheels, 12-22).
    if (g_queued && !g_draining && GetCurrentThreadId() == g_gameThread) {
        ULONGLONG nowMs = GetTickCount64();
        if (g_noPump || (g_tickIdx && get<uint32_t>(func + oName) == g_tickIdx)) drainQueue();
        else if (!g_pumpAsked) {
            if (!g_pumpHook) g_pumpHook = SetWindowsHookExW(WH_GETMESSAGE, onPump, nullptr, g_gameThread);
            if (g_pumpHook && PostThreadMessageW(g_gameThread, kPumpMsg, 0, 0)) g_pumpAsked = nowMs;
            else drainQueue();
        } else if (nowMs - g_pumpAsked > 5000) {  // unanswered: ask again, or stop asking where nothing pumps
            g_pumpAsked = 0;
            if (!gameWindowUp()) { g_noPump = true; logf("no message pump here: plugin work runs inside the game's calls"); drainQueue(); }
        }
    }
    // The game is closing: a watched function must not run a plugin's code either. The game's own call still runs
    // (until 12-22 it was dropped too, unnoticed because the closing had never been noticed).
    if (InterlockedCompareExchange(&g_stopping, 0, 0)) { g_pe(self, func, parms, r9); return; }
    if (watchersBlock(self, func, parms, _ReturnAddress())) return;
    g_pe(self, func, parms, r9);
}

// Swap every vtable slot in .rdata that points at ProcessEvent: classes that do not
// override it all share the one function, so the game thread hits the hook each frame.
static int swapSlots(ProcessEventFn from, ProcessEventFn to) {
    Range r = section(".rdata");
    int n = 0;
    for (uintptr_t a = r.lo; a + 8 <= r.hi; a += 8) {
        if (get<uintptr_t>(a) != (uintptr_t)from) continue;
        DWORD old;
        if (!VirtualProtect((void*)a, 8, PAGE_READWRITE, &old)) continue;
        *(uintptr_t*)a = (uintptr_t)to;
        VirtualProtect((void*)a, 8, old, &old);
        n++;
    }
    return n;
}
static int installHook(uintptr_t anyObject) {
    g_peIndex = findProcessEvent(anyObject);
    if (g_peIndex < 0) return 0;
    ProcessEventFn pe = (ProcessEventFn)get<uintptr_t>(get<uintptr_t>(anyObject) + 8ull * g_peIndex);
    if (pe == (ProcessEventFn)&hookPE) return 0;
    g_pe = pe;
    return swapSlots(pe, &hookPE);
}
// After installHook. 0: actors share the engine's ProcessEvent, which is hooked already.
static int installActorHook() {
    uintptr_t actor = findObject("Actor", "Default__Actor", "/Script/Engine");
    if (g_peIndex < 0 || !actor) return -1;
    ProcessEventFn pe = (ProcessEventFn)get<uintptr_t>(get<uintptr_t>(actor) + 8ull * g_peIndex);
    if (pe == &hookPE || pe == &hookActorPE) return 0;
    if (!inText((uintptr_t)pe)) return -1;
    g_peActor = pe;
    return swapSlots(pe, &hookActorPE);
}

  // ---- console variables, exported next to the mappings ----
  // The game writes the console variables it runs with into its own config,
  // and MTNet (as a plugin) writes the catalogue the server sent into
  // mt_net_cvars.txt when it sees the config. Both land in one file here, so
  // a modeller has a single place to look and to change them.
  static std::wstring projectName() {
      std::wstring d = exeDir();                      // ...MotorTown, Binaries, Win64
      size_t cut = d.find(L"\\Binaries\\");
      if (cut == std::wstring::npos) return L"MotorTown";
      d = d.substr(0, cut);                          // ...MotorTown
      size_t slash = d.find_last_of(L'\\');
      return slash == std::wstring::npos ? d : d.substr(slash + 1);
  }

  static std::wstring userConfigDir() {
      const char* local = getenv("LOCALAPPDATA");
      if (!local) return L"";
      return widen(local) + L"\\" + projectName() + L"\\Saved\\Config\\Windows";
  }

  static int dumpCvars() {
      std::wstring out = exeDir() + L"mt_loader_cvars.txt";
      FILE* f = _wfopen(out.c_str(), L"w");
      if (!f) return 0;
      std::set<std::string> seen;
      int n = 0;
      fprintf(f, "; the console variables, exported by the plugin loader\n");
      // The catalogue the server sent (MTNet writes it), then what the game
      // itself wrote -- the live value wins over the catalogue's.
      {
          std::wstring path = exeDir() + L"mt_net_cvars.txt";
          FILE* m = _wfopen(path.c_str(), L"r");
          if (m) {
              char line[512];
              while (fgets(line, sizeof line, m)) {
                  if (line[0] == ';' || !strchr(line, '=')) continue;
                  std::string key(line, strchr(line, '='));
                  if (!seen.insert(key).second) continue;
                  fprintf(f, "%s", line);
                  n++;
              }
              fclose(m);
          }
      }
      {
          std::wstring dir = userConfigDir();
          if (!dir.empty()) {
              for (std::wstring& line : ini::sectionLines(dir + L"\\Engine.ini", L"ConsoleVariables")) {
                  size_t eq = line.find(L'=');
                  if (eq == std::wstring::npos) continue;
                  if (!seen.insert(narrow(line.substr(0, eq))).second) continue;
                  fprintf(f, "%ls\n", line.c_str());
                  n++;
              }
          }
      }
      fclose(f);
      return n;
  }

  // A guarded read of the object array's count and of one item in it. During the game's teardown the array is being
  // freed and its count can read as a wild number, and an unguarded walk then runs for hours -- which is what the game
  // sat on "Stopping" over (2026-11-15).
  static int safeCount() {
      int n = 0;
      __try { n = get<int>(g_numAddr); } __except (EXCEPTION_EXECUTE_HANDLER) { n = 0; }
      return n;
  }
  static uintptr_t safeItem(int i) {
      uintptr_t o = 0;
      __try {
          uintptr_t c = get<uintptr_t>(g_chunks + 8ull * (i / kChunk));
          if (!c) return 0;
          o = get<uintptr_t>(c + (uintptr_t)(i % kChunk) * g_stride);
      } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
      return o;
  }
  // A name from the pool into a buffer, guarded: the pool is being freed during the teardown too.
  static bool safeNameTo(uint32_t idx, char* buf, int cap) {
      if (!buf || cap <= 1) return false;
      buf[0] = 0;
      __try {
          uintptr_t blk = get<uintptr_t>(g_blocks + 8ull * (idx >> 16));
          if (!blk) return false;
          uintptr_t e = blk + 2ull * (idx & 0xFFFF);
          uint16_t h = get<uint16_t>(e);
          int len = h >> 6;
          if (len <= 0 || len > cap - 1) return false;
          if (h & 1) { for (int i = 0; i < len; i++) buf[i] = (char)get<uint16_t>(e + 2 + 2ull * i); }
          else { for (int i = 0; i < len; i++) buf[i] = (char)get<uint8_t>(e + 2 + i); }
          buf[len] = 0;
          return true;
      } __except (EXCEPTION_EXECUTE_HANDLER) { buf[0] = 0; return false; }
  }

  // ---- engine discovery, once ----
static HANDLE g_engineReady;  // manual-reset event
static MtLayout g_layout;

static int iniInt(const wchar_t* sec, const wchar_t* key, int def) {
    std::wstring ini = exeDir() + L"mt_loader.ini";
    wchar_t b[64];
    ini::stripBom(ini);
    if (!GetPrivateProfileStringW(sec, key, L"", b, 64, ini.c_str())) {
        swprintf(b, 64, L"%d", def); WritePrivateProfileStringW(sec, key, b, ini.c_str()); return def;
    }
    return _wtoi(b);
}

// Which int of FUObjectItem holds the internal flags: the one where native /Script classes have Native and RootSet set.
static void learnItemFlags() {
    for (int off : {8, 12, 16}) {
        if (off + 4 > g_stride) continue;
        int classes = 0, hits = 0, garbage = 0, seen = 0;
        for (int i = 0, n = numObjects(); i < n && i < 200000; i++) {
            uintptr_t it = itemOf(i), o = it ? get<uintptr_t>(it) : 0;
            if (!o) continue;
            seen++;
            int f = get<int>(it + off);
            if (f & kGarbage) garbage++;
            uintptr_t cls = get<uintptr_t>(o + oClass), outer = get<uintptr_t>(o + oOuter);
            if (!cls || !outer || objName(cls) != "Class" || objName(outer).rfind("/Script/", 0) != 0) continue;
            classes++;
            if ((f & (kNative | kRootSet)) == (kNative | kRootSet)) hits++;
        }
        logf("object flags at +%d: %d of %d native classes rooted, %d of %d garbage", off, hits, classes, garbage, seen);
        if (classes > 200 && hits * 10 >= classes * 9 && garbage * 20 < seen) { g_itemFlags = off; break; }
    }
    logf(g_itemFlags >= 0 ? "object flags learnt (+%d): destroyed and unreachable objects hidden" : "object flags NOT learnt (%d): no hiding", g_itemFlags);
}

typedef bool(__fastcall* SetRootFlagsFn)(uintptr_t item, int flags);
static SetRootFlagsFn g_setRootFlags;  // FUObjectItem::SetRootFlags (keep_root.h), 0 = keep() off
static void findKeep() {
    if (g_itemFlags != keeproot::kItemFlags) { logf("keep() off: the object flags are at %d, not +%d", g_itemFlags, keeproot::kItemFlags); return; }
    Range t = section(".text");
    if (!t.lo) { logf("keep() off: no .text"); return; }
    keeproot::Found f = keeproot::findSetRootFlags((const uint8_t*)t.lo, t.hi - t.lo);
    if (!f.fn) { logf("keep() off: SetRootFlags not recognised (%d matches, %d AddToRoot callers) -- nothing is rooted", f.matches, f.callers); return; }
    g_setRootFlags = (SetRootFlagsFn)f.fn;
    logf("keep() on: the engine's SetRootFlags at exe+%llx (%d AddToRoot callers)",
         (unsigned long long)((uintptr_t)f.fn - (uintptr_t)GetModuleHandleW(nullptr)), f.callers);
}

// The game is on its way out -- the world is gone and no new one comes.
//
// A map travel takes the world with it and brings a new one within a second or two; the exit
// brings none. So the world is watched, and when it has been gone for a few seconds the session
// is over: the flag tells the plugins to end their threads, and the loader stops running any
// plugin work (no queue, no watched function, no call into the engine).
//
// The user, 2026-11-17: "whenever I'm closing the game it gets stuck on stopping -- it is
// definitely the plugins".
static bool gameWindowUp() {  // any visible window of the game's own; a dedicated server has none
    struct F { static BOOL CALLBACK cb(HWND w, LPARAM out) {
        DWORD pid = 0; GetWindowThreadProcessId(w, &pid);
        wchar_t cls[64] = L""; GetClassNameW(w, cls, 64);
        if (pid != GetCurrentProcessId() || wcscmp(cls, L"UnrealWindow") || !IsWindowVisible(w)) return TRUE;
        *(bool*)out = true; return FALSE; } };
    bool up = false;
    EnumWindows(F::cb, (LPARAM)&up);
    return up;
}

static DWORD WINAPI watchWorld(LPVOID) {
    WaitForSingleObject(g_engineReady, INFINITE);  // before it there is no object table: this gave up at every start until 12-22
    uintptr_t worldCls = findObject("Class", "World", "/Script/Engine");
    if (!worldCls) { logf("no world class: the exit is not watched"); return 0; }
    int held = 0;              // seconds the world has been gone
    uintptr_t world = 0;
    int worldIdx = -1;
    bool sawWindow = false;
    int noWindow = 0;
    for (;;) {
        Sleep(1000);
        if (InterlockedCompareExchange(&g_stopping, 0, 0)) return 0;
        // the window goes first, seconds before the world: 12-22 the process ended before the world's five seconds were up
        if (gameWindowUp()) { sawWindow = true; noWindow = 0; }
        else if (sawWindow && ++noWindow >= 2) {
            InterlockedExchange(&g_stopping, 1);
            logf("the game window closed: the game is closing, the plugins stop");
            return 0;
        }
        // the world we are in, if it is still there
        // only destroyed ones hidden here: a world waiting for a travel's purge must not start the exit countdown
        if (world && worldIdx >= 0 && object(worldIdx, kGarbage) == world) { held = 0; continue; }
        // look for a world: a new one means a map travel, none means the exit
        uintptr_t found = 0; int foundIdx = -1;
        for (int i = 0, n = numObjects(); i < n; i++) {
            uintptr_t o = object(i, kGarbage);
            if (!o) continue;
            if (get<uintptr_t>(o + oClass) != worldCls) continue;
            if (get<uint32_t>(o + oFlags) & 0x10) continue;   // the class default object
            found = o; foundIdx = i; break;
        }
        if (found && held) logf("no world for %d s, then a new one: a map change", held);
        if (found) { world = found; worldIdx = foundIdx; held = 0; continue; }
        if (++held >= 5) {
            InterlockedExchange(&g_stopping, 1);
            logf("the world is gone and no new one came: the game is closing, the plugins stop");
            return 0;
        }
    }
}

static DWORD WINAPI discover(LPVOID) {
    while (!findNamePool()) Sleep(1000);
    logf("name pool at +0x%llx", g_blocks - (uintptr_t)GetModuleHandleW(nullptr));
    while (!findObjectArray()) Sleep(1000);
    logf("object array found, stride %d, %d objects", g_stride, numObjects());

    uintptr_t cargo = 0;
    while (!(cargo = findObject("Class", "MTCargo", "/Script/MotorTown"))) Sleep(2000);
    uintptr_t actor = findObject("Class", "Actor", "/Script/Engine");
    // The class exists before its fields are linked; wait for them (up to ~5 min).
    for (int tries = 0; !learnLayout(cargo, actor, tries == 150); tries++) {
        if (tries == 150) { logf("FAILED: UStruct/FField layout not recognised -- plugins get no engine"); return 0; }
        if (tries == 5) logf("layout: MTCargo found but its properties are not recognised yet -- still trying");
        oSuper = oChildProps = fNext = fName = -1;
        Sleep(2000);
    }
    learnItemFlags();
    findKeep();
    g_tickIdx = nameIndexOf("ReceiveTick");
    logf("safe point for plugin work: ReceiveTick (name %u)", g_tickIdx);
    auto m = fields(cargo);
    if (!learnOffset(m)) { logf("FAILED: property Offset_Internal not found -- plugins get no engine"); return 0; }
    g_layout = { oFlags, oIndex, oClass, oName, oOuter, oSuper, oChildProps, fNext, fName, fOffset, g_stride };
    // MTCargo existing is not everything existing: native classes and their functions register in batches, module by
    // module. 2026-11-13 17:18 the engine was "ready" 3 s after start and eight plugins found functions missing (Boats,
    // Swim, Rear Cam, Time Keys ...). So also wait for one marker per module the plugins lean on, then 2 s more.
    {
        struct { const char *cls, *name, *outer; } marks[] = {
            {"Function", "IsIgnitionOn", "MTEngineComponent"},         // MotorTown's functions
            {"Function", "GetPlayerPawn", "GameplayStatics"},          // Engine
            {"Class", "WaterBodyOcean", "/Script/Water"},              // Water
            {"Function", "Montage_Play", "AnimInstance"},              // animation
            {"Function", "CreateDynamicMaterialInstance", "KismetMaterialLibrary"},
        };
        int waited = 0;
        for (auto& mk : marks)
            while (!findObject(mk.cls, mk.name, mk.outer)) {
                if (waited >= 120) { logf("engine: %s %s still missing after 2 min -- going on", mk.cls, mk.name); break; }
                Sleep(1000); waited++;
            }
        if (waited) logf("engine: waited %d s for every module to register", waited);
        Sleep(2000);
    }
      logf("engine ready: super+%x props+%x next+%x name+%x offset+%x", oSuper, oChildProps, fNext, fName, fOffset);
      SetEvent(g_engineReady);

      // The hook goes in NOW, not after the world is up. ProcessEvent is the
      // only way onto the game thread, and a plugin that wants to touch the
      // game before the first delivery has arrived (a key that opens a panel,
      // say) would otherwise wait for a world that is not coming.
      {
          int slots = installHook(cargo);
          logf("ProcessEvent: vtable index %d, %d slots hooked -- game-thread work %s",
               g_peIndex, slots, slots ? "runs" : "DISABLED");
          int actors = installActorHook();
          logf("ProcessEvent of actors: %d slots hooked%s", actors, actors < 0 ? " -- NOT FOUND, player calls go unseen" : actors ? "" : " (shared)");
      }

    // The memory watch: the live object count and the open handles, every 10 s. A leak that grows the object count is
    // the game's own (something is never collected); one that grows without it is native memory -- a texture, a mesh.
    // The walk is guarded: a count that is not a plain number means the game is tearing down, and the walk is skipped
    // rather than started (2026-11-15: an unguarded walk on a wild count is what held the game on "Stopping").
    {
        static std::unordered_map<uintptr_t, int> prevLive;  // the thread outlives this block
        std::thread([] {
            for (int i = 0; i < 600; i++) {
                Sleep(10000);
                if (WaitForSingleObject(g_engineReady, 0) != WAIT_OBJECT_0) continue;  // the engine is up
                DWORD handles = 0;
                GetProcessHandleCount(GetCurrentProcess(), &handles);
                int n = safeCount();
                if (n <= 0 || n > 4000000) { logf("memory: the object count reads %d -- the game is tearing down, skipping the walk", n); continue; }
                int live = 0;
                std::unordered_map<uintptr_t, int> now;
                for (int k = 0; k < n; k++) {
                    uintptr_t o = safeItem(k);
                    if (!o) continue;
                    live++;
                    now[get<uintptr_t>(o + oClass)]++;
                }
                // the process's own RAM too: a leak outside UObjects (plugin buffers, audio) shows only here
                PROCESS_MEMORY_COUNTERS_EX pm = {sizeof pm};
                K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
                logf("memory: %d objects in the table, %d live, %u handles open, %.2f GB private", n, live, handles,
                     pm.PrivateUsage / 1073741824.0);
                std::vector<std::pair<int, uintptr_t>> diff;
                for (auto& [cls, c] : now) {
                    auto it = prevLive.find(cls);
                    int before = it == prevLive.end() ? 0 : it->second;
                    if (c > before) diff.push_back({c - before, cls});
                }
                std::sort(diff.begin(), diff.end(), [](auto& a, auto& b) { return a.first > b.first; });
                std::string top;
                for (int k = 0; k < (int)diff.size() && k < 10; k++) {
                    char nm[128] = {0};
                    if (!safeNameTo(get<uint32_t>(diff[k].second + oName), nm, sizeof nm)) continue;  // the pool is gone
                    char b[160];
                    snprintf(b, sizeof b, "%s%s %+d", k ? ", " : "", nm, diff[k].first);
                    top += b;
                }
                if (!top.empty()) logf("new live objects since the last look: %s", top.c_str());
                prevLive.swap(now);
            }
        }).detach();
    }

    // Capitalist Economy owned this switch before the loader did; inherit its value.
    // Through the store, so the read cannot land in the middle of a plugin's write.
    std::wstring mb;
    g_ini.get(L"capitalist_economy.ini", L"Mappings", L"Export", mb);
      int was = _wtoi(mb.c_str());
      const bool exportMappings = iniInt(L"Mappings", L"Export", was) != 0;
      const bool exportCvars = iniInt(L"Mappings", L"ExportCvars", 0) != 0;
      // Everything below only serves the exports: with both off, stop scanning.
      if (!exportMappings && !exportCvars) return 0;

    // The world is up once a UWorld exists: the classes it uses are loaded. (2026-11-15: this waited for
    // MTDeliverySystem, which only ever exists in the company map -- so the export never ran on the harbour map and
    // the mappings after a game update were never written.)
    uintptr_t sysCls = findObject("Class", "World", "/Script/Engine");
    for (bool up = false; !up; ) {
        Sleep(1000);
        for (int i = 0, n = numObjects(); i < n && !up; i++) {
            uintptr_t o = object(i);
            up = o && !(get<uint32_t>(o + oFlags) & 0x10) && get<uintptr_t>(o + oClass) == sysCls;
        }
    }
    Sleep(10000);
      if (exportMappings) dumpMappings(m);
      // One file next to the mappings, for a modeller to look at and change.
      if (exportCvars) logf("cvars: %d exported to mt_loader_cvars.txt", dumpCvars());
      return 0;
  }

  // ---- the api ----
  struct Plugin { std::string name; FILE* log; int order; MtApi api; };

  static void apiLog(const MtApi* self, const char* fmt, ...) {
      va_list a; va_start(a, fmt); vlog(((Plugin*)self->plugin)->log, fmt, a); va_end(a);
  }
static int apiWait(uint32_t ms) { return WaitForSingleObject(g_engineReady, ms) == WAIT_OBJECT_0; }
static int apiRead(uintptr_t p, void* out, size_t n) { return rd(p, out, n); }
static int apiWrite(uintptr_t p, const void* in, size_t n) { return wr(p, in, n); }
static int copyOut(const std::string& s, char* buf, int cap) {
    if (!buf || cap <= 0) return 0;
    int n = (int)std::min<size_t>(s.size(), (size_t)cap - 1);
    memcpy(buf, s.data(), n); buf[n] = 0;
    return n;
}
static int apiName(uint32_t i, char* buf, int cap) { return copyOut(name(i), buf, cap); }
static int apiFname(uintptr_t at, char* buf, int cap) { return copyOut(fname(at), buf, cap); }
  static int apiNameIndex(const char* nm) { return (int)nameIndexOf(nm); }
  static int apiPoolNames(int (*fn)(const char*, void*), void* ctx) { return poolNames(fn, ctx); }

// Overwrite bytes in the game's code. The page is made writable for the write
// and restored afterwards, and the instruction cache is flushed so the change
// takes effect immediately.
static int apiPatch(uintptr_t addr, const void* bytes, int len) {
    if (!bytes || len <= 0 || addr < 0x10000) return 0;
    DWORD old = 0;
    if (!VirtualProtect((void*)addr, (SIZE_T)len, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy((void*)addr, bytes, (size_t)len);
    FlushInstructionCache(GetCurrentProcess(), (void*)addr, (SIZE_T)len);
    DWORD restore = 0;
    VirtualProtect((void*)addr, (SIZE_T)len, old, &restore);
    return 1;
}

  static uintptr_t apiModuleBase() { return (uintptr_t)GetModuleHandleW(nullptr); }
  static int apiNum() { return numObjects(); }
  static uintptr_t apiObject(int i) { return object(i); }
  // An asset a plugin loaded and hands to engine components: nothing in the engine references it, so a GC would free
  // it under them. Rooted for the rest of the session by the engine's own SetRootFlags (keep_root.h). 1 = done.
  // Game thread only: off it, a purge could free the item between the check and the call.
  static int apiKeep(uintptr_t o) {
      if (!g_setRootFlags || !o || GetCurrentThreadId() != g_gameThread) return 0;
      int i = get<int>(o + oIndex, -1);
      if (i < 0 || i >= numObjects() || object(i) != o) return 0;  // gone, garbage, or waiting for the purge
      uintptr_t it = itemOf(i);
      g_setRootFlags(it, kRootSet);
      return (get<int>(it + g_itemFlags) & kRootSet) != 0;
  }
  // The game is on its way out. A plugin's own thread watches this and ends itself.
  static int apiStopping() { return InterlockedCompareExchange(&g_stopping, 0, 0) != 0; }
  // every lookup a plugin makes that finds nothing, once each: after a game update this is the list of what moved
  // (some plugins probe optional names, so not every line is a fault)
  static void miss(const std::string& what) {
      static std::mutex m; static std::set<std::string> seen;
      std::lock_guard<std::mutex> g(m);
      if (seen.insert(what).second) logf("miss: %s", what.c_str());
  }
  static uintptr_t apiFind(const char* c, const char* n, const char* o) {
      uintptr_t r = findObject(c, n, o);
      if (!r) miss(std::string("object ") + (c ? c : "?") + " " + (n ? n : "?") + " in " + (o ? o : "?"));
      return r;
  }
  static int apiIsA(uintptr_t c, uintptr_t t) { return isA(c, t); }
  static uintptr_t apiFieldMiss(uintptr_t c, const char* n) {
      uintptr_t f = fieldOf(c, n);
      if (!f && c) miss(std::string("field ") + (n ? n : "?") + " on " + objName(c));
      return f;
  }
  static uintptr_t apiField(uintptr_t c, const char* n) { return apiFieldMiss(c, n); }
  static int apiFieldOffset(uintptr_t c, const char* n) { uintptr_t f = apiFieldMiss(c, n); return f ? get<int>(f + fOffset, -1) : -1; }

  // Declare a value for a key in one of the loader's ini files. The file's
  // own value wins over a default (the user edits these by hand), and the
  // plugin that loaded first wins over a later one -- the conflict is logged,
  // with both values.
  static int apiIniSet(const MtApi* self, const wchar_t* file, const wchar_t* section, const wchar_t* key,
                       const wchar_t* value, int force) {
      if (!file || !section || !key || !value) return 0;
      Plugin* p = self ? (Plugin*)self->plugin : nullptr;
      std::wstring owner = p ? widen(p->name) : L"?";
      int order = p ? p->order : 0;
      std::wstring conflict;
      ini::Store::Result r = g_ini.declare(file, section, key, value, force != 0, owner, order, &conflict);
      if (!conflict.empty()) iniLog(conflict.c_str());
      return r == ini::Store::APPLIED;
  }
  static int apiIniGet(const wchar_t* file, const wchar_t* section, const wchar_t* key, wchar_t* buf, int cap) {
      if (!file || !section || !key || !buf || cap <= 0) return 0;
      std::wstring v;
      if (!g_ini.get(file, section, key, v)) { buf[0] = 0; return 0; }
      int n = (int)std::min<size_t>(v.size(), (size_t)cap - 1);
      memcpy(buf, v.data(), n * sizeof(wchar_t)); buf[n] = 0;
      return n;
  }
static int apiRun(MtGameThreadFn fn, void* ctx) {
    if (!fn) return 0;
    // The game is closing: nothing is queued any more.
    if (InterlockedCompareExchange(&g_stopping, 0, 0)) return 0;
    EnterCriticalSection(&g_queueLock); g_queue.emplace_back(fn, ctx); LeaveCriticalSection(&g_queueLock);
    InterlockedExchange(&g_queued, 1);
    return 1;
}
// A null function is a plugin's mistake -- a name that has not loaded -- and calling into it took the game down
// (2026-11-16: the helicopter plugin called one that was missing and the game crashed in ProcessEvent).
// A plugin's call into the engine, guarded. The engine dereferences the object it is called on,
// and an object the game has destroyed (a vehicle the player just left, a water subsystem from a
// world that is gone) is a null read inside the engine -- the crash of 2026-11-18, in the wave
// clock's read, 39 s into a session: the game's own code faulted with no plugin frame on the stack,
// because the plugin's call was what led there. The fault is caught here, so the plugin carries on
// (the parameters stay as they were) and the game keeps running.
//
// The game's OWN calls are not guarded: they go through the hook, which calls the engine directly.
static volatile LONG pluginCallFaulted = 0;
// Names read through the guarded get(): the object may be gone. Its own function, so apiPE can hold __try.
static void logFaultedCall(uintptr_t obj, uintptr_t func) {
    logf("a plugin's engine call faulted: %s on %s (class %s) -- the call is skipped", objName(func).c_str(), objName(obj).c_str(),
         objName(get<uintptr_t>(obj + oClass)).c_str());
}
// A function of one class called on an object of another reads and writes past that object's end, mostly
// without faulting: that was the purple screen (SceneComponent.SetVisibility on an ActorComponent, 2026-12-22).
// Logged, not blocked. Each (function, class) pair is looked at once; a lost race only looks again.
static bool wrongClass(uintptr_t cls, uintptr_t owner) {
    if (!cls || !owner || oSuper < 0 || isA(cls, owner)) return false;
    for (int i = 0; i < 32 && owner; i++, owner = get<uintptr_t>(owner + oSuper))
        if (objName(owner) == "Interface") return false;  // the object implements it, it does not derive from it
    return true;
}
static void checkCall(uintptr_t obj, uintptr_t func) {
    static volatile LONG64 seen[4096];
    static volatile LONG told = 0;
    uintptr_t cls = get<uintptr_t>(obj + oClass);
    LONG64 key = (LONG64)(func * 31 + cls);
    volatile LONG64& slot = seen[((uint64_t)key * 0x9E3779B97F4A7C15ull) >> 52];
    if (slot == key) return;
    slot = key;
    uintptr_t owner = get<uintptr_t>(func + oOuter);
    if (wrongClass(cls, owner) && InterlockedIncrement(&told) <= 32)
        logf("a plugin calls %s.%s on %s, which is a %s", objName(owner).c_str(), objName(func).c_str(), objName(obj).c_str(), objName(cls).c_str());
}
static void apiPE(uintptr_t obj, uintptr_t func, void* parms) {
    // The game is on its way out: nothing of a plugin's touches the engine any more (2026-11-17:
    // the game hung on "stopping" -- a plugin's tick ran inside the teardown and waited for a lock
    // one of its own threads held while it was inside the engine).
    if (InterlockedCompareExchange(&g_stopping, 0, 0)) return;
    if (!g_pe || !func) return;
    checkCall(obj, func);
    __try {
        g_pe(obj, func, parms, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (InterlockedIncrement(&pluginCallFaulted) <= 8) logFaultedCall(obj, func);  // the first few say which call it is
    }
}
static int apiHooked() { return g_pe != nullptr; }

static int apiWatch(const char* const* names, int count, MtPeHookFn fn, void* ctx) {
    if (!names || count <= 0 || !fn) return 0;
    int added = 0;
    for (int i = 0; i < count; i++) {
        uint32_t idx = 0, num = 0;
        if (!names[i] || !funcFName(names[i], &idx, &num)) {
            logf("watch: '%s' is not loaded -- not registered", names[i] ? names[i] : "?");
            continue;
        }
        EnterCriticalSection(&g_watchLock);
        LONG n = g_watchCount;
        bool dup = false;
        // The same callback again is a no-op, so a plugin can retry a whole list.
        // Another callback on the same function is a separate watcher.
        for (LONG k = 0; k < n; k++)
            if (g_watchIdx[k] == idx && g_watchNum[k] == num && g_watchFn[k] == fn && g_watchCtx[k] == ctx) { dup = true; break; }
        bool full = !dup && n >= 4096;
        if (!dup && !full) {
            g_watchIdx[n] = idx; g_watchNum[n] = num; g_watchFn[n] = fn; g_watchCtx[n] = ctx;
            InterlockedOr64((volatile LONG64*)&g_watchBits[(idx & 0xFFFF) >> 6], 1ll << (idx & 63));  // before the count publishes it
            InterlockedExchange(&g_watchCount, n + 1);   // publishes the entry
        }
        LeaveCriticalSection(&g_watchLock);
        if (full) { logf("watch: table full -- '%s' not registered", names[i]); break; }
        if (!dup) logf("watch: '%s' -> FName %u:%u", names[i], idx, num);
        added++;
    }
    return added ? 1 : 0;
}

// ---- plugins: plugins\mt_plugin_*.dll, alphabetical ----
static DWORD WINAPI loadPlugins(LPVOID) {
    std::wstring dir = exeDir() + L"plugins\\";
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"mt_plugin_*.dll").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) files.push_back(fd.cFileName);
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(files.begin(), files.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    logf("%zu plugin(s) in plugins\\ (mt_plugin_*.dll, alphabetical)", files.size());
    int order = 0;
    for (auto& f : files) {
        std::wstring path = dir + f;
        std::string nm;
        for (wchar_t c : f) nm += (char)c;
        // Look for PluginInit before running anything: mapped this way, the DLL's
        // DllMain does not run. A DLL that does its work from DllMain must never be
        // loaded and then freed -- its threads would run in unmapped code, which
        // is how a DllMain-style probe once took the game down.
        HMODULE peek = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        bool conforms = peek && GetProcAddress(peek, "PluginInit");
        if (peek) FreeLibrary(peek);
        if (!conforms) { logf("plugin %s: no PluginInit export -- skipped, not run", nm.c_str()); continue; }
        HMODULE mod = LoadLibraryW(path.c_str());
        if (!mod) { logf("plugin %s: LoadLibrary failed (%lu)", nm.c_str(), GetLastError()); continue; }
        auto init = (MtPluginInitFn)GetProcAddress(mod, "PluginInit");
        if (!init) { logf("plugin %s: PluginInit vanished on load", nm.c_str()); continue; }
        auto* p = new Plugin{ nm, nullptr, order++, {} };  // lives for the process
        std::wstring who = f.substr(0, f.size() - 4);  // mt_plugin_EcuTuning.dll -> EcuTuning
        if (_wcsnicmp(who.c_str(), L"mt_plugin_", 10) == 0) who = who.substr(10);
        p->log = logsOn() && pluginLogs(who) ? _wfopen(logFile(who).c_str(), L"w") : nullptr;
        p->api = { MT_KEEP_ROOTS_VERSION, sizeof(MtApi), apiLog, apiWait, &g_layout, apiRead, apiWrite, apiName, apiFname,
                     apiNum, apiObject, apiFind, apiIsA, apiField, apiFieldOffset, apiRun, apiPE, apiHooked, p, apiWatch, apiNameIndex, apiPatch, apiModuleBase, apiIniSet, apiIniGet, apiPoolNames, apiKeep, apiStopping };
        int rc = init(&p->api);
        logf("plugin %s: PluginInit -> %d", nm.c_str(), rc);
    }
    return 0;
}

// ECVF_Cheat unlock ([CVars] UnlockCheat=1 in mt_loader.ini, on by default). A shipping build will not set a cheat
// console variable from the console, an ini or UserEngine.ini [ConsoleVariables]; most mh.* economy and limit variables
// are cheat ones. Learnt from Balledk's "CVar INI Unlocker" (winhttp.dll, v1.6, 2026-11-13): two one-byte patches in the
// exe's code, made in DllMain -- before the engine's static variables register, which a plugin thread would race:
//   registration (AddConsoleObject): GetFlags(); test al,1 (ECVF_Cheat); jnz ...  -> test al,0
//   setting (OnCVarChange):          mov esi,eax; and sil,1; cmp edi,01000000h   -> and sil,0
// Each pattern must match exactly once, or nothing is written. Already 0 (his dll ran first): not found, harmless.
// The 0.7.20 builds since 11-12 compile the setter's GetFlags() call as `call rdx`, not `call [rdx+18h]`, which is why
// the pattern starts after the call (his v1.6 misses that one).
static void unlockCheatCvars() {
    if (iniInt(L"CVars", L"UnlockCheat", 1) == 0) { logf("cvars: cheat variables left locked ([CVars] UnlockCheat=0)"); return; }
    auto exe = (uint8_t*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uint8_t* text = nullptr; size_t size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (!memcmp(sec[i].Name, ".text", 6)) { text = exe + sec[i].VirtualAddress; size = sec[i].Misc.VirtualSize; }
    if (!text) { logf("cvars: no .text section -- cheat variables left locked"); return; }
    struct Site { const char* what; uint8_t pat[16]; int len, at; } sites[] = {
        {"registration", {0x40, 0x32, 0xFF, 0x48, 0x8B, 0x06, 0x48, 0x8B, 0xCE, 0xFF, 0x50, 0x18, 0xA8, 0x01, 0x75}, 15, 13},
        {"setting", {0x8B, 0xF0, 0x40, 0x80, 0xE6, 0x01, 0x81, 0xFF, 0x00, 0x00, 0x00, 0x01, 0x75}, 13, 5},
    };
    for (auto& st : sites) {
        uint8_t* hit = nullptr; int n = 0, done = 0;
        uint8_t unlocked[16];
        memcpy(unlocked, st.pat, st.len); unlocked[st.at] = 0;
        for (size_t i = 0; i + st.len <= size; i++) {
            if (text[i] != st.pat[0]) continue;
            if (!memcmp(text + i, st.pat, st.len)) { hit = text + i; n++; }
            else if (!memcmp(text + i, unlocked, st.len)) done++;
        }
        // Balledk's winhttp.dll does the same patches; whichever dll loads first makes them, the other finds them made.
        if (n == 0 && done == 1) { logf("cvars: %s check already unlocked (another mod, e.g. CVar INI Unlocker)", st.what); continue; }
        if (n != 1) { logf("cvars: %s check found %d times (%d already unlocked) -- left as it is", st.what, n, done); continue; }
        DWORD old;
        if (!VirtualProtect(hit + st.at, 1, PAGE_EXECUTE_READWRITE, &old)) { logf("cvars: %s check not writable", st.what); continue; }
        hit[st.at] = 0;
        VirtualProtect(hit + st.at, 1, old, &old);
        FlushInstructionCache(GetCurrentProcess(), hit + st.at, 1);
        logf("cvars: %s check unlocked at exe+%llx", st.what, (unsigned long long)(hit + st.at - exe));
    }
}

BOOL APIENTRY DllMain(HMODULE h, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        g_self = h;
        g_gameThread = GetCurrentThreadId();
        InitializeCriticalSection(&g_queueLock);
        InitializeCriticalSection(&g_watchLock);
        InitializeCriticalSection(&g_logLock);
        g_logWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 0, logWriter, nullptr, 0, nullptr));
        g_engineReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_log = logsOn() ? _wfopen(logFile(L"Loader").c_str(), L"w") : nullptr;
        // The loader owns the ini files the plugins write, so two plugins that
        // set different keys of the same file cannot overwrite each other.
        g_ini.init(exeDir(), iniLog);
        logf("Motor Town plugin loader, api v%d", MT_KEEP_ROOTS_VERSION);
        unlockCheatCvars();  // before any thread: the engine registers its console variables as it starts
        // Both run once DllMain returns and the loader lock is free.
        CloseHandle(CreateThread(nullptr, 0, discover, nullptr, 0, nullptr));
        CloseHandle(CreateThread(nullptr, 0, loadPlugins, nullptr, 0, nullptr));
        CloseHandle(CreateThread(nullptr, 0, watchWorld, nullptr, 0, nullptr));
    }
    return TRUE;
}
