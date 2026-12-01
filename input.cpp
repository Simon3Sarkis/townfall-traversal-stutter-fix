// ============================================================================
//  input.cpp - Glidepath's controller recorder and replayer (test automation)
// ----------------------------------------------------------------------------
//  GLIDEPATH 0.4. For repeatable test runs without the player: a route is
//  played once with recording on, and replayed afterwards by a runner script
//  (tools/coldrun.py) that launches the game, gets through the menu, plays
//  the route back and quits.
//
//  The game's controller reads (XInputGetState, hooked in every XInput DLL
//  the game has loaded) are where both happen:
//    RECORD  ([Input] Mode = record): RecordKey (F10) starts and stops; every
//            change of controller 0's state is written with its time. Each
//            start makes the next numbered file: glidepath_input_1.rec (the
//            menu), _2.rec (the route) (text: ms buttons LT RT LX LY RX RY).
//    REPLAY  ([Input] Mode = replay): controller 0 always reads as connected.
//            Commands come from glidepath_input.ctl ("<n> tap A",
//            "<n> play 2", "<n> stop" - a new <n> is a new command); "play k"
//            feeds recording k back from its start. Outside a tap or a
//            replay the real controller (if any) passes through.
//  In both modes glidepath_status.txt is rewritten every second (frames,
//  worst frame, GPU resource creates, replay state) for the runner to follow.
//  Keyboard and mouse are not recorded.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <vector>

typedef void (*PFN_Log)(const char*, ...);
static PFN_Log s_log;
#define ILOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)
bool GpHookCode(void* target, void* detour, void** orig);   // glidepath.cpp (MinHook, under its lock)

#pragma pack(push, 1)
struct Pad { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
struct PadState { DWORD packet; Pad pad; };
#pragma pack(pop)
struct Sample { DWORD ms; Pad pad; };

enum { MODE_OFF, MODE_RECORD, MODE_REPLAY };
static int  s_mode = MODE_OFF;
static int  s_recordKey = VK_F10;
static char s_recPath[MAX_PATH], s_ctlPath[MAX_PATH], s_statusPath[MAX_PATH], s_dir[MAX_PATH];
static int  s_segment;   // recordings are numbered: glidepath_input_1.rec (the menu), _2.rec (the route), ...
static void SegmentPath(int n) { _snprintf_s(s_recPath, sizeof(s_recPath), _TRUNCATE, "%sglidepath_input_%d.rec", s_dir, n); }
static LONGLONG s_freq;
static LONGLONG NowTicks() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

static SRWLOCK s_lock = SRWLOCK_INIT;
static std::vector<Sample> s_rec;          // recording being made, or loaded for replay
static volatile LONG s_recording, s_playing, s_done;
static LONGLONG s_t0;                      // start of the recording / replay (QPC)
static Pad   s_last;                       // last state recorded
static size_t s_cursor;                    // replay position
static Pad   s_tap; static LONGLONG s_tapUntil;
static DWORD s_packet = 1;
static Pad   s_fed;                        // last state given to the game (packet number changes with it)

// per-second status for the runner
static volatile LONG s_frames, s_creates, s_worstUs;
static volatile LONG s_secFrames, s_secCreates, s_secWorstUs, s_secNo;

typedef DWORD (WINAPI* PFN_GetState)(DWORD, PadState*);
static const int MAX_HOOKS = 4;
static PFN_GetState o_GetState[MAX_HOOKS];
static int s_nHooks;

static DWORD Feed(DWORD user, PadState* st, PFN_GetState orig)
{
    DWORD r = orig(user, st);
    if (user != 0 || !st || s_mode == MODE_OFF) return r;
    LONGLONG now = NowTicks();
    if (s_mode == MODE_RECORD)
    {
        if (r == ERROR_SUCCESS && s_recording && memcmp(&st->pad, &s_last, sizeof(Pad)) != 0)
        {
            AcquireSRWLockExclusive(&s_lock);
            s_rec.push_back({ (DWORD)((now - s_t0) * 1000 / s_freq), st->pad });
            s_last = st->pad;
            ReleaseSRWLockExclusive(&s_lock);
        }
        return r;
    }
    // replay mode: a connected controller always; taps and the recording override the real one
    Pad out = {}; bool over = false;
    if (s_playing)
    {
        DWORD ms = (DWORD)((now - s_t0) * 1000 / s_freq);
        AcquireSRWLockShared(&s_lock);
        while (s_cursor + 1 < s_rec.size() && s_rec[s_cursor + 1].ms <= ms) ++s_cursor;
        if (!s_rec.empty() && s_rec[s_cursor].ms <= ms) out = s_rec[s_cursor].pad;
        bool end = s_rec.empty() || (s_cursor + 1 >= s_rec.size() && ms > s_rec.back().ms + 500);
        ReleaseSRWLockShared(&s_lock);
        over = true;
        if (end && InterlockedExchange(&s_playing, 0))
        {
            InterlockedExchange(&s_done, 1);
            out = Pad{};
            ILOG("INPUT: replay finished (%.1f s)", ms / 1000.0);
        }
    }
    else if (now < s_tapUntil) { out = s_tap; over = true; }
    if (!over)
    {
        if (r == ERROR_SUCCESS) return r;       // the real controller, untouched
        out = Pad{};                            // none connected: a neutral one
    }
    if (memcmp(&out, &s_fed, sizeof(Pad)) != 0) { s_fed = out; ++s_packet; }
    st->packet = s_packet; st->pad = out;
    return ERROR_SUCCESS;
}
template <int I> static DWORD WINAPI h_GetState(DWORD user, PadState* st) { return Feed(user, st, o_GetState[I]); }
static void* const DETOURS[MAX_HOOKS] = { (void*)h_GetState<0>, (void*)h_GetState<1>, (void*)h_GetState<2>, (void*)h_GetState<3> };

static WORD ButtonBit(const char* n)
{
    static const struct { const char* n; WORD b; } T[] = {
        { "UP", 0x0001 }, { "DOWN", 0x0002 }, { "LEFT", 0x0004 }, { "RIGHT", 0x0008 }, { "START", 0x0010 }, { "BACK", 0x0020 },
        { "LS", 0x0040 }, { "RS", 0x0080 }, { "LB", 0x0100 }, { "RB", 0x0200 }, { "A", 0x1000 }, { "B", 0x2000 }, { "X", 0x4000 }, { "Y", 0x8000 } };
    for (auto& t : T) if (_stricmp(t.n, n) == 0) return t.b;
    return 0;
}

static void SaveRecording()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_recPath, "w") || !f) { ILOG("INPUT: can't write %s", s_recPath); return; }
    AcquireSRWLockShared(&s_lock);
    fprintf(f, "# Glidepath input recording: ms buttons LT RT LX LY RX RY (controller 0)\n");
    for (auto& s : s_rec)
        fprintf(f, "%lu %u %u %u %d %d %d %d\n", s.ms, s.pad.buttons, s.pad.lt, s.pad.rt, s.pad.lx, s.pad.ly, s.pad.rx, s.pad.ry);
    size_t n = s_rec.size(); DWORD ms = n ? s_rec.back().ms : 0;
    ReleaseSRWLockShared(&s_lock);
    fclose(f);
    ILOG("INPUT: recording saved - %zu changes over %.1f s (%s)", n, ms / 1000.0, strrchr(s_recPath, '\\') + 1);
}
static bool LoadRecording()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_recPath, "r") || !f) return false;
    std::vector<Sample> v; char line[256];
    while (fgets(line, sizeof(line), f))
    {
        unsigned long ms; unsigned b, lt, rt; int lx, ly, rx, ry;
        if (line[0] == '#' || sscanf_s(line, "%lu %u %u %u %d %d %d %d", &ms, &b, &lt, &rt, &lx, &ly, &rx, &ry) != 8) continue;
        v.push_back({ (DWORD)ms, { (WORD)b, (BYTE)lt, (BYTE)rt, (SHORT)lx, (SHORT)ly, (SHORT)rx, (SHORT)ry } });
    }
    fclose(f);
    AcquireSRWLockExclusive(&s_lock);
    s_rec.swap(v);
    ReleaseSRWLockExclusive(&s_lock);
    return true;
}

static void Command(const char* cmd)
{
    char verb[32] = "", arg[32] = "";
    sscanf_s(cmd, "%31s %31s", verb, (unsigned)sizeof(verb), arg, (unsigned)sizeof(arg));
    if (_stricmp(verb, "tap") == 0)
    {
        WORD b = ButtonBit(arg);
        if (!b) { ILOG("INPUT: unknown button '%s'", arg); return; }
        s_tap = Pad{}; s_tap.buttons = b;
        s_tapUntil = NowTicks() + s_freq * 150 / 1000;
        ILOG("INPUT: tap %s", arg);
    }
    else if (_stricmp(verb, "play") == 0)
    {
        SegmentPath(atoi(arg) > 0 ? atoi(arg) : 1);
        if (!LoadRecording()) { ILOG("INPUT: no recording to play (%s)", s_recPath); return; }
        s_cursor = 0; s_t0 = NowTicks();
        InterlockedExchange(&s_done, 0); InterlockedExchange(&s_playing, 1);
        ILOG("INPUT: replay of recording %s started - %zu changes, %.1f s", arg[0] ? arg : "1", s_rec.size(), s_rec.empty() ? 0.0 : s_rec.back().ms / 1000.0);
    }
    else if (_stricmp(verb, "stop") == 0)
    {
        if (InterlockedExchange(&s_playing, 0)) ILOG("INPUT: replay stopped");
    }
}

static DWORD WINAPI InputThread(LPVOID)
{
    long lastSeq = -1; bool keyDown = false; LONGLONG lastStatus = NowTicks(); int tick = 0;
    for (;;)
    {
        Sleep(30);
        if (s_mode == MODE_RECORD)
        {
            bool down = (GetAsyncKeyState(s_recordKey) & 0x8000) != 0;
            if (down && !keyDown)
            {
                if (!s_recording)
                {
                    AcquireSRWLockExclusive(&s_lock);
                    s_rec.clear(); s_last = Pad{}; s_last.buttons = 0xFFFF;   // the first state is always written
                    ReleaseSRWLockExclusive(&s_lock);
                    SegmentPath(++s_segment);
                    s_t0 = NowTicks();
                    InterlockedExchange(&s_recording, 1);
                    Beep(1200, 120);
                    ILOG("INPUT: recording %d started", s_segment);
                }
                else
                {
                    InterlockedExchange(&s_recording, 0);
                    Beep(600, 200);
                    SaveRecording();
                }
            }
            keyDown = down;
        }
        if (s_mode == MODE_REPLAY && (++tick % 3) == 0)
        {
            FILE* f = NULL;
            if (fopen_s(&f, s_ctlPath, "r") == 0 && f)
            {
                char line[128] = "";
                if (fgets(line, sizeof(line), f))
                {
                    char* end = NULL; long seq = strtol(line, &end, 10);
                    if (end != line && seq != lastSeq) { lastSeq = seq; Command(end); }
                }
                fclose(f);
            }
        }
        LONGLONG now = NowTicks();
        if (now - lastStatus >= s_freq)
        {
            lastStatus = now;
            LONG fr = InterlockedExchange(&s_frames, 0), cr = InterlockedExchange(&s_creates, 0), wu = InterlockedExchange(&s_worstUs, 0);
            LONG no = InterlockedIncrement(&s_secNo);
            char tmp[MAX_PATH]; _snprintf_s(tmp, sizeof(tmp), _TRUNCATE, "%s.tmp", s_statusPath);
            FILE* f = NULL;
            if (fopen_s(&f, tmp, "w") == 0 && f)
            {
                fprintf(f, "sec=%ld frames=%ld worst_ms=%.1f creates=%ld replay=%s recording=%ld\n", no, fr, wu / 1000.0, cr,
                        s_playing ? "playing" : s_done ? "done" : "idle", s_recording);
                fclose(f);
                MoveFileExA(tmp, s_statusPath, MOVEFILE_REPLACE_EXISTING);
            }
        }
    }
}

// ----------------------------------------------------------------------------
// Interface (glidepath.cpp)
// ----------------------------------------------------------------------------
void InputSetLog(PFN_Log fn) { s_log = fn; }

void InputOnFrame(double frameMs, long creates)
{
    if (s_mode == MODE_OFF) return;
    InterlockedIncrement(&s_frames);
    InterlockedAdd(&s_creates, creates);
    LONG us = (LONG)(frameMs * 1000);
    for (LONG m = s_worstUs; us > m; m = s_worstUs)
        if (InterlockedCompareExchange(&s_worstUs, us, m) == m) break;
}

void InputInit(const char* ini, const char* dir)
{
    char mode[32] = "", key[16] = "";
    GetPrivateProfileStringA("Input", "Mode", "off", mode, sizeof(mode), ini);
    GetPrivateProfileStringA("Input", "RecordKey", "F10", key, sizeof(key), ini);
    s_mode = _stricmp(mode, "record") == 0 ? MODE_RECORD : _stricmp(mode, "replay") == 0 ? MODE_REPLAY : MODE_OFF;
    if (s_mode == MODE_OFF) return;
    if ((key[0] == 'F' || key[0] == 'f') && atoi(key + 1) >= 1 && atoi(key + 1) <= 12) s_recordKey = VK_F1 + atoi(key + 1) - 1;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    strncpy_s(s_dir, sizeof(s_dir), dir, _TRUNCATE);
    SegmentPath(1);
    _snprintf_s(s_ctlPath, sizeof(s_ctlPath), _TRUNCATE, "%sglidepath_input.ctl", dir);
    _snprintf_s(s_statusPath, sizeof(s_statusPath), _TRUNCATE, "%sglidepath_status.txt", dir);
    DeleteFileA(s_statusPath);
    if (s_mode == MODE_REPLAY) DeleteFileA(s_ctlPath);
    // every XInput the game may read through; 1_3 is loaded here if the game hasn't yet
    static const char* const DLLS[] = { "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll", "xinput1_2.dll" };
    char got[128] = "";
    for (int i = 0; i < 4 && s_nHooks < MAX_HOOKS; ++i)
    {
        HMODULE m = i == 0 ? LoadLibraryA(DLLS[i]) : GetModuleHandleA(DLLS[i]);
        void* t = m ? (void*)GetProcAddress(m, "XInputGetState") : NULL;
        if (!t) continue;
        if (GpHookCode(t, DETOURS[s_nHooks], (void**)&o_GetState[s_nHooks]))
        {
            ++s_nHooks;
            strcat_s(got, sizeof(got), got[0] ? ", " : ""); strcat_s(got, sizeof(got), DLLS[i]);
        }
    }
    ILOG("INPUT: %s mode - controller reads hooked in %s%s", s_mode == MODE_RECORD ? "record" : "replay", got[0] ? got : "NOTHING",
         s_mode == MODE_RECORD ? " | press the record key (F10 by default) to start and stop" : " | commands from glidepath_input.ctl");
    HANDLE t = CreateThread(NULL, 0, InputThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
