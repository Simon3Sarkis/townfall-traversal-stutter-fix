// ============================================================================
//  uecon.cpp - EXPERIMENTAL: Unreal console variables set after startup
// ----------------------------------------------------------------------------
//  Some console variables can't go in Engine.ini: the engine reads that file
//  before the module that owns the variable has registered it, keeps the
//  value as text, and when the module registers it as a number it stops the
//  game ("can't be replaced with the new one of different type"). Townfall
//  does exactly that with wp.Runtime.OverrideRuntimeSpatialHashLoadingRange.
//
//  This sets such variables the way the game's own console would, once they
//  exist: it finds the engine's console manager and its FindConsoleVariable
//  through addresses taken from the game's PDB (tools/find_console.py writes
//  them into glidepath.ini), checks a couple of times a second until the
//  variable is registered, then calls its Set once.
//
//  glidepath.ini:
//    [UE.Symbols]                    ; for one exact build of the game's exe
//    ExeSize = 173128704
//    ConsoleManager = 0x9CFC910      ; IConsoleManager::Singleton (a pointer)
//    FindConsoleVariable = 0x191016C ; FConsoleManager::FindConsoleVariable
//    SetFunctions = 0x1F11324,0x190DC94  ; FConsoleVariable(Ref)<T>::Set
//    [UE.Console]
//    wp.Runtime.OverrideRuntimeSpatialHashLoadingRange = 1000000
//
//  A different exe (a game update) and anything that doesn't match switches
//  this off with a log line; every call into the game is guarded.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "third_party/minhook/include/MinHook.h"

// ----------------------------------------------------------------------------
// Console COMMANDS ([UE.Commands]) need the game thread and a world: some
// "variables" are really commands with arguments (Townfall:
// wp.Runtime.OverrideRuntimeSpatialHashLoadingRange -grid=N -range=R). They run
// from inside UWorld::Tick (hooked at its PDB address), once per new game world
// that uses World Partition, DelayTicks frames after it first ticks.
//   [UE.Symbols] WorldTick, ProcessConsoleInput, GWarn, IsGameWorld,
//                GetWorldPartition (RVAs)
//   [UE.Commands] Run = <command line>      (one per line, several allowed)
//                 DelayTicks = 60
// ----------------------------------------------------------------------------
typedef void (__fastcall* PFN_WorldTick)(void* world, int tickType, float dt);
typedef bool (__fastcall* PFN_ProcessInput)(void* mgr, const wchar_t* input, void* ar, void* world);
typedef bool (__fastcall* PFN_WorldBool)(void* world);
typedef void* (__fastcall* PFN_WorldPtr)(void* world);

static wchar_t  s_cmds[8][256]; static int s_nCmds;
static int      s_delayTicks = 60;
static UINT_PTR s_worldTick, s_procInput, s_gwarn, s_isGame, s_getWP;
static PFN_WorldTick o_WorldTick;
struct WorldSeen { void* w; int ticks; bool done; };
static WorldSeen s_worlds[8];

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log;
#define CLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

typedef void* (__fastcall* PFN_FindCVar)(void* self, const wchar_t* name, bool track);
typedef void (__fastcall* PFN_Set)(void* self, const wchar_t* value, unsigned flags, unsigned long long tag);

static const unsigned ECVF_SetBySystemSettingsIni = 0x04000000;   // the same priority Engine.ini would have had

struct Entry { char name[160]; char value[64]; bool done; };
static Entry s_entries[16];
static int   s_n;
static UINT_PTR s_base;
static UINT_PTR s_mgr, s_find;
static UINT_PTR s_set[8]; static int s_nSet;

static UINT_PTR Hex(const char* s) { return (UINT_PTR)_strtoui64(s, NULL, 0); }

// Guarded calls into the game (no C++ objects in these: __try).
static void* SafeFind(const wchar_t* name)
{
    __try
    {
        void* mgr = *(void**)(s_base + s_mgr);
        if (!mgr) return NULL;
        return ((PFN_FindCVar)(s_base + s_find))(mgr, name, false);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (void*)-1; }
}

static int SafeSet(void* cvar, const wchar_t* value)
{
    __try
    {
        void** vt = *(void***)cvar;
        for (int i = 0; i < 64; ++i)
            for (int k = 0; k < s_nSet; ++k)
                if ((UINT_PTR)vt[i] == s_base + s_set[k])
                {
                    ((PFN_Set)vt[i])(cvar, value, ECVF_SetBySystemSettingsIni, 0);   // tag: NAME_None
                    return i;
                }
        return -1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
}

static void* SafeManager()
{
    __try { return *(void**)(s_base + s_mgr); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (void*)-1; }
}

static DWORD WINAPI ConsoleThread(LPVOID)
{
    int left = s_n;
    bool controlDone = false;
    for (int tries = 0; left > 0 && tries < 1200; ++tries)   // up to 10 minutes
    {
        Sleep(500);
        // a control: r.VSync is registered in every UE game from the start; if it
        // isn't found either, the lookup itself is wrong, not the variable's timing
        if (!controlDone)
        {
            void* mgr = SafeManager();
            if (mgr && mgr != (void*)-1)
            {
                void* vs = SafeFind(L"r.VSync");
                CLOG("UE CONSOLE: console manager at %p; control lookup r.VSync -> %p%s", mgr, vs,
                     vs == (void*)-1 ? " (crashed)" : vs ? "" : " (NOT FOUND - the lookup isn't working)");
                controlDone = true;
            }
            else if (tries % 10 == 0) CLOG("UE CONSOLE: console manager not created yet (%p)", mgr);
        }
        if (tries && tries % 30 == 0)
            for (int i = 0; i < s_n; ++i)
                if (!s_entries[i].done) CLOG("UE CONSOLE: %s still not registered after %.0f s", s_entries[i].name, tries * 0.5);
        for (int i = 0; i < s_n; ++i)
        {
            Entry& e = s_entries[i];
            if (e.done) continue;
            wchar_t wname[160], wval[64];
            MultiByteToWideChar(CP_UTF8, 0, e.name, -1, wname, 160);
            MultiByteToWideChar(CP_UTF8, 0, e.value, -1, wval, 64);
            void* cv = SafeFind(wname);
            if (cv == (void*)-1) { CLOG("UE CONSOLE: looking up %s crashed - stopped", e.name); return 0; }
            if (!cv) continue;   // not registered yet
            int slot = SafeSet(cv, wval);
            e.done = true; --left;
            if (slot >= 0) CLOG("UE CONSOLE: %s = %s set (%.1f s after start, Set at vtable slot %d)", e.name, e.value, tries * 0.5 + 0.5, slot);
            else CLOG("UE CONSOLE: %s found but its Set isn't one of SetFunctions (%d) - not set", e.name, slot);
        }
    }
    if (left) CLOG("UE CONSOLE: %d variable(s) never appeared in 10 minutes", left);
    return 0;
}

// Guarded: is this a game world with World Partition? 1 yes, 0 no, -1 crashed.
static int SafeWorldCheck(void* w, bool* isGame, bool* hasWP)
{
    __try
    {
        *isGame = ((PFN_WorldBool)(s_base + s_isGame))(w);
        *hasWP = ((PFN_WorldPtr)(s_base + s_getWP))(w) != NULL;
        return *isGame && *hasWP;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Guarded: one console command in world `w`. 1 handled, 0 not, -1 crashed.
static int SafeRun(void* w, const wchar_t* cmd)
{
    __try
    {
        void* mgr = *(void**)(s_base + s_mgr);
        void* ar = *(void**)(s_base + s_gwarn);
        if (!mgr || !ar) return 0;
        return ((PFN_ProcessInput)(s_base + s_procInput))(mgr, cmd, ar, w) ? 1 : 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static void __fastcall h_WorldTick(void* w, int tickType, float dt)
{
    o_WorldTick(w, tickType, dt);
    // per world: count its ticks, run the commands once after DelayTicks
    WorldSeen* ws = NULL;
    for (auto& s : s_worlds) if (s.w == w) { ws = &s; break; }
    if (!ws)
    {
        for (auto& s : s_worlds) if (!s.w || s.done) { s = { w, 0, false }; ws = &s; break; }
        if (!ws) return;
    }
    if (ws->done || ++ws->ticks < s_delayTicks) return;
    ws->done = true;
    bool isGame = false, hasWP = false;
    int ok = SafeWorldCheck(w, &isGame, &hasWP);
    if (ok <= 0)
    {
        CLOG("UE COMMANDS: world %p skipped (%s)", w, ok < 0 ? "check crashed" : !isGame ? "not a game world" : "no World Partition");
        return;
    }
    for (int i = 0; i < s_nCmds; ++i)
    {
        int r = SafeRun(w, s_cmds[i]);
        char c[256]; WideCharToMultiByte(CP_UTF8, 0, s_cmds[i], -1, c, sizeof(c), NULL, NULL);
        CLOG("UE COMMANDS: world %p, %d ticks in: \"%s\" -> %s", w, ws->ticks, c,
             r > 0 ? "handled" : r == 0 ? "NOT handled (unknown command?)" : "CRASHED (caught)");
    }
}

static DWORD WINAPI CommandHookThread(LPVOID)
{
    void* target = (void*)(s_base + s_worldTick);
    MH_STATUS st = MH_ERROR_NOT_INITIALIZED;
    for (int i = 0; i < 100 && st == MH_ERROR_NOT_INITIALIZED; ++i)   // Glidepath initializes MinHook on its own thread
    {
        st = MH_CreateHook(target, (void*)h_WorldTick, (void**)&o_WorldTick);
        if (st == MH_ERROR_NOT_INITIALIZED) Sleep(100);
    }
    if (st == MH_OK) st = MH_EnableHook(target);
    CLOG("UE COMMANDS: UWorld::Tick (+0x%llX) %s - %d command(s), %d ticks into each new game world",
         (unsigned long long)s_worldTick, st == MH_OK ? "hooked" : MH_StatusToString(st), s_nCmds, s_delayTicks);
    return 0;
}

void UeConSetLog(PFN_Log fn) { s_log = fn; }

void UeConInit(const char* ini)
{
    static char sec[8192];
    DWORD len = GetPrivateProfileSectionA("UE.Console", sec, sizeof(sec), ini);
    for (char* p = sec; len && *p && s_n < 16; p += strlen(p) + 1)
    {
        if (*p == ';' || *p == '#') continue;
        const char* eq = strchr(p, '=');
        if (!eq) continue;
        Entry& e = s_entries[s_n];
        size_t kn = (size_t)(eq - p);
        while (kn && (p[kn - 1] == ' ' || p[kn - 1] == '\t')) --kn;
        if (!kn || kn >= sizeof(e.name)) continue;
        memcpy(e.name, p, kn); e.name[kn] = 0;
        const char* v = eq + 1; while (*v == ' ' || *v == '\t') ++v;
        strncpy_s(e.value, sizeof(e.value), v, _TRUNCATE);
        e.done = false;
        ++s_n;
    }
    // [UE.Commands]: every "Run = ..." line, and DelayTicks
    len = GetPrivateProfileSectionA("UE.Commands", sec, sizeof(sec), ini);
    for (char* p = sec; len && *p && s_nCmds < 8; p += strlen(p) + 1)
    {
        if (*p == ';' || *p == '#' || _strnicmp(p, "Run", 3) != 0) continue;
        const char* eq = strchr(p, '=');
        if (!eq) continue;
        const char* v = eq + 1; while (*v == ' ' || *v == '\t') ++v;
        if (*v) MultiByteToWideChar(CP_UTF8, 0, v, -1, s_cmds[s_nCmds++], 256);
    }
    s_delayTicks = GetPrivateProfileIntA("UE.Commands", "DelayTicks", 60, ini);
    if (s_delayTicks < 1) s_delayTicks = 1;
    if (!s_n && !s_nCmds) return;

    char buf[256];
    GetPrivateProfileStringA("UE.Symbols", "ExeSize", "0", buf, sizeof(buf), ini);
    unsigned long long want = _strtoui64(buf, NULL, 0);
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
    unsigned long long have = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    if (!want || want != have)
    {
        CLOG("UE CONSOLE: off - [UE.Symbols] is for an exe of %llu bytes, this one is %llu (a game update?)", want, have);
        return;
    }
    GetPrivateProfileStringA("UE.Symbols", "ConsoleManager", "", buf, sizeof(buf), ini); s_mgr = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "FindConsoleVariable", "", buf, sizeof(buf), ini); s_find = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "WorldTick", "", buf, sizeof(buf), ini); s_worldTick = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "ProcessConsoleInput", "", buf, sizeof(buf), ini); s_procInput = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "GWarn", "", buf, sizeof(buf), ini); s_gwarn = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "IsGameWorld", "", buf, sizeof(buf), ini); s_isGame = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "GetWorldPartition", "", buf, sizeof(buf), ini); s_getWP = Hex(buf);
    GetPrivateProfileStringA("UE.Symbols", "SetFunctions", "", buf, sizeof(buf), ini);
    char* ctx = NULL;
    for (char* t = strtok_s(buf, ", ", &ctx); t && s_nSet < 8; t = strtok_s(NULL, ", ", &ctx)) s_set[s_nSet++] = Hex(t);
    s_base = (UINT_PTR)GetModuleHandleA(NULL);
    if (s_n)
    {
        if (!s_mgr || !s_find || !s_nSet) CLOG("UE CONSOLE: off - [UE.Symbols] incomplete for variables");
        else
        {
            CLOG("UE CONSOLE: EXPERIMENTAL - %d variable(s) to set once registered (console manager +0x%llX, find +0x%llX, %d Set functions)",
                 s_n, (unsigned long long)s_mgr, (unsigned long long)s_find, s_nSet);
            HANDLE t = CreateThread(NULL, 0, ConsoleThread, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
    if (s_nCmds)
    {
        if (!s_mgr || !s_worldTick || !s_procInput || !s_gwarn || !s_isGame || !s_getWP)
            CLOG("UE COMMANDS: off - [UE.Symbols] needs ConsoleManager, WorldTick, ProcessConsoleInput, GWarn, IsGameWorld, GetWorldPartition");
        else
        {
            HANDLE t = CreateThread(NULL, 0, CommandHookThread, NULL, 0, NULL);
            if (t) CloseHandle(t);
        }
    }
}
