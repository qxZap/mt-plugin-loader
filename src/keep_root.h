// The engine's own AddToRoot, found in the exe. Pure over the .text bytes, so tools\keep_test.cpp checks it on the real exe.
//
// UE 5.5's GC starts from a private set (GRoots, GarbageCollection.cpp: MarkRootObjectsAsReachable), and only
// FUObjectItem::SetRootFlags adds to it. The RootSet bit alone keeps nothing, and once it is set by hand a real
// SetRootFlags skips the insert: so nothing here ever writes that bit itself.
//
// The function is accepted only when both hold, otherwise keep() is off (it returns 0 and roots nothing):
//   1. its code occurs once: EnterCriticalSection, read [item+8], test against EInternalObjectFlags_RootFlags (6E500000h);
//   2. the engine's inlined AddToRoot sites call it: "mov edx,40000000h (RootSet); call it" (56 times on 0.7.20 b1146).
#pragma once
#include <cstdint>
#include <cstring>

namespace keeproot {
constexpr int kItemFlags = 8;  // where that code reads and writes the flags; the loader's learnt offset has to agree
constexpr int kMinCallers = 8;

struct Found { const uint8_t* fn; int matches, callers; };

inline Found findSetRootFlags(const uint8_t* t, size_t n) {
    static const int P[] = {
        0x40, 0x53, 0x56, 0x48, 0x83, 0xEC, 0x48,  // push rbx; push rsi; sub rsp,48h
        0x48, 0x8B, 0xD9,                          // mov rbx,rcx          (the FUObjectItem)
        0x48, 0x89, 0x7C, 0x24, 0x70,
        0x48, 0x8D, 0x0D, -1, -1, -1, -1,          // lea rcx,[GRootsCritical]
        0x8B, 0xFA,                                // mov edi,edx          (FlagsToSet)
        0xFF, 0x15, -1, -1, -1, -1,                // call [EnterCriticalSection]
        0x8B, 0x43, 0x08,                          // mov eax,[rbx+8]      (Flags)
        0xA9, 0x00, 0x00, 0x50, 0x6E,              // test eax,RootFlags
        0x0F, 0x85,                                // jnz: already in GRoots
    };
    const size_t m = sizeof P / sizeof *P;
    Found r{nullptr, 0, 0};
    const uint8_t* at = nullptr;
    for (size_t i = 0; i + m <= n; i++) {
        if (t[i] != P[0]) continue;
        size_t k = 1;
        while (k < m && (P[k] < 0 || t[i + k] == P[k])) k++;
        if (k == m) { at = t + i; r.matches++; }
    }
    if (r.matches != 1) return r;
    static const uint8_t site[] = {0xBA, 0x00, 0x00, 0x00, 0x40, 0xE8};
    for (size_t i = 0; i + 10 <= n; i++) {
        if (t[i] != site[0] || memcmp(t + i, site, sizeof site)) continue;
        int32_t rel;
        memcpy(&rel, t + i + 6, 4);
        if ((int64_t)(i + 10) + rel == at - t) r.callers++;
    }
    if (r.callers >= kMinCallers) r.fn = at;
    return r;
}
}  // namespace keeproot
