// The ProcessEvent hook without the game: the loader's own code, with a stand-in for the engine's ProcessEvent.
// Checks that a watcher can edit and block a call, and that plugin work only runs at a safe point.
#include "../src/loader.cpp"

static int failed, engineRan, workRan;
static void check(bool ok, const char* what) { printf("  %-70s %s\n", what, ok ? "ok" : "FAIL"); if (!ok) failed = 1; }
static void __fastcall engine(uintptr_t, uintptr_t, void* parms, uintptr_t) { engineRan = parms ? *(int*)parms : -1; }
static int edit(uintptr_t, uintptr_t, void* parms, void*) { *(int*)parms = 7; return 0; }
static int block(uintptr_t, uintptr_t, void*, void*) { return 1; }
static void work(void*) { workRan++; }
static uintptr_t makeFunc(uint32_t name) { char* f = (char*)calloc(1, 64); *(uint32_t*)(f + oName) = name; return (uintptr_t)f; }
static void watch(uint32_t name, MtPeHookFn fn) {
    g_watchIdx[g_watchCount] = name; g_watchFn[g_watchCount] = fn;
    g_watchBits[(name & 0xFFFF) >> 6] |= 1ll << (name & 63); g_watchCount++;
}
static int call(uintptr_t func) { int v = 1; engineRan = 0; hookPE(0, func, &v, 0); return engineRan; }
static void pump() { MSG m; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m); }

int main() {
    InitializeCriticalSection(&g_queueLock); InitializeCriticalSection(&g_watchLock); InitializeCriticalSection(&g_logLock);
    g_gameThread = GetCurrentThreadId(); g_pe = (ProcessEventFn)&engine; g_tickIdx = 100;
    uintptr_t plain = makeFunc(5), tick = makeFunc(100), edited = makeFunc(6), blocked = makeFunc(8);
    watch(6, edit); watch(8, block);
    check(call(plain) == 1, "an unwatched call runs as it is");
    check(call(edited) == 7, "a watcher changes a call's parameters");
    check(call(blocked) == 0, "a watcher blocks a call");
    call(tick);
    apiRun(work, nullptr); call(plain);
    check(!workRan, "work waits while the game is ticking");
    call(tick);
    check(workRan == 1, "work runs at a tick");
    apiRun(work, nullptr); call(plain); call(plain);
    check(workRan == 1, "no tick: not run inside another call");
    pump();
    check(workRan == 2, "it runs at the next message pump");
    for (int i = 0; i < 50; i++) { apiRun(work, nullptr); call(plain); call(plain); pump(); }
    check(workRan == 52, "without ticks work still runs once every frame");
    apiRun(work, nullptr); g_pumpAsked = GetTickCount64() - 6000; call(plain);
    check(workRan == 53, "no pump and no window (a server): run after five seconds");
    apiRun(work, nullptr); call(plain);
    check(workRan == 54, "and there at every call from then on");
    apiRun(work, nullptr); g_stopping = 1;
    check(call(plain) == 1 && call(blocked) == 1, "closing: the game's own calls still run, watchers do not");
    call(tick); pump();
    check(workRan == 54 && !apiRun(work, nullptr), "closing: no plugin work runs or is queued");
    oSuper = 0x28;
    uintptr_t base = makeFunc(20), scene = makeFunc(21), mesh = makeFunc(22);  // classes: scene and mesh under base
    *(uintptr_t*)(scene + oSuper) = base; *(uintptr_t*)(mesh + oSuper) = scene;
    check(!wrongClass(mesh, scene) && !wrongClass(scene, scene), "a function of the object's own class or a parent is fine");
    check(wrongClass(base, scene), "a function of a class the object is not is reported");
    printf("%s\n", failed ? "hook test FAILED" : "hook test passed");
    return failed;
}
