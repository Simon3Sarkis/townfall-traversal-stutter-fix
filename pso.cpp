// ============================================================================
//  pso.cpp - Glidepath's shader pipeline recorder and preloader
// ----------------------------------------------------------------------------
//  Unreal Engine 5 compiles a burst of graphics pipelines (PSOs) whenever new
//  materials load - a race start, a new track section, a cutscene: 400-650 at
//  once in STAR WARS Galactic Racer. Even with the driver's shader cache warm
//  each one costs a few ms, and the burst holds up the frame (logs:
//  2026-11-30, up to 580 ms cold, 388 ms warm).
//
//  RECORD: every pipeline the game creates through CreatePipelineState (the
//  call UE5 uses for nearly all of them) is written to glidepath_pipelines.bin
//  beside the DLL: its settings, its root signature, and each shader once.
//  PRELOAD: at the next launch, as soon as the game's D3D12 device exists,
//  every recorded pipeline is built on background threads at low priority -
//  the ones first seen after startup (scene changes) first.
//  HOLD: every pipeline built (preloaded or the game's own) is kept alive, and
//  when the game asks for one that already exists it gets that one back at
//  once instead of a new compile. SCSKiller does the same ("held") and this
//  game is fine with it.
//
//  The file holds the game's own compiled shaders, so it stays on the
//  player's PC: it is built by playing, never shipped.
//
//  File: "GPPSO001" + u64 size of the game's exe (a different exe starts a
//  new file), then records: u8 kind, u32 length, payload.
//    'S' shader:          16-byte digest, bytecode
//    'R' root signature:  u64 hash, serialized blob
//    'P' pipeline:        u32 seconds after the device appeared, key
//  A key is the pipeline's stream description with every pointer replaced by
//  what it points to: shaders by digest, the root signature by hash, input
//  layouts and view instancing written out. Two requests with the same key
//  are the same pipeline.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <d3d12.h>
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <deque>
#include <emmintrin.h>
#include <intrin.h>
#include <math.h>
#include <d3dcommon.h>
#pragma comment(lib, "dxguid.lib")   // WKPDID_D3DDebugObjectName(W), for the stand-ins

typedef HRESULT (STDMETHODCALLTYPE* PFN_CPS)(ID3D12Device*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CRS)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
typedef void (*PFN_Log)(const char*, ...);

static PFN_Log s_log = NULL;
#define PLOG(...) do { if (s_log) s_log(__VA_ARGS__); } while (0)

// Private data on each root signature: the hash of the blob it was made from.
static const GUID GUID_GpRootSigHash = { 0x7c1f4e2a, 0x6b1d, 0x4c0e, { 0x9a, 0x51, 0x3f, 0x22, 0x8d, 0x41, 0x0b, 0x77 } };

static const char FILE_MAGIC[8] = { 'G', 'P', 'P', 'S', 'O', '0', '0', '1' };

// ----------------------------------------------------------------------------
// Settings ([Shaders] in glidepath.ini) and state
// ----------------------------------------------------------------------------
struct PsoCfg { int record = 1, preload = 1, hold = 1, threads = 0, maxHeld = 60000, after = 200; };
static PsoCfg s_cfg;

struct Blob { const BYTE* p; UINT32 n; };
static bool AheadShaderBytes(const std::string& digest, Blob& out);   // GLIDEPATH 0.5: code copied from the game's memory
static bool AheadRsBytes(UINT64 h, Blob& out);
static void AheadStatus();
static void AheadServed(const std::string& key);
struct ScoutHit;
static void AheadGuess(const ScoutHit& h, const std::string& dg);

static SRWLOCK s_lock = SRWLOCK_INIT;                        // everything below
static std::unordered_map<std::string, ID3D12PipelineState*> s_held;
static std::unordered_set<std::string> s_knownPso;           // keys in the file
static std::unordered_set<std::string> s_knownShader;        // digests in the file
static std::unordered_set<UINT64>      s_knownRs;            // root signature hashes in the file
static std::unordered_map<std::string, Blob> s_shaderBytes;  // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, Blob>      s_rsBytes;      // for the preload (into s_fileBuf)
static std::unordered_map<UINT64, ID3D12RootSignature*> s_rsMade;   // preload's root signatures
static std::vector<std::pair<UINT32, const std::string*>> s_work;   // (seconds, key) to preload
static std::vector<BYTE> s_fileBuf;

static SRWLOCK      s_wlock = SRWLOCK_INIT;                  // the records waiting to be written
static std::string  s_pending;

static char      s_path[MAX_PATH];
static UINT64    s_exeSize;
static UINT64    s_otherExe;        // 0.4.1: the file was recorded by another exe; moved aside only once this one makes a device
static int       s_testIgnoreExe;   // [Shaders] TestIgnoreExe: testing only - preload another exe's file
static HANDLE    s_loaded;            // set when the file has been read
static LONGLONG  s_t0;                // when the device appeared (QPC)
static LONGLONG  s_freq;
static ID3D12Device* s_dev;
static PFN_CPS   s_oCPS;
static PFN_CRS   s_oCRS;

static volatile LONG s_asked, s_served, s_compiled, s_recorded, s_notRecordable;
static volatile LONG s_preTotal, s_preDone, s_preMade, s_preHad, s_preFailed;
static volatile LONG s_preRunning, s_preStarted, s_preStop, s_failRun;
static LONGLONG s_t0Pre;   // when the preload started (QPC)
// GLIDEPATH 0.4: stand-in pipelines ([Shaders] Async; see below)
static int  s_async = 0, s_asyncThreads = 4, s_asyncMaxQueue = 256, s_asyncCompute = 0;
static PFN_CPS s_aOrig;   // the game's CreatePipelineState (unhooked)
static volatile LONG s_aMade, s_aShared, s_aReady, s_aFailed, s_aWaits, s_aNoRoom, s_aBusy, s_aQueued; static volatile LONG s_aPrivate;   // 0.4.1: private data calls passed to the real pipeline
static volatile LONG64 s_aDrawsSkipped, s_aLatTotalUs, s_aDispatchSkipped;
static volatile LONG s_aComputeMade;
// GLIDEPATH 0.4: the indirect guard ([Shaders] AsyncComputeGuard). A skipped compute pass may
// be the one that writes a later indirect draw's arguments; reading what is left in that
// buffer hung the GPU in Khazan (2026-11-30). While a compute stand-in compiles, and for
// a moment after it is ready (its first real run), every ExecuteIndirect is held back.
static int s_asyncGuard = 1;
static int s_asyncWithMod = 0;   // [Shaders] AsyncWithD3D12Mod (0.4.1)
static volatile LONG s_aComputePending;
static volatile LONG64 s_aGuardUntil;   // QPC
static volatile LONG64 s_aIndirectHeld;
static const int GUARD_AFTER_MS = 250;
static volatile LONG s_aLatMaxUs;


// The preload and build-ahead wait until the game has created its own command
// queues (PsoGameQueueReady) plus a brief settle: starting at D3D12CreateDevice
// (before the game finished adapter probing / queue creation / driver init)
// froze Galactic Racer and Lies of P (second launch) with E_OUTOFMEMORY.
static const LONG PRELOAD_AFTER_GAME_PSOS = 20;    // default for [Shaders] PreloadAfter (testing: lower)
static const DWORD PRELOAD_EXTRA_WAIT_MS  = 500;
static const LONG PRELOAD_MAX_FAILS_IN_A_ROW = 5;
static const LONG AHEAD_MAX_FAILS_IN_A_ROW   = 10;
static volatile LONG   s_gameReady = 0;            // 1 once the game creates its own queue (or asks for a PSO)
static volatile LONG64 s_gameReadyAt = 0;          // QPC when s_gameReady flipped to 1
static volatile LONG   s_aheadStop = 0;            // 1 if the driver fails build-ahead (OOM / device lost)
static volatile LONG   s_aheadFailRun = 0;
static volatile LONG   s_guessActive = 0;          // workers currently building speculative compute guesses
static volatile LONG   s_aheadCold = 0;            // 1 when build-ahead detects cold driver shader compiles (>=3 ms)
static volatile LONG   s_aheadActive = 0;          // build-ahead workers currently inside BuildFromKey
static volatile LONG   s_preCold = 0;              // 1 when preload detects cold driver shader compiles (>=3 ms)
static volatile LONG   s_preActive = 0;            // preload workers currently inside BuildFromKey

// ----------------------------------------------------------------------------
// Hashing and byte helpers
// ----------------------------------------------------------------------------
static UINT64 Fnv(const void* p, size_t n, UINT64 h = 1469598103934665603ull)
{
    const BYTE* b = (const BYTE*)p;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

static void Digest(const void* code, size_t n, char out[16])
{
    const BYTE* b = (const BYTE*)code;
    static const BYTE zero[16] = {};
    if (n >= 20 && memcmp(b, "DXBC", 4) == 0 && memcmp(b + 4, zero, 16) != 0) { memcpy(out, b + 4, 16); return; }
    UINT64 a = Fnv(b, n), c = Fnv(b, n, 0x84222325cbf29ce4ull ^ n);
    memcpy(out, &a, 8); memcpy(out + 8, &c, 8);
}

static void Put32(std::string& s, UINT32 v) { s.append((const char*)&v, 4); }
static void Put64(std::string& s, UINT64 v) { s.append((const char*)&v, 8); }

static void Record(char kind, const std::string& payload)
{
    std::string r;
    r.push_back(kind);
    Put32(r, (UINT32)payload.size());
    r += payload;
    AcquireSRWLockExclusive(&s_wlock);
    s_pending += r;
    ReleaseSRWLockExclusive(&s_wlock);
}

// ----------------------------------------------------------------------------
// Stream subobjects: each is laid out like d3dx12's
//   struct alignas(void*) { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; Inner inner; }
// ----------------------------------------------------------------------------
template <class T> struct alignas(void*) Sub { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T inner; };

enum Kind { K_RAW, K_ROOTSIG, K_SHADER, K_INPUT, K_SO, K_CACHED, K_VIEWINST };
struct SubInfo { size_t off, size, innerSize; Kind kind; };
#define SI(T, k) SubInfo{ offsetof(Sub<T>, inner), sizeof(Sub<T>), sizeof(T), k }

static bool Info(UINT type, SubInfo& si)
{
    switch (type)
    {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:        si = SI(ID3D12RootSignature*, K_ROOTSIG); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:                    si = SI(D3D12_SHADER_BYTECODE, K_SHADER); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:         si = SI(D3D12_STREAM_OUTPUT_DESC, K_SO); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:                 si = SI(D3D12_BLEND_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:           si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:            si = SI(D3D12_RASTERIZER_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:         si = SI(D3D12_DEPTH_STENCIL_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:          si = SI(D3D12_INPUT_LAYOUT_DESC, K_INPUT); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:    si = SI(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:    si = SI(D3D12_PRIMITIVE_TOPOLOGY_TYPE, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: si = SI(D3D12_RT_FORMAT_ARRAY, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:  si = SI(DXGI_FORMAT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:           si = SI(DXGI_SAMPLE_DESC, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:             si = SI(UINT, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:            si = SI(D3D12_CACHED_PIPELINE_STATE, K_CACHED); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:                 si = SI(D3D12_PIPELINE_STATE_FLAGS, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:        si = SI(D3D12_DEPTH_STENCIL_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:       si = SI(D3D12_VIEW_INSTANCING_DESC, K_VIEWINST); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:        si = SI(D3D12_DEPTH_STENCIL_DESC2, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:           si = SI(D3D12_RASTERIZER_DESC1, K_RAW); return true;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:           si = SI(D3D12_RASTERIZER_DESC2, K_RAW); return true;
    }
    return false;
}

struct ShaderRef { std::string digest; const void* p; UINT32 n; };

// The key of a stream description; false if it can't be recorded (it is then
// left entirely to the driver, as without Glidepath).
static bool MakeKey(const D3D12_PIPELINE_STATE_STREAM_DESC* d, std::string& key, std::vector<ShaderRef>* shaders)
{
    if (!d || !d->pPipelineStateSubobjectStream || !d->SizeInBytes) return false;
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    key.clear();
    while (p < end)
    {
        if (end - p < (ptrdiff_t)sizeof(UINT)) return false;
        UINT type = *(const UINT*)p;
        SubInfo si;
        if (!Info(type, si) || (size_t)(end - p) < si.off + si.innerSize) return false;
        const BYTE* in = p + si.off;
        p += si.size;
        std::string pay;
        switch (si.kind)
        {
        case K_RAW: pay.assign((const char*)in, si.innerSize); break;
        case K_ROOTSIG:
        {
            ID3D12RootSignature* rs = *(ID3D12RootSignature* const*)in;
            UINT64 h = 0;
            if (rs)
            {
                UINT sz = sizeof(h);
                if (FAILED(rs->GetPrivateData(GUID_GpRootSigHash, &sz, &h)) || sz != sizeof(h)) return false;
            }
            Put64(pay, h);
            break;
        }
        case K_SHADER:
        {
            const D3D12_SHADER_BYTECODE* sb = (const D3D12_SHADER_BYTECODE*)in;
            char dg[16] = {};
            UINT32 n = (sb->pShaderBytecode && sb->BytecodeLength) ? (UINT32)sb->BytecodeLength : 0;
            if (n)
            {
                Digest(sb->pShaderBytecode, n, dg);
                if (shaders) shaders->push_back({ std::string(dg, 16), sb->pShaderBytecode, n });
            }
            pay.append(dg, 16);
            Put32(pay, n);
            break;
        }
        case K_INPUT:
        {
            const D3D12_INPUT_LAYOUT_DESC* il = (const D3D12_INPUT_LAYOUT_DESC*)in;
            UINT n = il->pInputElementDescs ? il->NumElements : 0;
            Put32(pay, n);
            for (UINT i = 0; i < n; ++i)
            {
                const D3D12_INPUT_ELEMENT_DESC& e = il->pInputElementDescs[i];
                size_t ln = e.SemanticName ? strlen(e.SemanticName) : 0;
                Put32(pay, (UINT32)ln);
                pay.append(e.SemanticName ? e.SemanticName : "", ln);
                Put32(pay, e.SemanticIndex); Put32(pay, e.Format); Put32(pay, e.InputSlot);
                Put32(pay, e.AlignedByteOffset); Put32(pay, e.InputSlotClass); Put32(pay, e.InstanceDataStepRate);
            }
            break;
        }
        case K_SO:
        {
            const D3D12_STREAM_OUTPUT_DESC* so = (const D3D12_STREAM_OUTPUT_DESC*)in;
            if (so->NumEntries || so->NumStrides) return false;   // UE doesn't use stream output
            Put32(pay, so->RasterizedStream);
            break;
        }
        case K_CACHED: continue;   // a driver blob from this machine: not part of the pipeline
        case K_VIEWINST:
        {
            const D3D12_VIEW_INSTANCING_DESC* vi = (const D3D12_VIEW_INSTANCING_DESC*)in;
            UINT n = vi->pViewInstanceLocations ? vi->ViewInstanceCount : 0;
            Put32(pay, vi->ViewInstanceCount); Put32(pay, vi->Flags); Put32(pay, n);
            if (n) pay.append((const char*)vi->pViewInstanceLocations, n * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            break;
        }
        }
        Put32(key, type);
        Put32(key, (UINT32)pay.size());
        key += pay;
    }
    return !key.empty();
}

// ----------------------------------------------------------------------------
// Rebuilding a stream description from a key (the preload)
// ----------------------------------------------------------------------------
static ID3D12RootSignature* RootSigFor(UINT64 h)
{
    std::vector<BYTE> rsCopy;
    AcquireSRWLockShared(&s_lock);
    auto it = s_rsMade.find(h);
    ID3D12RootSignature* rs = it != s_rsMade.end() ? it->second : NULL;
    if (!rs)
    {
        auto bt = s_rsBytes.find(h);
        if (bt != s_rsBytes.end() && bt->second.p && bt->second.n)
            rsCopy.assign(bt->second.p, bt->second.p + bt->second.n);
    }
    ReleaseSRWLockShared(&s_lock);
    if (rs) return rs;
    Blob b = rsCopy.empty() ? Blob{ NULL, 0 } : Blob{ rsCopy.data(), (UINT32)rsCopy.size() };
    if (!b.p) AheadRsBytes(h, b);
    if (!b.p) return NULL;
    // our own call goes through the hooked CreateRootSignature too, so the
    // object gets its hash; the runtime returns the game's object for a
    // blob it has already seen
    ID3D12RootSignature* made = NULL;
    if (FAILED(s_dev->CreateRootSignature(0, b.p, b.n, IID_PPV_ARGS(&made))) || !made) return NULL;
    AcquireSRWLockExclusive(&s_lock);
    auto ins = s_rsMade.emplace(h, made);
    ReleaseSRWLockExclusive(&s_lock);
    if (!ins.second) { made->Release(); return ins.first->second; }
    return made;
}

static HRESULT BuildFromKey(const std::string& key, ID3D12PipelineState** out, const char** why)
{
    // pass 1: the stream's size
    size_t total = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        SubInfo si;
        if (!Info(type, si)) { *why = "unknown subobject"; return E_INVALIDARG; }
        total += si.size;
        q += 8 + len;
    }
    std::vector<UINT64> stream((total + 7) / 8 + 1);
    BYTE* w = (BYTE*)stream.data();
    std::vector<std::vector<D3D12_INPUT_ELEMENT_DESC>> layouts;
    std::vector<std::string> names;
    std::vector<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> views;
    std::vector<std::vector<BYTE>> shaderCopies;   // owns copies taken from s_fileBuf so PreloadWorker can free s_fileBuf safely
    names.reserve(64);
    shaderCopies.reserve(8);
    size_t off = 0;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        const char* pay = &key[q + 8];
        q += 8 + len;
        SubInfo si; Info(type, si);
        BYTE* sub = w + off;
        *(UINT*)sub = type;
        BYTE* in = sub + si.off;
        off += si.size;
        switch (si.kind)
        {
        case K_RAW: memcpy(in, pay, std::min<size_t>(len, si.innerSize)); break;
        case K_ROOTSIG:
        {
            UINT64 h = *(const UINT64*)pay;
            ID3D12RootSignature* rs = h ? RootSigFor(h) : NULL;
            if (h && !rs) { *why = "root signature"; return E_FAIL; }
            *(ID3D12RootSignature**)in = rs;
            break;
        }
        case K_SHADER:
        {
            UINT32 n = *(const UINT32*)(pay + 16);
            D3D12_SHADER_BYTECODE sb = {};
            if (n)
            {
                std::string dg(pay, 16);
                Blob b = { NULL, 0 };
                // Prefer AheadShaderBytes (immutable lifetime) if present, otherwise copy from
                // s_fileBuf under s_lock so freeing s_fileBuf after preload can never UAF here.
                if (!AheadShaderBytes(dg, b))
                {
                    AcquireSRWLockShared(&s_lock);
                    auto it = s_shaderBytes.find(dg);
                    if (it != s_shaderBytes.end() && it->second.p && it->second.n == n)
                    {
                        shaderCopies.emplace_back(it->second.p, it->second.p + n);
                        b = { shaderCopies.back().data(), n };
                    }
                    ReleaseSRWLockShared(&s_lock);
                }
                if (!b.p || b.n != n) { *why = "shader"; return E_FAIL; }
                sb.pShaderBytecode = b.p; sb.BytecodeLength = b.n;
            }
            memcpy(in, &sb, sizeof(sb));
            break;
        }
        case K_INPUT:
        {
            const char* r = pay;
            UINT32 n = *(const UINT32*)r; r += 4;
            layouts.emplace_back(n);
            auto& els = layouts.back();
            for (UINT32 i = 0; i < n; ++i)
            {
                UINT32 ln = *(const UINT32*)r; r += 4;
                names.emplace_back(r, ln); r += ln;
                const UINT32* f = (const UINT32*)r; r += 24;
                els[i] = { NULL, f[0], (DXGI_FORMAT)f[1], f[2], f[3], (D3D12_INPUT_CLASSIFICATION)f[4], f[5] };
            }
            // names may have moved while growing: point at them once all are in
            size_t first = names.size() - n;
            for (UINT32 i = 0; i < n; ++i) els[i].SemanticName = names[first + i].c_str();
            D3D12_INPUT_LAYOUT_DESC il = { n ? els.data() : NULL, n };
            memcpy(in, &il, sizeof(il));
            break;
        }
        case K_SO:
        {
            D3D12_STREAM_OUTPUT_DESC so = {};
            so.RasterizedStream = *(const UINT32*)pay;
            memcpy(in, &so, sizeof(so));
            break;
        }
        case K_CACHED: break;
        case K_VIEWINST:
        {
            const UINT32* f = (const UINT32*)pay;
            views.emplace_back(f[2]);
            if (f[2]) memcpy(views.back().data(), pay + 12, f[2] * sizeof(D3D12_VIEW_INSTANCE_LOCATION));
            D3D12_VIEW_INSTANCING_DESC vi = { f[0], f[2] ? views.back().data() : NULL, (D3D12_VIEW_INSTANCING_FLAGS)f[1] };
            memcpy(in, &vi, sizeof(vi));
            break;
        }
        }
    }
    D3D12_PIPELINE_STATE_STREAM_DESC sd = { total, w };
    *why = "driver";
    return s_oCPS(s_dev, &sd, IID_PPV_ARGS(out));
}

// ----------------------------------------------------------------------------
// Holding
// ----------------------------------------------------------------------------
// Keeps `pso` (with a reference of our own) under `key`; returns the one kept.
static void Hold(const std::string& key, ID3D12PipelineState* pso, bool addRef)
{
    if (!s_cfg.hold) { if (!addRef) pso->Release(); return; }
    AcquireSRWLockExclusive(&s_lock);
    bool room = (int)s_held.size() < s_cfg.maxHeld;
    bool added = room && s_held.emplace(key, pso).second;
    ReleaseSRWLockExclusive(&s_lock);
    if (added) { if (addRef) pso->AddRef(); }
    else if (!addRef) pso->Release();
}

// ----------------------------------------------------------------------------
// The file
// ----------------------------------------------------------------------------
static void LoadFile()
{
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "rb") || !f) { PLOG("SHADERS: no %s yet - this session records", strrchr(s_path, '\\') + 1); return; }
    _fseeki64(f, 0, SEEK_END);
    long long size = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    if (size < 16 || size > (4ll << 30)) { fclose(f); PLOG("SHADERS: %s is unreadable (%lld bytes) - starting a new one", s_path, size); DeleteFileA(s_path); return; }
    s_fileBuf.resize((size_t)size);
    size_t got = fread(s_fileBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_fileBuf.data();
    if (got != (size_t)size || memcmp(b, FILE_MAGIC, 8) != 0)
    {
        PLOG("SHADERS: %s isn't a Glidepath pipeline file - starting a new one", s_path);
        s_fileBuf.clear(); DeleteFileA(s_path); return;
    }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize && !s_testIgnoreExe)
    {
        // GLIDEPATH 0.4.1: not moved aside yet. Other programs in the game's folder load
        // this DLL too - RE4's CrashReport.exe, started when the game crashes - and moving
        // the file from there, while the game was still writing to it, left the game a new
        // file of pipelines without their shaders (every one failed to preload next time).
        // It is moved in PsoDeviceReady, once this exe has shown it is the game.
        s_otherExe = exe;
        s_fileBuf.clear(); return;
    }
    size_t q = 16, good = 16;
    int nS = 0, nR = 0, nP = 0;
    static std::vector<std::string> keys;   // owned here; s_work points into it
    keys.reserve(65536);
    std::vector<std::pair<UINT32, size_t>> work;
    while (q + 5 <= (size_t)size)
    {
        char kind = (char)b[q];
        UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'S' && len >= 16)
        {
            std::string dg((const char*)pay, 16);
            if (s_knownShader.insert(dg).second) s_shaderBytes[dg] = { pay + 16, len - 16 };
            ++nS;
        }
        else if (kind == 'R' && len >= 8)
        {
            UINT64 h = *(const UINT64*)pay;
            if (s_knownRs.insert(h).second) s_rsBytes[h] = { pay + 8, len - 8 };
            ++nR;
        }
        else if (kind == 'P' && len >= 4)
        {
            std::string key((const char*)pay + 4, len - 4);
            if (s_knownPso.insert(key).second) { keys.push_back(std::move(key)); work.push_back({ *(const UINT32*)pay, keys.size() - 1 }); }
            ++nP;
        }
        else break;
        q += 5 + len;
        good = q;
    }
    if (good < (size_t)size)
    {
        // the end of a record cut off (the game closed mid-write): drop it
        HANDLE h = CreateFileA(s_path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER li; li.QuadPart = (LONGLONG)good;
            SetFilePointerEx(h, li, NULL, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
        }
        PLOG("SHADERS: %llu bytes at the end of the file were cut off and dropped", (unsigned long long)(size - good));
    }
    // scene changes first (seen after the first minute), then the rest; within each, in the order seen
    std::stable_sort(work.begin(), work.end(), [](const std::pair<UINT32, size_t>& a, const std::pair<UINT32, size_t>& c) {
        return (a.first >= 60) > (c.first >= 60);
    });
    for (auto& wk : work) s_work.push_back({ wk.first, &keys[wk.second] });
    PLOG("SHADERS: %s - %d pipelines, %zu shaders (%.0f MB), %zu root signatures",
         strrchr(s_path, '\\') + 1, (int)s_work.size(), s_shaderBytes.size(), size / 1048576.0, s_rsBytes.size());
}

static void Flush()
{
    std::string out;
    AcquireSRWLockExclusive(&s_wlock);
    out.swap(s_pending);
    ReleaseSRWLockExclusive(&s_wlock);
    if (out.empty()) return;
    bool fresh = GetFileAttributesA(s_path) == INVALID_FILE_ATTRIBUTES;
    FILE* f = NULL;
    if (fopen_s(&f, s_path, "ab") || !f) { PLOG("SHADERS: can't write %s", s_path); return; }
    if (fresh) { fwrite(FILE_MAGIC, 1, 8, f); fwrite(&s_exeSize, 8, 1, f); }
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
}

static double Secs(LONGLONG t) { return t / (double)s_freq; }

static DWORD WINAPI WriterThread(LPVOID)
{
    LONGLONG lastStat = 0;
    for (;;)
    {
        Sleep(2000);
        Flush();
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (s_t0 && Secs(now.QuadPart - lastStat) >= 30)
        {
            lastStat = now.QuadPart;
            AcquireSRWLockShared(&s_lock);
            size_t held = s_held.size();
            ReleaseSRWLockShared(&s_lock);
            char pre[128] = "";
            if (s_preStarted)
                _snprintf_s(pre, sizeof(pre), _TRUNCATE, " | preload %ld of %ld (%ld built, %ld failed)%s",
                            s_preDone, s_preTotal, s_preMade, s_preFailed, s_preStop ? " STOPPED" : s_preRunning ? "" : " done");
            PLOG("SHADERS: game asked %ld | served at once %ld | compiled by the driver %ld (new to the file %ld, not recordable %ld) | held %zu%s",
                 s_asked, s_served, s_compiled, s_recorded, s_notRecordable, held, pre);
            AheadStatus();
            if (s_async)
                PLOG("SHADERS: stand-ins %ld (+%ld asked again while compiling) | ready %ld, failed %ld | ready after avg %.0f ms, longest %.0f ms | draws skipped %lld | compute %ld, dispatches skipped %lld, indirect held %lld | waited %ld (private data %ld) | no room %ld | made normally (busy) %ld",
                     s_aMade, s_aShared, s_aReady, s_aFailed, s_aReady + s_aFailed ? s_aLatTotalUs / 1000.0 / (s_aReady + s_aFailed) : 0.0,
                     s_aLatMaxUs / 1000.0, s_aDrawsSkipped, s_aComputeMade, s_aDispatchSkipped, s_aIndirectHeld, s_aWaits, s_aPrivate, s_aNoRoom, s_aBusy);
        }
    }
}

// ----------------------------------------------------------------------------
// The preload
// ----------------------------------------------------------------------------
static volatile LONG s_next;

static DWORD WINAPI PreloadWorker(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    SetThreadDescription(GetCurrentThread(), L"Glidepath pipeline preload");
    for (;;)
    {
        if (s_preStop) break;
        // When the driver shader cache is cold (e.g. after a driver update): run full
        // threads during startup/title screen (before gameplay asks for 50+ PSOs), then
        // cap to 2 threads during play so we don't peg the driver compiler lock.
        while (s_preCold && s_asked >= 50 && s_preActive >= 2 && !s_preStop) Sleep(5);
        if (s_preStop) break;
        LONG i = InterlockedIncrement(&s_next) - 1;
        if (i >= (LONG)s_work.size()) break;
        const std::string& key = *s_work[i].second;
        AcquireSRWLockShared(&s_lock);
        bool have = s_held.count(key) != 0;
        ReleaseSRWLockShared(&s_lock);
        if (have) { InterlockedIncrement(&s_preHad); InterlockedIncrement(&s_preDone); continue; }
        ID3D12PipelineState* pso = NULL;
        const char* why = "";
        InterlockedIncrement(&s_preActive);
        LARGE_INTEGER bt0, bt1; QueryPerformanceCounter(&bt0);
        HRESULT hr = BuildFromKey(key, &pso, &why);
        QueryPerformanceCounter(&bt1);
        InterlockedDecrement(&s_preActive);
        double bms = (bt1.QuadPart - bt0.QuadPart) * 1000.0 / s_freq;
        if (bms >= 3.0) InterlockedExchange(&s_preCold, 1);
        else if (bms < 1.0) InterlockedExchange(&s_preCold, 0);
        if (SUCCEEDED(hr) && pso) { Hold(key, pso, false); InterlockedIncrement(&s_preMade); InterlockedExchange(&s_failRun, 0); }
        else
        {
            if (InterlockedIncrement(&s_preFailed) <= 3)
                PLOG("SHADERS: a recorded pipeline couldn't be built (%s, 0x%08lX)", why, (unsigned long)hr);
            // E_INVALIDARG (0x80070057) is a per-pipeline validation error (e.g. stream subobject
            // the driver refuses on rebuild) - skip it without aborting thousands of valid pipelines.
            // Fatal device / OOM errors or repeated non-INVALIDARG errors stop preload.
            if (hr != E_INVALIDARG)
            {
                LONG run = InterlockedIncrement(&s_failRun);
                if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG || run >= PRELOAD_MAX_FAILS_IN_A_ROW)
                {
                    if (InterlockedExchange(&s_preStop, 1) == 0)
                        PLOG("SHADERS: preload STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - the game carries on as without it",
                             s_preMade, (unsigned long)hr, run);
                }
            }
        }
        InterlockedIncrement(&s_preDone);
        if (s_preCold && s_asked >= 50) Sleep(1);
    }
    if (InterlockedDecrement(&s_preRunning) == 0)
    {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm));
        double preSecs = Secs(now.QuadPart - s_t0Pre);
        PLOG("SHADERS: preload %s %.1f s after it started - %ld built, %ld the game had already made, %ld failed%s | game memory %.0f MB",
             s_preStop ? "STOPPED" : "done", preSecs, s_preMade, s_preHad, s_preFailed,
             (!s_preStop && preSecs >= 5.0) ? " (cold driver cache rebuilt)" : "", pm.PrivateUsage / 1048576.0);
        // the recorded shader bytes aren't needed any more
        AcquireSRWLockExclusive(&s_lock);
        s_shaderBytes.clear(); s_rsBytes.clear();
        std::vector<BYTE>().swap(s_fileBuf);
        ReleaseSRWLockExclusive(&s_lock);
    }
    return 0;
}

static DWORD UsableProcessors(DWORD all);

static DWORD WINAPI PreloadStart(LPVOID)
{
    WaitForSingleObject(s_loaded, INFINITE);
    if (!s_cfg.preload || s_work.empty()) return 0;
    // Wait until the game has created its own command queues (so its real device
    // and driver state are set up) and either started asking for pipelines or
    // settled after creating its queues.
    while (!s_gameReady) Sleep(100);
    for (;;)
    {
        if (s_asked >= s_cfg.after) break;
        if (s_gameReadyAt)
        {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            double ms = (now.QuadPart - s_gameReadyAt) * 1000.0 / s_freq;
            if ((s_asked > 0 && ms >= 1500.0) || ms >= 6000.0) break;
        }
        Sleep(100);
    }
    Sleep(PRELOAD_EXTRA_WAIT_MS);
    int n = s_cfg.threads > 0 ? s_cfg.threads : 4;
    s_preTotal = (LONG)s_work.size();
    s_preRunning = n;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    s_preStarted = 1;
    s_t0Pre = now.QuadPart;
    PLOG("SHADERS: the game has made %ld pipelines itself - preloading %ld recorded ones on %d threads (scene-change ones first)",
         s_asked, s_preTotal, n);
    for (int i = 0; i < n; ++i)
    {
        HANDLE t = CreateThread(NULL, 0, PreloadWorker, NULL, 0, NULL);
        if (t) CloseHandle(t); else InterlockedDecrement(&s_preRunning);
    }
    return 0;
}

// ----------------------------------------------------------------------------
// Stand-in pipelines ([Shaders] Async) - GLIDEPATH 0.4
// ----------------------------------------------------------------------------
//  A graphics pipeline the game asks for that isn't held yet is compiled on a
//  background thread, and the game gets a stand-in object back at once
//  instead of waiting 10-500 ms for the driver. The command list calls are
//  hooked: setting a stand-in that is ready sets the real pipeline; setting
//  one still compiling makes that command list skip its draws until another
//  pipeline is set - the object shows up a few frames late the first time
//  instead of the whole frame stalling (what UE5's PSO precaching and DXVK's
//  async patch do). Compute pipelines are never stood in for: skipping a
//  dispatch can break state that lasts (particles, history buffers).
//  Every call that hands a pipeline to D3D12 (Reset, ClearState,
//  CreateCommandList, GetCachedBlob) gets the real one - waiting for it if it
//  must.
extern "C" {
extern const int VT_CreateCommandList, VT_L_Close, VT_L_Reset, VT_L_ClearState, VT_L_DrawInstanced,
    VT_L_DrawIndexedInstanced, VT_L_SetPipelineState, VT_L_ExecuteIndirect, VT_L_DispatchMesh, VT_L_Dispatch;
}
bool GpPatchSlot(void** vt, int idx, void* detour, void** orig);   // glidepath.cpp


struct AsyncPso;
static void* s_proxyVt;   // every stand-in's vtable: how one is told apart from a real pipeline
static SRWLOCK s_aqLock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_aqCv = CONDITION_VARIABLE_INIT;
static std::deque<AsyncPso*> s_aq;
static std::unordered_map<std::string, AsyncPso*> s_aPending;   // under s_lock: stand-ins still compiling

struct AsyncPso final : ID3D12PipelineState
{
    volatile LONG ref = 1;
    volatile LONG state = 0;                     // 0 compiling, 1 ready, 2 failed
    ID3D12PipelineState* volatile real = NULL;
    HANDLE done = CreateEventA(NULL, TRUE, FALSE, NULL);
    std::string key;
    LONGLONG made = 0;
    // the stream, copied with everything it points at (the game's may be gone)
    std::vector<UINT64> stream; size_t size = 0;
    std::deque<std::vector<BYTE>> blobs;
    std::deque<std::vector<D3D12_INPUT_ELEMENT_DESC>> layouts;
    std::deque<std::string> names;
    std::deque<std::vector<D3D12_VIEW_INSTANCE_LOCATION>> views;
    ID3D12RootSignature* rs = NULL;
    bool compute = false;
    // what the game stores on it (kept here: the real one may not exist yet)
    SRWLOCK pdLock = SRWLOCK_INIT;
    struct PD { GUID g; std::vector<BYTE> data; IUnknown* unk; };
    std::vector<PD> pd;

    ~AsyncPso()
    {
        if (real) real->Release();
        if (rs) rs->Release();
        for (auto& e : pd) if (e.unk) e.unk->Release();
        if (done) CloseHandle(done);
    }
    void FreeInputs()
    {
        std::vector<UINT64>().swap(stream);
        blobs.clear(); layouts.clear(); names.clear(); views.clear();
        if (rs) { rs->Release(); rs = NULL; }
    }
    ID3D12PipelineState* Wait()
    {
        if (state == 0) { InterlockedIncrement(&s_aWaits); WaitForSingleObject(done, INFINITE); }
        return real;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (!pp) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
            riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12PipelineState))
        { *pp = static_cast<ID3D12PipelineState*>(this); AddRef(); return S_OK; }
        *pp = NULL; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG r = InterlockedDecrement(&ref);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    // GLIDEPATH 0.4.1: objects attached with SetPrivateDataInterface live on the REAL
    // pipeline. Mods that wrap D3D12 (RE4RS) attach their own objects to pipelines and
    // expect D3D12's own handling of them; kept on a stand-in, replacing one crashed RE4
    // inside D3D12Core (2026-12-01). So that call waits for the real pipeline and passes
    // it on. Names and plain data stay on the stand-in (no wait) and are looked up on the
    // real pipeline first once it exists.
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* size, void* data) override
    {
        if (!size) return E_INVALIDARG;
        if (state == 1 && real)
        {
            UINT keep = *size;
            HRESULT hr = real->GetPrivateData(g, size, data);
            if (hr != DXGI_ERROR_NOT_FOUND) return hr;
            *size = keep;
        }
        AcquireSRWLockShared(&pdLock);
        HRESULT hr = DXGI_ERROR_NOT_FOUND;
        for (auto& e : pd)
        {
            if (e.g != g) continue;
            UINT need = e.unk ? (UINT)sizeof(IUnknown*) : (UINT)e.data.size();
            if (!data) { *size = need; hr = S_OK; break; }
            if (*size < need) { *size = need; hr = DXGI_ERROR_MORE_DATA; break; }
            if (e.unk) { *(IUnknown**)data = e.unk; e.unk->AddRef(); }
            else memcpy(data, e.data.data(), need);
            *size = need; hr = S_OK; break;
        }
        ReleaseSRWLockShared(&pdLock);
        if (hr == DXGI_ERROR_NOT_FOUND) *size = 0;
        return hr;
    }
    HRESULT Put(REFGUID g, UINT size, const void* data, IUnknown* unk)
    {
        if (unk) unk->AddRef();
        IUnknown* old = NULL;
        AcquireSRWLockExclusive(&pdLock);
        size_t i = 0;
        while (i < pd.size() && pd[i].g != g) ++i;
        if (i < pd.size()) { old = pd[i].unk; pd.erase(pd.begin() + i); }
        if (unk || (data && size)) pd.push_back({ g, unk ? std::vector<BYTE>() : std::vector<BYTE>((const BYTE*)data, (const BYTE*)data + size), unk });
        ReleaseSRWLockExclusive(&pdLock);
        if (old) old->Release();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT size, const void* data) override
    {
        HRESULT hr = Put(g, size, data, NULL);
        if (g == WKPDID_D3DDebugObjectNameW || g == WKPDID_D3DDebugObjectName)
            if (ID3D12PipelineState* r = (state == 1 ? real : NULL)) r->SetPrivateData(g, size, data);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* unk) override
    {
        InterlockedIncrement(&s_aPrivate);
        if (ID3D12PipelineState* r = Wait()) return r->SetPrivateDataInterface(g, unk);
        return Put(g, 0, NULL, const_cast<IUnknown*>(unk));
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override
    {
        if (!name) return E_INVALIDARG;
        Put(WKPDID_D3DDebugObjectNameW, (UINT)((wcslen(name) + 1) * sizeof(wchar_t)), name, NULL);
        if (ID3D12PipelineState* r = (state == 1 ? real : NULL)) r->SetName(name);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** pp) override
    {
        return s_dev ? s_dev->QueryInterface(riid, pp) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetCachedBlob(ID3DBlob** blob) override
    {
        ID3D12PipelineState* r = Wait();
        return r ? r->GetCachedBlob(blob) : E_FAIL;
    }
};

static bool IsProxy(const void* p) { return p && s_proxyVt && *(void* const*)p == s_proxyVt; }
// The real pipeline for anything the game hands to D3D12; NULL while a stand-in compiles (wait = false).
static ID3D12PipelineState* RealOf(ID3D12PipelineState* p, bool wait)
{
    if (!IsProxy(p)) return p;
    AsyncPso* a = static_cast<AsyncPso*>(p);
    return wait ? a->Wait() : (a->state == 1 ? a->real : NULL);
}

// Copies a graphics stream with everything it points at; false = not stood in for (compute, unknown parts).
static bool CopyStream(const D3D12_PIPELINE_STATE_STREAM_DESC* d, AsyncPso* a)
{
    const BYTE* p = (const BYTE*)d->pPipelineStateSubobjectStream;
    const BYTE* end = p + d->SizeInBytes;
    a->size = d->SizeInBytes;
    a->stream.resize((a->size + 7) / 8 + 1);
    BYTE* w = (BYTE*)a->stream.data();
    memcpy(w, p, a->size);
    for (size_t off = 0; off < a->size; )
    {
        UINT type = *(const UINT*)(p + off);
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) { if (!s_asyncCompute) return false; a->compute = true; }   // [Shaders] AsyncCompute
        SubInfo si;
        if (!Info(type, si) || off + si.off + si.innerSize > a->size) return false;
        const BYTE* in = p + off + si.off;
        BYTE* out = w + off + si.off;
        off += si.size;
        switch (si.kind)
        {
        case K_RAW: break;
        case K_ROOTSIG:
            if ((a->rs = *(ID3D12RootSignature* const*)in)) a->rs->AddRef();
            break;
        case K_SHADER:
        {
            D3D12_SHADER_BYTECODE sb = *(const D3D12_SHADER_BYTECODE*)in;
            if (sb.pShaderBytecode && sb.BytecodeLength)
            {
                a->blobs.emplace_back((const BYTE*)sb.pShaderBytecode, (const BYTE*)sb.pShaderBytecode + sb.BytecodeLength);
                sb.pShaderBytecode = a->blobs.back().data();
            }
            else sb = {};
            memcpy(out, &sb, sizeof(sb));
            break;
        }
        case K_INPUT:
        {
            D3D12_INPUT_LAYOUT_DESC il = *(const D3D12_INPUT_LAYOUT_DESC*)in;
            if (il.pInputElementDescs && il.NumElements)
            {
                a->layouts.emplace_back(il.pInputElementDescs, il.pInputElementDescs + il.NumElements);
                for (auto& e : a->layouts.back())
                {
                    a->names.emplace_back(e.SemanticName ? e.SemanticName : "");
                    e.SemanticName = a->names.back().c_str();
                }
                il.pInputElementDescs = a->layouts.back().data();
            }
            else il = {};
            memcpy(out, &il, sizeof(il));
            break;
        }
        case K_SO:
        {
            const D3D12_STREAM_OUTPUT_DESC* so = (const D3D12_STREAM_OUTPUT_DESC*)in;
            if (so->NumEntries || so->NumStrides) return false;
            D3D12_STREAM_OUTPUT_DESC z = {}; z.RasterizedStream = so->RasterizedStream;
            memcpy(out, &z, sizeof(z));
            break;
        }
        case K_CACHED: { D3D12_CACHED_PIPELINE_STATE z = {}; memcpy(out, &z, sizeof(z)); break; }
        case K_VIEWINST:
        {
            D3D12_VIEW_INSTANCING_DESC vi = *(const D3D12_VIEW_INSTANCING_DESC*)in;
            if (vi.pViewInstanceLocations && vi.ViewInstanceCount)
            {
                a->views.emplace_back(vi.pViewInstanceLocations, vi.pViewInstanceLocations + vi.ViewInstanceCount);
                vi.pViewInstanceLocations = a->views.back().data();
            }
            else vi.pViewInstanceLocations = NULL;
            memcpy(out, &vi, sizeof(vi));
            break;
        }
        }
    }
    return true;
}

static DWORD WINAPI AsyncWorker(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"Glidepath pipeline compile");
    // below the game's threads: compiles use idle CPU only. At normal priority, 30 of them
    // starved Townfall's menu and level load on a cold first run (470-580 ms frames, a 4.2 s
    // load-in frame; 2026-11-30)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;)
    {
        AcquireSRWLockExclusive(&s_aqLock);
        while (s_aq.empty()) SleepConditionVariableSRW(&s_aqCv, &s_aqLock, INFINITE, 0);
        AsyncPso* a = s_aq.front(); s_aq.pop_front();
        ReleaseSRWLockExclusive(&s_aqLock);
        struct Dec { ~Dec() { InterlockedDecrement(&s_aQueued); } } dec;   // queued = waiting or compiling

        D3D12_PIPELINE_STATE_STREAM_DESC sd = { a->size, a->stream.data() };
        ID3D12PipelineState* real = NULL;
        HRESULT hr = s_aOrig(s_dev, &sd, IID_PPV_ARGS(&real));
        if (SUCCEEDED(hr) && real)
        {
            // the game's name (if it set one) goes on the real pipeline too
            // GLIDEPATH 0.4.1: read the stand-in's own store, never a->GetPrivateData - that one
            // now waits for the real pipeline, i.e. for this thread (every stand-in stayed
            // "compiling" forever; Hellblade II, 2026-12-01)
            std::vector<BYTE> nm;
            AcquireSRWLockShared(&a->pdLock);
            for (auto& e : a->pd)
                if (e.g == WKPDID_D3DDebugObjectNameW && !e.unk) { nm = e.data; break; }
            ReleaseSRWLockShared(&a->pdLock);
            if (!nm.empty()) real->SetPrivateData(WKPDID_D3DDebugObjectNameW, (UINT)nm.size(), nm.data());
            Hold(a->key, real, true);
            InterlockedExchangePointer((void* volatile*)&a->real, real);
            InterlockedExchange(&a->state, 1);
            if (a->compute)
            {
                LARGE_INTEGER t; QueryPerformanceCounter(&t);
                InterlockedExchange64(&s_aGuardUntil, t.QuadPart + s_freq * GUARD_AFTER_MS / 1000);
                InterlockedDecrement(&s_aComputePending);
            }
            InterlockedIncrement(&s_aReady);
        }
        else
        {
            InterlockedExchange(&a->state, 2);
            if (a->compute) InterlockedDecrement(&s_aComputePending);
            if (InterlockedIncrement(&s_aFailed) <= 3)
                PLOG("SHADERS: a stand-in's pipeline failed to compile (0x%08lX) - what it draws stays hidden", (unsigned long)hr);
        }
        SetEvent(a->done);
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        LONG us = (LONG)((now.QuadPart - a->made) * 1000000 / s_freq);
        InterlockedAdd64(&s_aLatTotalUs, us);
        for (LONG m = s_aLatMaxUs; us > m; m = s_aLatMaxUs)
            if (InterlockedCompareExchange(&s_aLatMaxUs, us, m) == m) break;
        AcquireSRWLockExclusive(&s_lock);
        auto it = s_aPending.find(a->key);
        if (it != s_aPending.end() && it->second == a) s_aPending.erase(it);
        ReleaseSRWLockExclusive(&s_lock);
        a->FreeInputs();
        a->Release();   // the worker's reference
    }
}

// Command lists skipping draws: their pipeline is a stand-in still compiling. Each list
// is recorded by one thread at a time, so only that thread adds or removes its entry.
static const int SKIP_SLOTS = 256;
static void* volatile s_skip[SKIP_SLOTS];
static volatile LONG s_skipN;
static bool SkipHas(const void* l)
{
    for (int i = 0; i < SKIP_SLOTS; ++i) if (s_skip[i] == l) return true;
    return false;
}
static bool SkipSet(void* l)
{
    if (SkipHas(l)) return true;
    for (int i = 0; i < SKIP_SLOTS; ++i)
        if (!s_skip[i] && InterlockedCompareExchangePointer(&s_skip[i], l, NULL) == NULL) { InterlockedIncrement(&s_skipN); return true; }
    InterlockedIncrement(&s_aNoRoom);
    return false;
}
static void SkipClear(const void* l)
{
    if (!s_skipN) return;
    for (int i = 0; i < SKIP_SLOTS; ++i)
        if (s_skip[i] == l) { InterlockedExchangePointer(&s_skip[i], NULL); InterlockedDecrement(&s_skipN); return; }
}
static inline bool Skipping(const void* l) { return s_skipN && SkipHas(l); }

typedef ID3D12GraphicsCommandList CL;
typedef HRESULT (STDMETHODCALLTYPE* PFN_Close)(CL*);
typedef HRESULT (STDMETHODCALLTYPE* PFN_Reset)(CL*, ID3D12CommandAllocator*, ID3D12PipelineState*);
typedef void (STDMETHODCALLTYPE* PFN_ClearState)(CL*, ID3D12PipelineState*);
typedef void (STDMETHODCALLTYPE* PFN_Draw)(CL*, UINT, UINT, UINT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_DrawIdx)(CL*, UINT, UINT, UINT, INT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_SetPSO)(CL*, ID3D12PipelineState*);
typedef void (STDMETHODCALLTYPE* PFN_ExecInd)(CL*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
typedef void (STDMETHODCALLTYPE* PFN_Mesh)(CL*, UINT, UINT, UINT);
typedef void (STDMETHODCALLTYPE* PFN_Dispatch)(CL*, UINT, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE* PFN_CCL)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
// The command list types can each have their own code in D3D12Core (direct, bundle,
// compute): every vtable patched keeps its own originals, found by the list's vtable.
struct ListOrig
{
    void* vt;
    PFN_Close Close; PFN_Reset Reset; PFN_ClearState ClearState; PFN_Draw Draw; PFN_DrawIdx DrawIdx;
    PFN_SetPSO SetPSO; PFN_ExecInd ExecInd; PFN_Mesh Mesh; PFN_Dispatch Dispatch;
};
static ListOrig s_lo[4];
static volatile LONG s_nlo;
static PFN_CCL o_CCL;
static inline const ListOrig& LO(const CL* l)
{
    void* vt = *(void* const*)l;
    for (LONG i = 1; i < s_nlo; ++i) if (s_lo[i].vt == vt) return s_lo[i];
    return s_lo[0];
}

// a stand-in being set: the real pipeline if ready, else skip (or, with no room to skip, wait)
static ID3D12PipelineState* Settle(CL* l, ID3D12PipelineState* p, bool* skip)
{
    *skip = false;
    if (!IsProxy(p)) { SkipClear(l); return p; }
    AsyncPso* a = static_cast<AsyncPso*>(p);
    ID3D12PipelineState* r = RealOf(p, false);
    if (r) { SkipClear(l); return r; }
    if (a->state == 2) { SkipSet(l); *skip = true; return NULL; }   // never compiled: what it draws stays hidden
    if (SkipSet(l)) { *skip = true; return NULL; }
    r = RealOf(p, true);
    SkipClear(l);
    if (!r) { SkipSet(l); *skip = true; }
    return r;
}

static void STDMETHODCALLTYPE h_LSetPSO(CL* l, ID3D12PipelineState* p)
{
    bool skip;
    ID3D12PipelineState* r = Settle(l, p, &skip);
    if (!skip) LO(l).SetPSO(l, r);
}
static HRESULT STDMETHODCALLTYPE h_LReset(CL* l, ID3D12CommandAllocator* al, ID3D12PipelineState* p)
{
    SkipClear(l);
    bool skip;
    ID3D12PipelineState* r = Settle(l, p, &skip);
    if (!skip) return LO(l).Reset(l, al, r);
    HRESULT hr = LO(l).Reset(l, al, NULL);
    if (FAILED(hr)) SkipClear(l);
    return hr;
}
static void STDMETHODCALLTYPE h_LClearState(CL* l, ID3D12PipelineState* p)
{
    bool skip;
    ID3D12PipelineState* r = Settle(l, p, &skip);
    LO(l).ClearState(l, skip ? NULL : r);
}
static HRESULT STDMETHODCALLTYPE h_LClose(CL* l) { SkipClear(l); return LO(l).Close(l); }
static void STDMETHODCALLTYPE h_LDraw(CL* l, UINT a, UINT b, UINT c, UINT d)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    LO(l).Draw(l, a, b, c, d);
}
static void STDMETHODCALLTYPE h_LDrawIdx(CL* l, UINT a, UINT b, UINT c, INT d, UINT e)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    LO(l).DrawIdx(l, a, b, c, d, e);
}
static void STDMETHODCALLTYPE h_LExecInd(CL* l, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    if (s_asyncCompute && s_asyncGuard)
    {
        bool hold = s_aComputePending > 0;
        if (!hold && s_aGuardUntil) { LARGE_INTEGER t; QueryPerformanceCounter(&t); hold = t.QuadPart < s_aGuardUntil; }
        if (hold) { InterlockedIncrement64(&s_aIndirectHeld); return; }
    }
    LO(l).ExecInd(l, s, n, a, ao, c, co);
}
static void STDMETHODCALLTYPE h_LDispatch(CL* l, UINT x, UINT y, UINT z)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDispatchSkipped); return; }
    LO(l).Dispatch(l, x, y, z);
}
static void STDMETHODCALLTYPE h_LMesh(CL* l, UINT x, UINT y, UINT z)
{
    if (Skipping(l)) { InterlockedIncrement64(&s_aDrawsSkipped); return; }
    LO(l).Mesh(l, x, y, z);
}
static HRESULT STDMETHODCALLTYPE h_CCL(ID3D12Device* d, UINT mask, D3D12_COMMAND_LIST_TYPE t, ID3D12CommandAllocator* al,
                                      ID3D12PipelineState* p, REFIID riid, void** pp)
{
    return o_CCL(d, mask, t, al, RealOf(p, true), riid, pp);
}

// Hooks every command list vtable the device hands out (direct, bundle, compute).
static bool AsyncInstall(ID3D12Device* dev)
{
    void* vts[4] = {};
    bool mesh[4] = {};
    int nvt = 0;
    D3D12_COMMAND_LIST_TYPE types[3] = { D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_BUNDLE, D3D12_COMMAND_LIST_TYPE_COMPUTE };
    for (auto t : types)
    {
        ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* l = NULL;
        if (SUCCEEDED(dev->CreateCommandAllocator(t, IID_PPV_ARGS(&al))) &&
            SUCCEEDED(dev->CreateCommandList(0, t, al, NULL, IID_PPV_ARGS(&l))) && l)
        {
            void* vt = *(void**)l;
            bool have = false;
            for (int i = 0; i < nvt; ++i) have |= vts[i] == vt;
            if (!have && nvt < 4)
            {
                ID3D12GraphicsCommandList6* l6 = NULL;
                if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&l6)))) { mesh[nvt] = true; l6->Release(); }
                vts[nvt++] = vt;
            }
            l->Close();
        }
        if (l) l->Release();
        if (al) al->Release();
    }
    if (!nvt) { PLOG("SHADERS: couldn't make a command list - stand-ins stay off"); return false; }
    for (int i = 0; i < nvt; ++i)
    {
        void** vt = (void**)vts[i];
        ListOrig& o = s_lo[i];
        o.vt = vt;
        struct { int idx; void* det; void** orig; } s[] = {
            { VT_L_Close, (void*)h_LClose, (void**)&o.Close }, { VT_L_Reset, (void*)h_LReset, (void**)&o.Reset },
            { VT_L_ClearState, (void*)h_LClearState, (void**)&o.ClearState },
            { VT_L_DrawInstanced, (void*)h_LDraw, (void**)&o.Draw }, { VT_L_DrawIndexedInstanced, (void*)h_LDrawIdx, (void**)&o.DrawIdx },
            { VT_L_SetPipelineState, (void*)h_LSetPSO, (void**)&o.SetPSO }, { VT_L_ExecuteIndirect, (void*)h_LExecInd, (void**)&o.ExecInd },
            { VT_L_DispatchMesh, (void*)h_LMesh, (void**)&o.Mesh },
            { s_asyncCompute ? VT_L_Dispatch : -1, (void*)h_LDispatch, (void**)&o.Dispatch },
        };
        // the originals first, so a detour never runs without its original
        for (auto& x : s) if (x.idx >= 0 && (x.idx != VT_L_DispatchMesh || mesh[i])) *x.orig = vt[x.idx];
        InterlockedExchange(&s_nlo, i + 1);
        for (auto& x : s)
        {
            if (x.idx < 0 || (x.idx == VT_L_DispatchMesh && !mesh[i])) continue;
            void* orig = NULL;
            if (!GpPatchSlot(vt, x.idx, x.det, &orig)) { PLOG("SHADERS: couldn't hook the command lists - stand-ins stay off"); return false; }
        }
    }
    void* dorig = NULL;
    o_CCL = (PFN_CCL)(*(void***)dev)[VT_CreateCommandList];
    if (!GpPatchSlot(*(void***)dev, VT_CreateCommandList, (void*)h_CCL, &dorig)) return false;
    PLOG("SHADERS: stand-in pipelines ON%s - %d command list type%s hooked, %d compile threads",
         s_asyncCompute ? " (compute too)" : "", nvt, nvt == 1 ? "" : "s", s_asyncThreads);
    return true;
}


// ----------------------------------------------------------------------------
// The scout ([Shaders] Scout = 1) - GLIDEPATH 0.4, research
// ----------------------------------------------------------------------------
//  How early is a shader's code in the game's memory, compared with when the
//  game first asks Direct3D for a pipeline that uses it? A background thread
//  scans the game's private memory for shader containers ("DXBC" + checksum)
//  and writes each one's first sighting to glidepath_scout.txt; every first
//  pipeline request is written there too, with its shaders. The lead time
//  between the two says whether pipelines could be built ahead of the game
//  (with Unreal's r.CreateShadersOnLoad = 1 shaders are made when a level
//  loads, not at first use).
//    S <seconds> <digest> <bytes> <type>          a shader seen in memory
//    P <seconds> <c|g> <digest> [<digest> ...]    a pipeline first asked for
static int s_scout = 0;
static FILE* s_scoutFile;
static SRWLOCK s_scoutLock = SRWLOCK_INIT;
static std::unordered_set<std::string> s_scoutSeen;
static LONGLONG s_scoutT0;
static double ScoutSecs() { LARGE_INTEGER n; QueryPerformanceCounter(&n); return (n.QuadPart - s_scoutT0) / (double)s_freq; }
static void Hex(const char* d, char out[33]) { for (int i = 0; i < 16; ++i) sprintf_s(out + i * 2, 3, "%02x", (unsigned char)d[i]); }

struct ScoutHit { BYTE digest[16]; UINT32 size; int type; const BYTE* p; };
static const UINT32 CC_SHEX = 0x58454853, CC_SHDR = 0x52444853, CC_DXIL = 0x4C495844;
// One region, read under SEH (the game may free it mid-scan). POD only in here.
// "DXBC" is looked for 16 positions at a time (SSE2): a 13 GB game was 50 s a pass with
// memchr on one thread, too slow to stay ahead of the game (Khazan, 2026-12-01).
static inline bool ScoutCheck(const BYTE* q, const BYTE* end, ScoutHit* hits, int& got, int maxHits)
{
    if (q + 36 > end) return false;
    UINT32 one = *(const UINT32*)(q + 20), size = *(const UINT32*)(q + 24), chunks = *(const UINT32*)(q + 28);
    static const BYTE zero[16] = {};
    if (!(one == 1 && size >= 64 && size <= (8u << 20) && chunks >= 1 && chunks <= 32 &&
          memcmp(q + 4, zero, 16) != 0 && 32 + chunks * 4 <= size)) return false;
    // type 99: the header is a shader's but the rest can't be checked here - a compressed copy
    // (LZ4 keeps the first bytes as they are), or one running past this run of pages
    int type = 99;
    if (q + size <= end)
        for (UINT32 c = 0; c < chunks; ++c)
        {
            UINT32 off = *(const UINT32*)(q + 32 + c * 4);
            if (off + 12 > size) break;
            UINT32 cc = *(const UINT32*)(q + off);
            if (cc == CC_SHEX || cc == CC_SHDR || cc == CC_DXIL) { UINT32 t = *(const UINT32*)(q + off + 8) >> 16; if (t <= 16) type = (int)t; break; }
        }
    if (got >= maxHits) return false;
    memcpy(hits[got].digest, q + 4, 16); hits[got].size = size; hits[got].type = type; hits[got].p = q; ++got;
    return true;
}
static int ScoutRegion(const BYTE* p, SIZE_T n, ScoutHit* hits, int maxHits)
{
    int got = 0;
    __try
    {
        const BYTE* end = p + n;
        const BYTE* q = p;
        const __m128i cD = _mm_set1_epi8(0x44), cX = _mm_set1_epi8(0x58), cB = _mm_set1_epi8(0x42), cC = _mm_set1_epi8(0x43);
        for (; q + 19 <= end; q += 16)
        {
            __m128i m = _mm_and_si128(
                _mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)q), cD), _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(q + 1)), cX)),
                _mm_and_si128(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(q + 2)), cB), _mm_cmpeq_epi8(_mm_loadu_si128((const __m128i*)(q + 3)), cC)));
            unsigned mask = (unsigned)_mm_movemask_epi8(m);
            while (mask)
            {
                unsigned long i; _BitScanForward(&i, mask); mask &= mask - 1;
                ScoutCheck(q + i, end, hits, got, maxHits);
            }
        }
        for (; q + 4 <= end; ++q)
            if (q[0] == 0x44 && q[1] == 0x58 && q[2] == 0x42 && q[3] == 0x43) ScoutCheck(q, end, hits, got, maxHits);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return got;
}

static std::vector<BYTE> s_recipeBuf;

static DWORD WINAPI ScoutThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Glidepath shader scout");
    if (s_loaded) WaitForSingleObject(s_loaded, INFINITE);   // wait so s_fileBuf's range is settled
    static ScoutHit hits[65536];
    for (int pass = 1;; ++pass)
    {
        LARGE_INTEGER a; QueryPerformanceCounter(&a);
        const BYTE* file0 = NULL; const BYTE* file1 = NULL;
        AcquireSRWLockShared(&s_lock);
        if (!s_fileBuf.empty()) { file0 = s_fileBuf.data(); file1 = file0 + s_fileBuf.size(); }
        ReleaseSRWLockShared(&s_lock);
        const BYTE* rec0 = s_recipeBuf.empty() ? NULL : s_recipeBuf.data();
        const BYTE* rec1 = rec0 ? rec0 + s_recipeBuf.size() : NULL;
        SIZE_T scanned = 0; int fresh = 0;
        MEMORY_BASIC_INFORMATION mbi;
        for (BYTE* p = NULL; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi); p = (BYTE*)mbi.BaseAddress + mbi.RegionSize)
        {
            if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || (mbi.Protect & 0xFF) != PAGE_READWRITE || (mbi.Protect & PAGE_GUARD)) continue;
            const BYTE* r0 = (const BYTE*)mbi.BaseAddress; const BYTE* r1 = r0 + mbi.RegionSize;
            if (file0 && r0 < file1 && r1 > file0) continue;   // skip Glidepath's own glidepath_pipelines.bin
            if (rec0 && r0 < rec1 && r1 > rec0) continue;      // skip Glidepath's own glidepath_recipes.bin
            int n = ScoutRegion(r0, mbi.RegionSize, hits, 65536);
            scanned += mbi.RegionSize;
            if (!n) continue;
            double t = ScoutSecs();
            AcquireSRWLockExclusive(&s_scoutLock);
            for (int i = 0; i < n; ++i)
                if (s_scoutSeen.insert(std::string((const char*)hits[i].digest, 16)).second)
                {
                    char hx[33]; Hex((const char*)hits[i].digest, hx);
                    fprintf(s_scoutFile, "S %.2f %s %u %d\n", t, hx, hits[i].size, hits[i].type);
                    ++fresh;
                }
            ReleaseSRWLockExclusive(&s_scoutLock);
        }
        LARGE_INTEGER b; QueryPerformanceCounter(&b);
        double ms = (b.QuadPart - a.QuadPart) * 1000.0 / s_freq;
        AcquireSRWLockExclusive(&s_scoutLock);
        fprintf(s_scoutFile, "# pass %d at %.1f s: %.0f MB scanned in %.0f ms, %d new shaders (%zu in all)\n", pass, ScoutSecs(), scanned / 1048576.0, ms, fresh, s_scoutSeen.size());
        fflush(s_scoutFile);
        size_t all = s_scoutSeen.size();
        ReleaseSRWLockExclusive(&s_scoutLock);
        if (pass <= 3 || pass % 20 == 0)
            PLOG("SCOUT: pass %d - %.0f MB scanned in %.0f ms, %zu shaders seen in memory so far", pass, scanned / 1048576.0, ms, all);
        Sleep(ms > 1000 ? 1000 : 1500);
    }
}

static void ScoutPipeline(const std::string& key, const std::vector<ShaderRef>& shaders)
{
    if (!s_scoutFile) return;
    bool compute = false;
    for (size_t q = 0; q + 8 <= key.size(); )
    {
        UINT type = *(const UINT*)&key[q]; UINT32 len = *(const UINT32*)&key[q + 4];
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS && len >= 20 && *(const UINT32*)&key[q + 8 + 16]) compute = true;
        q += 8 + len;
    }
    double t = ScoutSecs();
    AcquireSRWLockExclusive(&s_scoutLock);
    fprintf(s_scoutFile, "P %.2f %c", t, compute ? 'c' : 'g');
    for (auto& s : shaders) { char hx[33]; Hex(s.digest.data(), hx); fprintf(s_scoutFile, " %s", hx); }
    fputc('\n', s_scoutFile);
    ReleaseSRWLockExclusive(&s_scoutLock);
}

static void ScoutInit(const char* ini, const char* dir)
{
    s_scout = GetPrivateProfileIntA("Shaders", "Scout", 0, ini) ? 1 : 0;
    if (!s_scout) return;
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_scout.txt", dir);
    if (fopen_s(&s_scoutFile, path, "w") || !s_scoutFile) { s_scout = 0; return; }
    LARGE_INTEGER n; QueryPerformanceCounter(&n); s_scoutT0 = n.QuadPart;
    fprintf(s_scoutFile, "# Glidepath shader scout: S <s> <digest> <bytes> <type 0 pixel 1 vertex 2 geometry 3 hull 4 domain 5 compute> | P <s> <c|g> <digests>\n");
    PLOG("SCOUT: on - shader code seen in memory and first pipeline requests go to glidepath_scout.txt");
    HANDLE t = CreateThread(NULL, 0, ScoutThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

// ----------------------------------------------------------------------------
// Building ahead of the game ([Shaders] Ahead = 1) - GLIDEPATH 0.5
// ----------------------------------------------------------------------------
//  The cold-boot fix. Direct3D 12 only shows a shader's code when the game
//  asks for a whole pipeline, which is why a first playthrough hitches - but
//  the engine has the code in memory well before that (the scout, Khazan
//  2026-12-01: every pipeline's shaders were there 2 s to minutes ahead).
//  glidepath_recipes.bin lists pipelines without any shader code: each one's
//  settings, the hashes of its shaders, its root signature (a recording with
//  the shaders taken out - tools/make_recipes.py - so it can ship with a
//  release). The game's memory is scanned for the shaders the recipes still
//  need; each one found is copied, and a recipe whose shaders are all there is
//  built on background threads and held. When the game asks, it is ready -
//  compute pipelines too, with nothing skipped. The scan stops once every
//  shader the recipes name has been found.
struct Recipe { std::string key; LONG missing; UINT32 seconds; bool compute; bool guess; };
static int s_ahead = 0, s_aheadThreads = 0, s_aheadScanThreads = 8;
static std::vector<Recipe> s_recipes;
static std::unordered_map<std::string, std::vector<int>> s_aheadWants;      // digest -> recipes waiting for it (s_aheadLock)
static std::unordered_map<std::string, UINT32> s_aheadSize;                 // digest -> the size the recipe names
static std::unordered_map<std::string, std::vector<BYTE>> s_aheadShader;    // digest -> the code, copied from the game's memory
static std::unordered_map<UINT64, Blob> s_aheadRs;                          // root signatures (into s_recipeBuf)
static SRWLOCK s_aheadLock = SRWLOCK_INIT;
static SRWLOCK s_abLock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_abCv = CONDITION_VARIABLE_INIT;
static std::deque<int> s_abQueue;                                           // recipes ready to build
static std::vector<int> s_guessQueue;                                       // guessed compute pipelines: taken newest first, after the recipes
static volatile LONG s_aheadFound, s_aheadBuilt, s_aheadHad, s_aheadFailed, s_aheadReady, s_aheadScanning, s_aheadPasses, s_aheadBad;
static std::unordered_map<std::string, UINT32> s_aheadCrc;                  // digest -> CRC-32 of the whole shader ('H' records)
static LONGLONG s_aheadT0;
static volatile LONG s_aheadLate, s_aheadUnpacked;
static int s_aheadDump; static char s_aheadDumpPath[MAX_PATH];
// Compute pipelines nobody recorded ([Shaders] AheadCompute). In Khazan every compute
// pipeline is { node mask 1, root signature, shader }, and the root signature follows from
// the number of constant buffers the shader declares - 181 of 181 recorded ones, 9 root
// signatures for 0 to 8 buffers (tools/compute_layouts.py, 2026-12-01). The recipe file
// carries that table ('L' records). Every verified compute shader found in memory that no
// recipe names gets its pipeline built ahead the same way; a wrong guess is a pipeline
// the game never asks for.
static int s_aheadCompute = 1;
static UINT64 s_layoutRs[65]; static bool s_layoutHave[65];
static std::unordered_set<std::string> s_guessSeen;      // digests looked at already (s_aheadLock)
static std::unordered_set<std::string> s_guessKeys;      // pipeline keys built by guess (s_aheadLock)
static volatile LONG s_guessShaders, s_guessBuilt, s_guessHad, s_guessFailed, s_guessUsed, s_guessNoLayout, s_guessUnpacked;
static const size_t GUESS_MAX = 30000;
static double AheadSecs() { LARGE_INTEGER n; QueryPerformanceCounter(&n); return (n.QuadPart - s_aheadT0) / (double)s_freq; }
static UINT32 Crc32(const BYTE* p, size_t n)
{
    static UINT32 table[256]; static volatile LONG made;
    if (!made)
    {
        for (UINT32 i = 0; i < 256; ++i) { UINT32 c = i; for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; table[i] = c; }
        InterlockedExchange(&made, 1);
    }
    UINT32 c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
static volatile LONG64 s_aheadScannedMB;

static bool AheadShaderBytes(const std::string& digest, Blob& out)
{
    AcquireSRWLockShared(&s_aheadLock);
    auto it = s_aheadShader.find(digest);
    bool ok = it != s_aheadShader.end();
    if (ok) out = { it->second.data(), (UINT32)it->second.size() };   // never erased or resized once in
    ReleaseSRWLockShared(&s_aheadLock);
    return ok;
}
static bool AheadRsBytes(UINT64 h, Blob& out)
{
    auto it = s_aheadRs.find(h);   // filled once at load, read-only after
    if (it == s_aheadRs.end()) return false;
    out = it->second; return true;
}

// An LZ4 block decoded into exactly dstSize bytes, reading at most maxIn; false if it isn't one.
// Under SEH: the source is the game's memory. Unreal 4 keeps a shader's code LZ4-compressed
// from when its level loads until the shader is first used - for the compute shaders it
// makes at the last moment, that compressed copy is the only one in memory ahead of time
// (Khazan, 2026-12-01: found by their headers, which LZ4 leaves as they are, but not usable).
static bool Lz4Decode(const BYTE* s, size_t maxIn, BYTE* dst, size_t dstSize)
{
    __try
    {
        const BYTE* se = s + maxIn; BYTE* d = dst; BYTE* de = dst + dstSize;
        for (;;)
        {
            if (s >= se) return false;
            unsigned token = *s++;
            size_t lit = token >> 4;
            if (lit == 15) { unsigned b; do { if (s >= se) return false; b = *s++; lit += b; } while (b == 255); }
            if (lit > (size_t)(de - d) || lit > (size_t)(se - s)) return false;
            memcpy(d, s, lit); d += lit; s += lit;
            if (d == de) return true;                       // the last sequence is literals only
            if (se - s < 2) return false;
            size_t off = s[0] | ((size_t)s[1] << 8); s += 2;
            if (!off || off > (size_t)(d - dst)) return false;
            size_t len = token & 15;
            if (len == 15) { unsigned b; do { if (s >= se) return false; b = *s++; len += b; } while (b == 255); }
            len += 4;
            if (len > (size_t)(de - d)) return false;
            const BYTE* m = d - off;
            for (size_t i = 0; i < len; ++i) d[i] = m[i];   // may overlap
            d += len;
            if (d == de) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The same decoder for Unreal's compressed shader code as it really is (Khazan dump,
// 2026-12-01): the block holds the engine's own header for the shader (its resource table:
// 24 zero bytes when empty, compressed to "1F 00 01 00 04") and then the shader, whose first
// bytes are the literal run found by the scan. Decoding starts at `start`, some bytes before
// that run; `litRun` is where the run's bytes are. *lead = how many bytes come out before
// the shader; true once lead + size bytes are out. The shader's later matches reach back
// into the engine's header, so a wrong start gives wrong bytes - the caller checks the CRC.
static bool Lz4Extract(const BYTE* start, const BYTE* litRun, size_t maxIn, BYTE* work, size_t workCap, size_t size, size_t* lead)
{
    __try
    {
        const BYTE* s = start; const BYTE* se = start + maxIn; BYTE* d = work;
        bool found = false; size_t need = workCap;
        for (;;)
        {
            if (s >= se) return false;
            unsigned token = *s++;
            size_t lit = token >> 4;
            if (lit == 15) { unsigned b; do { if (s >= se) return false; b = *s++; lit += b; } while (b == 255); }
            if (!found)
            {
                if (s <= litRun && litRun < s + lit)         // this literal run holds the shader's header
                { found = true; *lead = (size_t)(d - work) + (size_t)(litRun - s); need = *lead + size; if (need > workCap) return false; }
                else if (s > litRun) return false;           // this start doesn't put a literal run there
            }
            if (lit > (size_t)(se - s)) return false;
            size_t room = need - (size_t)(d - work);
            if (lit >= room) { if (!found) return false; memcpy(d, s, room); return true; }
            memcpy(d, s, lit); d += lit; s += lit;
            if (se - s < 2) return false;
            size_t off = s[0] | ((size_t)s[1] << 8); s += 2;
            if (!off || off > (size_t)(d - work)) return false;
            size_t len = token & 15;
            if (len == 15) { unsigned b; do { if (s >= se) return false; b = *s++; len += b; } while (b == 255); }
            len += 4;
            room = need - (size_t)(d - work);
            bool last = len >= room;
            if (last) { if (!found) return false; len = room; }
            const BYTE* m = d - off;
            for (size_t i = 0; i < len; ++i) d[i] = m[i];
            d += len;
            if (last) return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// The DXBC container's own checksum: a modified MD5 over everything after the first 20
// bytes, stored at offset 4 (checked against 600 of Khazan's shaders, tools/dxbc_checksum.py).
// It lets a shader found in memory be verified when no recipe names it.
static void Md5Block(UINT32 st[4], const BYTE* blk)
{
    static const BYTE S[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                                4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
    static UINT32 K[64]; static volatile LONG made;
    if (!made)
    {
        for (int i = 0; i < 64; ++i) { double v = sin((double)(i + 1)); if (v < 0) v = -v; K[i] = (UINT32)(UINT64)(v * 4294967296.0); }
        InterlockedExchange(&made, 1);
    }
    UINT32 m[16]; memcpy(m, blk, 64);
    UINT32 a = st[0], b = st[1], c = st[2], d = st[3];
    for (int i = 0; i < 64; ++i)
    {
        UINT32 f; int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        f = f + a + K[i] + m[g];
        a = d; d = c; c = b;
        b = b + ((f << S[i]) | (f >> (32 - S[i])));
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
}
static bool DxbcChecksumOk(const BYTE* code, size_t size)
{
    if (size < 32 || memcmp(code, "DXBC", 4) != 0) return false;
    const BYTE* data = code + 20; size_t n = size - 20;
    UINT32 bits = (UINT32)(n * 8), bits2 = (bits >> 2) | 1;
    UINT32 st[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };
    size_t full = n - (n & 63);
    for (size_t i = 0; i < full; i += 64) Md5Block(st, data + i);
    size_t last = n - full; BYTE blk[64] = {};
    if (last >= 56)
    {
        memcpy(blk, data + full, last); blk[last] = 0x80;
        Md5Block(st, blk);
        memset(blk, 0, 64); memcpy(blk, &bits, 4); memcpy(blk + 60, &bits2, 4);
        Md5Block(st, blk);
    }
    else
    {
        memcpy(blk, &bits, 4); memcpy(blk + 4, data + full, last); blk[4 + last] = 0x80; memcpy(blk + 60, &bits2, 4);
        Md5Block(st, blk);
    }
    return memcmp(st, code + 4, 16) == 0;
}
// From a verified shader's code: its stage (5 = compute) and how many constant buffers it
// declares (highest register + 1). Unreal strips the reflection data, so the declarations
// at the start of the code are read. -1 if the code can't be followed.
static int ShaderStageAndCbs(const BYTE* code, size_t size, int* cbs)
{
    UINT32 chunks = *(const UINT32*)(code + 28);
    for (UINT32 c = 0; c < chunks && 32 + c * 4 + 4 <= size; ++c)
    {
        UINT32 off = *(const UINT32*)(code + 32 + c * 4);
        if (off + 16 > size) return -1;
        UINT32 cc = *(const UINT32*)(code + off);
        if (cc != CC_SHEX && cc != CC_SHDR) continue;
        const UINT32* t = (const UINT32*)(code + off + 8);
        UINT32 n = t[1];
        if ((size_t)off + 8 + (size_t)n * 4 > size || n < 2) return -1;
        int stage = (int)(t[0] >> 16), top = 0;
        for (UINT32 i = 2; i < n; )
        {
            UINT32 op = t[i] & 0x7FF, len = op == 0x35 ? (i + 1 < n ? t[i + 1] : 0) : (t[i] >> 24) & 0x7F;
            if (!len || i + len > n) break;
            if (op == 0x59)                                   // dcl_constantbuffer
            {
                UINT32 j = i + 1;
                if (t[i] & 0x80000000u) { while (j < n && (t[j] & 0x80000000u)) ++j; ++j; }
                if (j < n && (t[j] & 0x80000000u)) { ++j; while (j < n && (t[j] & 0x80000000u)) ++j; ++j; } else ++j;
                if (j < n && (int)t[j] + 1 > top && t[j] < 64) top = (int)t[j] + 1;
            }
            i += len;
        }
        *cbs = top;
        return stage;
    }
    // DXIL (shader model 6): the stage from the DXIL part's program header (same layout as
    // SHEX's version token), the constant buffers from the PSV0 part's resource table
    // (Stellar Blade, 2026-12-02: cb count -> root signature holds for all 13,709 compute
    // pipelines, as in the DXBC games).
    int stage = -1, top = -1;
    for (UINT32 c = 0; c < chunks && 32 + c * 4 + 4 <= size; ++c)
    {
        UINT32 off = *(const UINT32*)(code + 32 + c * 4);
        if ((size_t)off + 12 > size) return -1;
        UINT32 cc = *(const UINT32*)(code + off), len = *(const UINT32*)(code + off + 4);
        if ((size_t)off + 8 + len > size) return -1;
        const BYTE* d = code + off + 8;
        if (cc == CC_DXIL && len >= 4) stage = (int)(*(const UINT32*)d >> 16);
        else if (cc == 0x30565350 && len >= 8)                 // 'PSV0'
        {
            UINT32 rs = *(const UINT32*)d;
            size_t p = 4 + (size_t)rs;
            if (p + 4 > len) return -1;
            UINT32 count = *(const UINT32*)(d + p); p += 4;
            top = 0;
            if (count)
            {
                if (p + 4 > len) return -1;
                UINT32 es = *(const UINT32*)(d + p); p += 4;
                if (es < 16 || p + (size_t)count * es > len) return -1;
                for (UINT32 i = 0; i < count; ++i)
                {
                    const UINT32* e = (const UINT32*)(d + p + (size_t)i * es);   // type, space, lower, upper
                    if (e[0] != 2) continue;                                       // CBV
                    UINT32 hi = e[3] == 0xFFFFFFFFu ? e[2] : e[3];
                    if (hi < 64 && (int)hi + 1 > top) top = (int)hi + 1;
                }
            }
        }
    }
    if (stage < 0 || top < 0) return -1;
    *cbs = top;
    return stage;
}

static SRWLOCK s_triedLock = SRWLOCK_INIT;
static std::unordered_set<UINT64> s_tried;   // (address ^ digest) already tried and failed: not again every pass

// The processors this process may run on - fewer than the machine's when [Advanced] CacheCores
// keeps the game on one die. Thread counts come from this: 30 compile threads plus 30 build
// threads on 16 processors held up Stellar Blade's startup for 60 s (2026-12-02).
static DWORD UsableProcessors(DWORD all)
{
    DWORD_PTR proc = 0, sys = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) || !proc) return all;
    DWORD n = 0; for (DWORD_PTR m = proc; m; m &= m - 1) ++n;
    return n < all ? n : all;
}

static bool SafeCopy(BYTE* dst, const BYTE* src, size_t n)
{
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// A shader in memory that no recipe names. Its code is taken (as it is, or unpacked from the
// engine's compressed copy) and verified by its own checksum; if it is a compute shader with
// a known layout, its pipeline is queued to be built.
static void AheadGuess(const ScoutHit& h, const std::string& dg)
{
    std::vector<BYTE> copy(h.size);
    bool ok = h.type == 5 && SafeCopy(copy.data(), h.p, h.size) && memcmp(copy.data() + 4, h.digest, 16) == 0 &&
              DxbcChecksumOk(copy.data(), copy.size());
    bool unpacked = false;
    // Compressed copies too - and not only the ones the scan couldn't type (99): a compute shader's code
    // chunk sits so near the start that LZ4 often leaves its tag in place, and the copy reads as type 5.
    // Limiting this to 99 left a level's compute shaders unfound until the game unpacked them itself
    // (Khazan, 2026-12-01: 32 late, stalls up to 830 ms).
    if (!ok)
    {
        UINT64 id = (UINT64)(UINT_PTR)h.p ^ *(const UINT64*)h.digest;
        AcquireSRWLockShared(&s_triedLock);
        bool tried = s_tried.count(id) != 0;
        ReleaseSRWLockShared(&s_triedLock);
        if (tried) return;
        std::vector<BYTE> work(4096 + h.size);
        for (int n = 0; n < 2 + 399 && !ok; ++n)     // the same starts as for a shader a recipe needs
        {
            int back = n == 0 ? 7 : n == 1 ? 17 : n;
            if (n >= 2 && (back == 7 || back == 17)) continue;
            size_t lead = 0;
            if (Lz4Extract(h.p - back, h.p, (size_t)h.size + (h.size >> 6) + back + 64, work.data(), work.size(), h.size, &lead) &&
                memcmp(work.data() + lead + 4, h.digest, 16) == 0 && DxbcChecksumOk(work.data() + lead, h.size))
            {
                memcpy(copy.data(), work.data() + lead, h.size);
                ok = true; unpacked = true;
            }
        }
        if (!ok)
        {
            AcquireSRWLockExclusive(&s_triedLock);
            if (s_tried.size() > 2000000) s_tried.clear();
            s_tried.insert(id);
            ReleaseSRWLockExclusive(&s_triedLock);
            return;
        }
    }
    if (!ok) return;                                  // a plain copy still being written: looked at again next pass
    int cbs = 0;
    int stage = ShaderStageAndCbs(copy.data(), copy.size(), &cbs);
    int idx = -1;
    AcquireSRWLockExclusive(&s_aheadLock);
    bool first = s_guessSeen.insert(dg).second;
    if (first && stage == 5)
    {
        InterlockedIncrement(&s_guessShaders);
        if (unpacked) InterlockedIncrement(&s_guessUnpacked);
        if (AheadSecs() > 35 && s_guessShaders < 2600) PLOG("AHEAD: unrecorded compute shader found at %.1f s (%s copy, %u bytes)", AheadSecs(), unpacked ? "compressed" : "plain", h.size);
        if (cbs < 0 || cbs > 64 || !s_layoutHave[cbs]) InterlockedIncrement(&s_guessNoLayout);
        else if (s_recipes.size() < s_recipes.capacity() && !s_aheadShader.count(dg))
        {
            // the key, as MakeKey writes it: each part is type, payload length, payload
            Recipe r; r.missing = 0; r.seconds = 0; r.compute = true; r.guess = true;
            UINT32 one = 1;
            Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK); Put32(r.key, 4); r.key.append((const char*)&one, 4);
            Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE); Put32(r.key, 8); Put64(r.key, s_layoutRs[cbs]);
            Put32(r.key, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS); Put32(r.key, 20); r.key.append(dg); Put32(r.key, h.size);
            s_guessKeys.insert(r.key);
            s_aheadShader.emplace(dg, std::move(copy));
            idx = (int)s_recipes.size();
            s_recipes.push_back(std::move(r));        // capacity was reserved: nothing moves
        }
    }
    ReleaseSRWLockExclusive(&s_aheadLock);
    if (idx < 0) return;
    AcquireSRWLockExclusive(&s_abLock);
    s_guessQueue.push_back(idx);
    ReleaseSRWLockExclusive(&s_abLock);
    WakeConditionVariable(&s_abCv);
}

// A shader found in memory: if a recipe still needs it, copy it and see which recipes are complete.
static void AheadFound(const ScoutHit& h)
{
    std::string dg((const char*)h.digest, 16);
    AcquireSRWLockShared(&s_aheadLock);
    auto sz = s_aheadSize.find(dg);
    bool need = sz != s_aheadSize.end() && sz->second == h.size && !s_aheadShader.count(dg);
    bool unknown = sz == s_aheadSize.end() && s_aheadCompute && (h.type == 5 || h.type == 99) && !s_guessSeen.count(dg);
    ReleaseSRWLockShared(&s_aheadLock);
    if (unknown) { AheadGuess(h, dg); return; }
    if (!need) return;
    std::vector<BYTE> copy(h.size);
    auto crc = s_aheadCrc.find(dg);
    // as it is: the whole shader must be what was recorded (a buffer still being filled has the header first)
    bool ok = h.type != 99 && SafeCopy(copy.data(), h.p, h.size) &&
              memcmp(copy.data(), "DXBC", 4) == 0 && memcmp(copy.data() + 4, h.digest, 16) == 0 &&
              (crc == s_aheadCrc.end() || Crc32(copy.data(), copy.size()) == crc->second);
    if (!ok && crc != s_aheadCrc.end())
    {   // or compressed, the engine's way: see Lz4Extract
        UINT64 id = (UINT64)(UINT_PTR)h.p ^ *(const UINT64*)h.digest;
        AcquireSRWLockShared(&s_triedLock);
        bool tried = s_tried.count(id) != 0;
        ReleaseSRWLockShared(&s_triedLock);
        if (tried) return;
        const size_t LEADMAX = 4096;
        std::vector<BYTE> work(LEADMAX + h.size);
        // Where the block starts isn't known: every start up to 400 bytes before the header is
        // tried, the two usual ones first (7 = an empty resource table, 17 = a one-entry one;
        // Khazan dump: 105 of 119). A wrong start nearly always stops within a few bytes.
        for (int n = 0; n < 2 + 399 && !ok; ++n)
        {
            int back = n == 0 ? 7 : n == 1 ? 17 : n;      // n = 2..400 are the starts 2..400 themselves
            if (n >= 2 && (back == 7 || back == 17)) continue;
            size_t lead = 0;
            if (Lz4Extract(h.p - back, h.p, (size_t)h.size + (h.size >> 6) + back + 64, work.data(), work.size(), h.size, &lead) &&
                memcmp(work.data() + lead, "DXBC", 4) == 0 && memcmp(work.data() + lead + 4, h.digest, 16) == 0 &&
                Crc32(work.data() + lead, h.size) == crc->second)
            {
                memcpy(copy.data(), work.data() + lead, h.size);
                ok = true;
            }
        }
        if (ok) InterlockedIncrement(&s_aheadUnpacked);
        else
        {
            AcquireSRWLockExclusive(&s_triedLock);
            if (s_tried.size() > 2000000) s_tried.clear();
            s_tried.insert(id);
            ReleaseSRWLockExclusive(&s_triedLock);
        }
    }
    if (!ok)
    {
        InterlockedIncrement(&s_aheadBad);
        // [Shaders] AheadDump: the first failed copies of each shader still missing, as they are in
        // memory (128 bytes before the header, then up to the shader's size), for tools/badcopies.py
        if (s_aheadDump && AheadSecs() > 20)
        {
            static SRWLOCK dl = SRWLOCK_INIT; static std::unordered_map<std::string, int> per; static int total;
            AcquireSRWLockExclusive(&dl);
            int& n = per[dg];
            if (n < 3 && total < 400)
            {
                ++n; ++total;
                const size_t before = 128;
                std::vector<BYTE> raw(before + h.size);
                size_t got = 0;
                // page by page: the copy may stop at the end of what is readable
                for (size_t off = 0; off < raw.size(); off += 4096)
                {
                    size_t len = raw.size() - off < 4096 ? raw.size() - off : 4096;
                    if (!SafeCopy(raw.data() + off, h.p - before + off, len)) break;
                    got = off + len;
                }
                FILE* f = NULL;
                if (got > before && fopen_s(&f, s_aheadDumpPath, "ab") == 0 && f)
                {
                    UINT64 addr = (UINT64)(UINT_PTR)h.p; UINT32 sz = h.size, g = (UINT32)got; float t = (float)AheadSecs();
                    fwrite("BADC", 1, 4, f); fwrite(h.digest, 1, 16, f); fwrite(&sz, 4, 1, f); fwrite(&g, 4, 1, f);
                    fwrite(&addr, 8, 1, f); fwrite(&t, 4, 1, f); fwrite(raw.data(), 1, got, f);
                    fclose(f);
                }
            }
            ReleaseSRWLockExclusive(&dl);
        }
        return;
    }
    std::vector<int> ready;
    AcquireSRWLockExclusive(&s_aheadLock);
    if (s_aheadShader.emplace(dg, std::move(copy)).second)
    {
        InterlockedIncrement(&s_aheadFound);
        auto w = s_aheadWants.find(dg);
        if (w != s_aheadWants.end())
            for (int r : w->second)
                if (InterlockedDecrement(&s_recipes[r].missing) == 0) ready.push_back(r);
    }
    ReleaseSRWLockExclusive(&s_aheadLock);
    if (ready.empty()) return;
    AcquireSRWLockExclusive(&s_abLock);
    for (int r : ready)
    {   // compute and the pipelines first seen mid-play go to the front: they are the ones that hitch
        if (s_recipes[r].compute || s_recipes[r].seconds >= 60) s_abQueue.push_front(r); else s_abQueue.push_back(r);
    }
    ReleaseSRWLockExclusive(&s_abLock);
    InterlockedAdd(&s_aheadReady, (LONG)ready.size());
    WakeAllConditionVariable(&s_abCv);
}

static DWORD WINAPI AheadBuildWorker(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);   // under the scan: finding shaders comes first
    SetThreadDescription(GetCurrentThread(), L"Glidepath build-ahead");
    for (;;)
    {
        if (s_aheadStop) break;
        AcquireSRWLockExclusive(&s_abLock);
        while (!s_aheadStop && ((s_abQueue.empty() && s_guessQueue.empty()) || !s_dev || !s_oCPS || !s_gameReady))
            SleepConditionVariableSRW(&s_abCv, &s_abLock, 250, 0);
        if (s_aheadStop) { ReleaseSRWLockExclusive(&s_abLock); break; }
        // Brief settle after the game's first real command queue so driver/NVAPI init finishes first
        if (!s_asked && s_gameReadyAt)
        {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            if ((now.QuadPart - s_gameReadyAt) * 1000.0 / s_freq < 500.0)
            {
                ReleaseSRWLockExclusive(&s_abLock);
                Sleep(50);
                continue;
            }
        }
        int r = -1;
        bool takingGuess = false;
        // Speculative guesses are capped to at most 4 concurrent workers so thousands of unrecorded guesses
        // never saturate the CPU or starve gameplay / real recipes.
        if (s_abQueue.empty() || (!s_guessQueue.empty() && s_guessQueue.size() <= 32))
        {
            if (s_guessActive < 4)
            {
                r = s_guessQueue.back(); s_guessQueue.pop_back();
                InterlockedIncrement(&s_guessActive);
                takingGuess = true;
            }
            else if (!s_abQueue.empty())
            {
                r = s_abQueue.front(); s_abQueue.pop_front();
            }
            else
            {
                SleepConditionVariableSRW(&s_abCv, &s_abLock, 100, 0);
                ReleaseSRWLockExclusive(&s_abLock);
                continue;
            }
        }
        else if (!s_abQueue.empty()) { r = s_abQueue.front(); s_abQueue.pop_front(); }
        ReleaseSRWLockExclusive(&s_abLock);
        if (r < 0) continue;
        const std::string& key = s_recipes[r].key;
        AcquireSRWLockShared(&s_lock);
        bool have = s_held.count(key) != 0;
        ReleaseSRWLockShared(&s_lock);
        if (s_recipes[r].guess)
        {
            if (have)
            {
                if (takingGuess) InterlockedDecrement(&s_guessActive);
                if (InterlockedIncrement(&s_guessHad) <= 80)
                    PLOG("AHEAD: too late for a guessed compute pipeline at %.1f s - the game had already made it", AheadSecs());
                continue;
            }
            while (s_aheadCold && s_asked >= 500 && s_aheadActive >= 4 && !s_aheadStop) Sleep(5);
            if (s_aheadStop) { if (takingGuess) InterlockedDecrement(&s_guessActive); break; }
            ID3D12PipelineState* gp = NULL; const char* gw = "";
            InterlockedIncrement(&s_aheadActive);
            LARGE_INTEGER gt0, gt1; QueryPerformanceCounter(&gt0);
            HRESULT ghr = BuildFromKey(key, &gp, &gw);
            QueryPerformanceCounter(&gt1);
            InterlockedDecrement(&s_aheadActive);
            double gms = (gt1.QuadPart - gt0.QuadPart) * 1000.0 / s_freq;
            if (gms >= 3.0) InterlockedExchange(&s_aheadCold, 1);
            else if (gms < 1.0) InterlockedExchange(&s_aheadCold, 0);
            if (takingGuess) InterlockedDecrement(&s_guessActive);
            if (SUCCEEDED(ghr) && gp)
            {
                Hold(key, gp, false);
                InterlockedExchange(&s_aheadFailRun, 0);
                LONG nb = InterlockedIncrement(&s_guessBuilt);
                if (nb % 500 == 0)
                {
                    AcquireSRWLockShared(&s_abLock);
                    size_t left = s_guessQueue.size();
                    ReleaseSRWLockShared(&s_abLock);
                    PLOG("AHEAD: %ld guessed compute pipelines built at %.0f s, %zu waiting", nb, AheadSecs(), left);
                }
            }
            else
            {
                if (InterlockedIncrement(&s_guessFailed) <= 3)
                    PLOG("AHEAD: a guessed compute pipeline couldn't be built (%s, 0x%08lX)", gw, (unsigned long)ghr);
                if (ghr != E_INVALIDARG)
                {
                    LONG run = InterlockedIncrement(&s_aheadFailRun);
                    if (ghr == E_OUTOFMEMORY || ghr == DXGI_ERROR_DEVICE_REMOVED || ghr == DXGI_ERROR_DEVICE_RESET ||
                        ghr == DXGI_ERROR_DEVICE_HUNG || run >= AHEAD_MAX_FAILS_IN_A_ROW)
                    {
                        if (InterlockedExchange(&s_aheadStop, 1) == 0)
                        {
                            PLOG("AHEAD: build-ahead STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - leaving the driver to the game",
                                 s_aheadBuilt, (unsigned long)ghr, run);
                            WakeAllConditionVariable(&s_abCv);
                        }
                    }
                }
            }
            if (s_aheadCold && s_asked >= 500) Sleep(1);
            continue;
        }
        if (takingGuess) InterlockedDecrement(&s_guessActive);
        if (have)
        {
            InterlockedIncrement(&s_aheadHad);
            if (AheadSecs() > 45 && InterlockedIncrement(&s_aheadLate) <= 200)
                PLOG("AHEAD: too late for a %s pipeline at %.1f s - the game had already made it", s_recipes[r].compute ? "compute" : "graphics", AheadSecs());
            continue;
        }
        while (s_aheadCold && s_asked >= 500 && s_aheadActive >= 4 && !s_aheadStop) Sleep(5);
        if (s_aheadStop) break;
        ID3D12PipelineState* pso = NULL; const char* why = "";
        InterlockedIncrement(&s_aheadActive);
        LARGE_INTEGER at0, at1; QueryPerformanceCounter(&at0);
        HRESULT hr = BuildFromKey(key, &pso, &why);
        QueryPerformanceCounter(&at1);
        InterlockedDecrement(&s_aheadActive);
        double ams = (at1.QuadPart - at0.QuadPart) * 1000.0 / s_freq;
        if (ams >= 3.0) InterlockedExchange(&s_aheadCold, 1);
        else if (ams < 1.0) InterlockedExchange(&s_aheadCold, 0);
        if (SUCCEEDED(hr) && pso)
        {
            Hold(key, pso, false);
            InterlockedExchange(&s_aheadFailRun, 0);
            LONG nb = InterlockedIncrement(&s_aheadBuilt);
            if (AheadSecs() > 45 && nb % 1 == 0 && s_aheadLate < 200 && InterlockedIncrement(&s_aheadLate) <= 200)
                PLOG("AHEAD: built a %s pipeline ahead at %.1f s", s_recipes[r].compute ? "compute" : "graphics", AheadSecs());
        }
        else
        {
            if (InterlockedIncrement(&s_aheadFailed) <= 6)
                PLOG("AHEAD: a %s recipe couldn't be built (%s, 0x%08lX) at %.0f s", s_recipes[r].compute ? "compute" : "graphics", why, (unsigned long)hr, AheadSecs());
            if (hr != E_INVALIDARG)
            {
                LONG run = InterlockedIncrement(&s_aheadFailRun);
                if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                    hr == DXGI_ERROR_DEVICE_HUNG || run >= AHEAD_MAX_FAILS_IN_A_ROW)
                {
                    if (InterlockedExchange(&s_aheadStop, 1) == 0)
                    {
                        PLOG("AHEAD: build-ahead STOPPED after %ld built (driver: 0x%08lX, %ld failures in a row) - leaving the driver to the game",
                             s_aheadBuilt, (unsigned long)hr, run);
                        WakeAllConditionVariable(&s_abCv);
                    }
                }
            }
        }
        if (s_aheadCold && s_asked >= 500) Sleep(1);
    }
    return 0;
}

struct ScanChunk { const BYTE* p; SIZE_T n; };
static std::vector<ScanChunk> s_scanChunks;      // runs of pages that are in use
static volatile LONG s_scanNext, s_scanBusy, s_scanGentle;
static volatile LONG64 s_scanRead;
// What to read: the game's working set, taken in ONE call (QueryWorkingSet lists every page
// in use), not asked about page by page. History (Khazan, 2026-12-01): reading every
// committed page grew the game from 5 to 12.8 GB and took 43-60 s a pass; asking Windows
// about each of 3.5 million pages (QueryWorkingSetEx) took 12 s a pass on one thread and
// still 8.4 s on eight - the question itself is serialized inside Windows.
static DWORD WINAPI AheadScanWorker(LPVOID)
{
    ScoutHit* hits = (ScoutHit*)VirtualAlloc(NULL, sizeof(ScoutHit) * 16384, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    SetThreadPriority(GetCurrentThread(), s_scanGentle ? THREAD_PRIORITY_LOWEST : THREAD_PRIORITY_BELOW_NORMAL);
    for (;;)
    {
        LONG i = InterlockedIncrement(&s_scanNext) - 1;
        if (i >= (LONG)s_scanChunks.size() || !hits) break;
        int n = ScoutRegion(s_scanChunks[i].p, s_scanChunks[i].n, hits, 16384);
        InterlockedAdd64(&s_scanRead, (LONG64)s_scanChunks[i].n);
        for (int h = 0; h < n; ++h) AheadFound(hits[h]);
    }
    if (hits) VirtualFree(hits, 0, MEM_RELEASE);
    InterlockedDecrement(&s_scanBusy);
    return 0;
}

static DWORD WINAPI AheadScanThread(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"Glidepath shader scan");
    if (s_loaded) WaitForSingleObject(s_loaded, INFINITE);   // wait so s_fileBuf's address range is settled before scanning
    const SIZE_T CHUNK = 16u << 20, OVERLAP = 2u << 20;   // a shader across a slice's end is caught by the overlap
    LONG lastFound = -1; int idle = 0;
    // After the recipes' shaders are nearly all in (or nothing new has turned up for a few passes),
    // the scan stays quiet so K32QueryWorkingSet doesn't hold Windows' working-set lock for
    // 100-200 ms every ~500 ms during play (Stellar Blade, 2026-12-03: 32 MB normal streaming
    // oscillation repeatedly woke full-blast scanning and caused 242 hitches).
    // While quiet, a cheap GetProcessMemoryInfo poll wakes a single gentle pass only if private
    // memory climbs 256+ MB above its previous high-water mark (genuine new area load).
    LONG lastGuess = -1; LONG64 lastMB = -1; double activeUntil = 0;
    SIZE_T peakPriv = 0;
    SIZE_T cap = 4u << 20;                                 // entries; grows to fit
    ULONG_PTR* buf = NULL;
    std::vector<ULONG_PTR> pages;
    for (;;)
    {
        if (s_aheadStop) break;
        size_t total = s_aheadSize.size();
        static bool complete = false;
        if ((size_t)s_aheadFound >= total && !complete)
        {
            complete = true;
            PLOG("AHEAD: every shader the recipes name has been found (%ld) - %s | %ld pipelines built ahead, %ld the game had first, %ld failed",
                 s_aheadFound, s_aheadCompute ? "the scan goes on, less often, for compute shaders nobody recorded" : "the scan stops",
                 s_aheadBuilt, s_aheadHad, s_aheadFailed);
            if (!s_aheadCompute) break;
        }
        bool mostlyDone = total > 0 && (size_t)s_aheadFound * 100 >= total * 98;
        // Gentle once nearly all recipes' shaders are found or nothing new turned up for a few passes.
        bool quiet = (complete || mostlyDone || idle >= 6) && AheadSecs() > activeUntil;
        if (quiet)
        {
            PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm)))
                if (pm.PrivateUsage > peakPriv) peakPriv = pm.PrivateUsage;
            // Wait 30 s when >=98% found, else 15 s, waking for a gentle pass only on a real 256+ MB new-area jump
            int steps = (complete || mostlyDone) ? 60 : 30;
            for (int w = 0; w < steps && !s_aheadStop; ++w)
            {
                Sleep(500);
                if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm)))
                {
                    if (pm.PrivateUsage > peakPriv + (256u << 20))
                    {
                        peakPriv = pm.PrivateUsage;
                        break;   // run ONE gentle scan for the new area without re-entering full-blast mode
                    }
                }
            }
            if (s_aheadStop) break;
        }
        LARGE_INTEGER a; QueryPerformanceCounter(&a);
        // the working set: [0] = number of entries, then one word a page (page number << 12 | flags)
        for (int tries = 0; tries < 4; ++tries)
        {
            if (!buf) buf = (ULONG_PTR*)VirtualAlloc(NULL, (cap + 1) * sizeof(ULONG_PTR), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!buf) break;
            if (K32QueryWorkingSet(GetCurrentProcess(), buf, (DWORD)((cap + 1) * sizeof(ULONG_PTR)))) break;
            SIZE_T need = buf[0] + (buf[0] >> 2) + 65536;     // too small: [0] says how many there are
            VirtualFree(buf, 0, MEM_RELEASE); buf = NULL;
            if (GetLastError() != ERROR_BAD_LENGTH || need <= cap) { cap = need > cap ? need : cap * 2; }
            else cap = need;
        }
        // Exclude Glidepath's own file buffers (s_fileBuf = glidepath_pipelines.bin, s_recipeBuf) so
        // scanning on a second launch never scrapes our own preloaded shaders or duplicates 150+ MB.
        const BYTE* file0 = NULL; const BYTE* file1 = NULL;
        AcquireSRWLockShared(&s_lock);
        if (!s_fileBuf.empty()) { file0 = s_fileBuf.data(); file1 = file0 + s_fileBuf.size(); }
        ReleaseSRWLockShared(&s_lock);
        const BYTE* rec0 = s_recipeBuf.empty() ? NULL : s_recipeBuf.data();
        const BYTE* rec1 = rec0 ? rec0 + s_recipeBuf.size() : NULL;
        s_scanChunks.clear(); pages.clear();
        SIZE_T inUse = 0;
        if (buf)
        {
            SIZE_T n = buf[0] <= cap ? (SIZE_T)buf[0] : 0;
            inUse = n << 12;
            pages.reserve(n);
            const BYTE* self0 = (const BYTE*)buf; const BYTE* self1 = self0 + (cap + 1) * sizeof(ULONG_PTR);
            for (SIZE_T i = 1; i <= n; ++i)
            {
                ULONG_PTR e = buf[i];
                // private (not shared), read-write: flags are protection (bits 0-4), share count (5-7), shared (bit 8)
                if ((e & 0x100) || (e & 0x1F) != 4) continue;
                const BYTE* va = (const BYTE*)(e & ~(ULONG_PTR)0xFFF);
                if (va >= self0 && va < self1) continue;
                if (file0 && va >= file0 && va < file1) continue;
                if (rec0 && va >= rec0 && va < rec1) continue;
                pages.push_back((ULONG_PTR)va);
            }
            std::sort(pages.begin(), pages.end());
            for (size_t i = 0; i < pages.size(); )
            {
                size_t e = i + 1;
                while (e < pages.size() && pages[e] == pages[e - 1] + 4096) ++e;
                const BYTE* run = (const BYTE*)pages[i]; SIZE_T len = (e - i) << 12;
                for (SIZE_T off = 0; off < len; off += CHUNK)
                    s_scanChunks.push_back({ run + off, (len - off) > CHUNK + OVERLAP ? CHUNK + OVERLAP : (len - off) });
                i = e;
            }
        }
        LARGE_INTEGER q; QueryPerformanceCounter(&q);
        InterlockedExchange(&s_scanNext, 0);
        InterlockedExchange64(&s_scanRead, 0);
        bool gentle = quiet;
        int nThreads = gentle && s_aheadScanThreads > 2 ? 2 : s_aheadScanThreads;
        InterlockedExchange(&s_scanGentle, gentle ? 1 : 0);
        InterlockedExchange(&s_scanBusy, nThreads);
        for (int i = 0; i < nThreads; ++i)
        {
            HANDLE t = CreateThread(NULL, 0, AheadScanWorker, NULL, 0, NULL);
            if (t) CloseHandle(t); else InterlockedDecrement(&s_scanBusy);
        }
        while (s_scanBusy > 0) Sleep(5);
        LARGE_INTEGER b; QueryPerformanceCounter(&b);
        double ms = (b.QuadPart - a.QuadPart) * 1000.0 / s_freq, listMs = (q.QuadPart - a.QuadPart) * 1000.0 / s_freq;
        LONG pass = InterlockedIncrement(&s_aheadPasses);
        InterlockedAdd64(&s_aheadScannedMB, (LONG64)(s_scanRead >> 20));
        if (pass <= 3 || s_aheadFound != lastFound || pass % 40 == 0)
            PLOG("AHEAD: scan %ld at %.1f s - %.0f MB private memory in use (of %.0f MB in use in all) read in %.0f ms (%.0f ms listing it) | shaders found %ld of %zu | recipes ready %ld of %zu, built %ld, the game had first %ld, unpacked %ld, bad copies %ld",
                 pass, AheadSecs(), s_scanRead / 1048576.0, inUse / 1048576.0, ms, listMs, s_aheadFound, total, s_aheadReady, s_recipes.size(), s_aheadBuilt, s_aheadHad, s_aheadUnpacked, s_aheadBad);
        LONG deltaFound = lastFound >= 0 ? (s_aheadFound - lastFound) : 0;
        idle = deltaFound == 0 ? idle + 1 : 0;
        lastFound = s_aheadFound;
        LONG64 mb = (LONG64)(s_scanRead >> 20);
        // Only extend fast scanning when a meaningful batch (>=10 shaders) is still loading in
        if ((s_guessShaders != lastGuess && !mostlyDone) || lastMB < 0 || deltaFound >= 10) activeUntil = AheadSecs() + 3;
        lastGuess = s_guessShaders; lastMB = mb;
        {
            PROCESS_MEMORY_COUNTERS_EX pm = { sizeof(pm) };
            if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof(pm)))
                if (pm.PrivateUsage > peakPriv) peakPriv = pm.PrivateUsage;
        }
        if (!quiet) Sleep(s_asked >= 200 ? 600 : 250);
    }
    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    InterlockedExchange(&s_aheadScanning, 0);
    return 0;
}

static void AheadServed(const std::string& key)
{
    if (!s_ahead || !s_aheadCompute) return;
    AcquireSRWLockShared(&s_aheadLock);
    bool g = s_guessKeys.count(key) != 0;
    ReleaseSRWLockShared(&s_aheadLock);
    if (g) InterlockedIncrement(&s_guessUsed);
}

static void AheadStatus()
{
    if (!s_ahead) return;
    PLOG("AHEAD: shaders found in memory %ld of %zu (%ld unpacked from compressed copies) | recipes ready %ld | built ahead %ld, the game had first %ld, failed %ld | %ld scans (%s)",
         s_aheadFound, s_aheadSize.size(), s_aheadUnpacked, s_aheadReady, s_aheadBuilt, s_aheadHad, s_aheadFailed, s_aheadPasses,
         s_aheadScanning ? "still scanning" : "scan finished");
    if (s_aheadCompute)
        PLOG("AHEAD: unrecorded compute shaders found %ld (%ld unpacked from compressed copies) | pipelines guessed and built %ld, the game had first %ld, failed %ld, no layout known %ld | the game then asked for %ld of them",
             s_guessShaders, s_guessUnpacked, s_guessBuilt, s_guessHad, s_guessFailed, s_guessNoLayout, s_guessUsed);
}

static void AheadInit(const char* ini, const char* dir)
{
    s_ahead = GetPrivateProfileIntA("Shaders", "Ahead", 0, ini) ? 1 : 0;
    if (!s_ahead) return;
    s_aheadThreads = GetPrivateProfileIntA("Shaders", "AheadThreads", 0, ini);
    s_aheadDump = GetPrivateProfileIntA("Shaders", "AheadDump", 0, ini) ? 1 : 0;
    _snprintf_s(s_aheadDumpPath, sizeof(s_aheadDumpPath), _TRUNCATE, "%sglidepath_badcopies.bin", dir);
    if (s_aheadDump) DeleteFileA(s_aheadDumpPath);
    s_aheadScanThreads = GetPrivateProfileIntA("Shaders", "AheadScanThreads", 8, ini);
    if (s_aheadScanThreads < 1 || s_aheadScanThreads > 32) s_aheadScanThreads = 8;
    if (s_aheadThreads <= 0 || s_aheadThreads > 64)
    {
        SYSTEM_INFO si; GetSystemInfo(&si);
        DWORD usable = UsableProcessors(si.dwNumberOfProcessors);
        s_aheadThreads = (int)usable - 2;
        if (s_aheadThreads < 4) s_aheadThreads = 4;
        if (s_aheadThreads > 16) s_aheadThreads = 16;
    }
    char path[MAX_PATH]; _snprintf_s(path, sizeof(path), _TRUNCATE, "%sglidepath_recipes.bin", dir);
    FILE* f = NULL;
    if (fopen_s(&f, path, "rb") || !f) { PLOG("AHEAD: on, but there is no glidepath_recipes.bin - nothing to build ahead"); s_ahead = 0; return; }
    _fseeki64(f, 0, SEEK_END); long long size = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
    if (size < 16 || size > (1ll << 30)) { fclose(f); PLOG("AHEAD: glidepath_recipes.bin is unreadable"); s_ahead = 0; return; }
    s_recipeBuf.resize((size_t)size);
    size_t got = fread(s_recipeBuf.data(), 1, (size_t)size, f);
    fclose(f);
    const BYTE* b = s_recipeBuf.data();
    if (got != (size_t)size || memcmp(b, "GPRCP001", 8) != 0) { PLOG("AHEAD: glidepath_recipes.bin isn't a recipe file"); s_ahead = 0; return; }
    UINT64 exe = *(const UINT64*)(b + 8);
    if (exe != s_exeSize && !s_testIgnoreExe)
    {
        PLOG("AHEAD: the recipes were made for another version of the game (exe %llu bytes, this one %llu) - not used",
             (unsigned long long)exe, (unsigned long long)s_exeSize);
        s_ahead = 0; return;
    }
    int nCompute = 0;
    for (size_t q = 16; q + 5 <= (size_t)size; )
    {
        char kind = (char)b[q]; UINT32 len = *(const UINT32*)(b + q + 1);
        if (q + 5 + len > (size_t)size) break;
        const BYTE* pay = b + q + 5;
        if (kind == 'R' && len >= 8) s_aheadRs[*(const UINT64*)pay] = { pay + 8, len - 8 };
        else if (kind == 'H' && len >= 20) s_aheadCrc[std::string((const char*)pay, 16)] = *(const UINT32*)(pay + 16);
        else if (kind == 'L' && len >= 12 && *(const UINT32*)pay <= 64) { s_layoutRs[*(const UINT32*)pay] = *(const UINT64*)(pay + 4); s_layoutHave[*(const UINT32*)pay] = true; }
        else if (kind == 'P' && len >= 4)
        {
            Recipe r; r.seconds = *(const UINT32*)pay; r.key.assign((const char*)pay + 4, len - 4); r.missing = 0; r.compute = false; r.guess = false;
            int idx = (int)s_recipes.size();
            std::unordered_set<std::string> mine;
            for (size_t k = 0; k + 8 <= r.key.size(); )
            {
                UINT type = *(const UINT*)&r.key[k]; UINT32 ln = *(const UINT32*)&r.key[k + 4];
                SubInfo si;
                if (Info(type, si) && si.kind == K_SHADER && ln >= 20)
                {
                    UINT32 n = *(const UINT32*)&r.key[k + 8 + 16];
                    if (n)
                    {
                        std::string dg(&r.key[k + 8], 16);
                        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) r.compute = true;
                        if (mine.insert(dg).second) { s_aheadWants[dg].push_back(idx); s_aheadSize[dg] = n; ++r.missing; }
                    }
                }
                k += 8 + ln;
            }
            if (r.compute) ++nCompute;
            s_recipes.push_back(std::move(r));
        }
        q += 5 + len;
    }
    if (s_recipes.empty()) { PLOG("AHEAD: glidepath_recipes.bin holds no pipelines"); s_ahead = 0; return; }
    s_aheadCompute = GetPrivateProfileIntA("Shaders", "AheadCompute", 1, ini) ? 1 : 0;
    {
        int layouts = 0; for (bool b : s_layoutHave) layouts += b ? 1 : 0;
        if (!layouts) s_aheadCompute = 0;
        PLOG("AHEAD: compute pipelines nobody recorded: %s (%d layouts in the recipe file)", s_aheadCompute ? "guessed and built too" : "off", layouts);
    }
    s_recipes.reserve(s_recipes.size() + GUESS_MAX);   // guessed ones are added while threads read the list
    PLOG("AHEAD: on - %zu recipes (%d compute), %zu shaders to find in the game's memory, %zu root signatures | %d build threads, %d scan threads",
         s_recipes.size(), nCompute, s_aheadSize.size(), s_aheadRs.size(), s_aheadThreads, s_aheadScanThreads);
    InterlockedExchange(&s_aheadScanning, 1);
    { LARGE_INTEGER n; QueryPerformanceCounter(&n); s_aheadT0 = n.QuadPart; }
    HANDLE t = CreateThread(NULL, 0, AheadScanThread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    for (int i = 0; i < s_aheadThreads; ++i) { t = CreateThread(NULL, 0, AheadBuildWorker, NULL, 0, NULL); if (t) CloseHandle(t); }
}

// ----------------------------------------------------------------------------
// Interface (glidepath.cpp)
// ----------------------------------------------------------------------------
void PsoSetLog(PFN_Log fn) { s_log = fn; }

static DWORD WINAPI LoadThread(LPVOID) { LoadFile(); SetEvent(s_loaded); return 0; }

void PsoInit(const char* ini, const char* dir)
{
    s_cfg.record  = GetPrivateProfileIntA("Shaders", "Record", 1, ini) ? 1 : 0;
    s_cfg.preload = GetPrivateProfileIntA("Shaders", "Preload", 1, ini) ? 1 : 0;
    s_cfg.hold    = GetPrivateProfileIntA("Shaders", "Hold", 1, ini) ? 1 : 0;
    s_cfg.threads = GetPrivateProfileIntA("Shaders", "PreloadThreads", 0, ini);
    s_cfg.maxHeld = GetPrivateProfileIntA("Shaders", "MaxHeld", 60000, ini);
    if (s_cfg.threads < 0 || s_cfg.threads > 64) s_cfg.threads = 0;
    if (s_cfg.maxHeld < 0) s_cfg.maxHeld = 60000;
    s_cfg.after   = GetPrivateProfileIntA("Shaders", "PreloadAfter", PRELOAD_AFTER_GAME_PSOS, ini);
    if (s_cfg.after < 0) s_cfg.after = PRELOAD_AFTER_GAME_PSOS;
    s_testIgnoreExe = GetPrivateProfileIntA("Shaders", "TestIgnoreExe", 0, ini);
    { LARGE_INTEGER fq; QueryPerformanceFrequency(&fq); s_freq = fq.QuadPart; }
    s_async = GetPrivateProfileIntA("Shaders", "Async", 0, ini) ? 1 : 0;
    s_asyncWithMod = GetPrivateProfileIntA("Shaders", "AsyncWithD3D12Mod", 0, ini);
    s_asyncThreads = GetPrivateProfileIntA("Shaders", "AsyncThreads", 0, ini);
    if (s_asyncThreads <= 0 || s_asyncThreads > 64)
    {
        // Fast stand-in compilation on empty/cold caches while leaving 2 threads for the game
        SYSTEM_INFO si; GetSystemInfo(&si);
        DWORD usable = UsableProcessors(si.dwNumberOfProcessors);
        s_asyncThreads = (int)usable - 2;
        if (s_asyncThreads < 4) s_asyncThreads = 4;
        if (s_asyncThreads > 24) s_asyncThreads = 24;
    }
    s_asyncMaxQueue = GetPrivateProfileIntA("Shaders", "AsyncMaxQueue", 256, ini);
    s_asyncCompute = GetPrivateProfileIntA("Shaders", "AsyncCompute", 0, ini) ? 1 : 0;
    s_asyncGuard = GetPrivateProfileIntA("Shaders", "AsyncComputeGuard", 1, ini) ? 1 : 0;
    if (s_asyncMaxQueue < 1) s_asyncMaxQueue = 256;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_freq = f.QuadPart;
    _snprintf_s(s_path, sizeof(s_path), _TRUNCATE, "%sglidepath_pipelines.bin", dir);
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    GetFileAttributesExA(exe, GetFileExInfoStandard, &fa);
    s_exeSize = ((UINT64)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    PLOG("config: [Shaders] Record = %d | Preload = %d | Hold = %d | PreloadThreads = %d (0 = auto) | MaxHeld = %d",
         s_cfg.record, s_cfg.preload, s_cfg.hold, s_cfg.threads, s_cfg.maxHeld);
    // Create s_loaded and start LoadThread BEFORE AheadInit so AheadScanThread waits on
    // a valid event handle and always sees s_fileBuf's final address range.
    s_loaded = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, LoadThread, NULL, 0, NULL);
    if (t) CloseHandle(t); else SetEvent(s_loaded);
    AheadInit(ini, dir);
    ScoutInit(ini, dir);
    if (s_cfg.record && (t = CreateThread(NULL, 0, WriterThread, NULL, 0, NULL))) CloseHandle(t);
}

// GLIDEPATH 0.4.1: stand-ins off when a d3d12.dll mod runs on Windows' own D3D12Core.
// RE4RS without its optional Agility SDK files (RE4RS\bin\D3D12) attaches its own
// objects to pipelines and, when one is replaced, calls into D3D12Core about the
// pipeline - a stand-in isn't a D3D12Core object, and D3D12Core crashes (reported
// on RE4 2026-12-01, reproduced by renaming that folder). With the Agility files
// RE4RS takes another path and stand-ins work.
static bool InSystemDir(const char* path)
{
    char sys[MAX_PATH]; UINT n = GetSystemDirectoryA(sys, MAX_PATH);
    return n && n < MAX_PATH && _strnicmp(path, sys, n) == 0 && (path[n] == '\\' || path[n] == '/');
}

static bool D3D12ModOnSystemCore(ID3D12Device* dev, char* mod, size_t modN)
{
    HMODULE core = NULL; char corePath[MAX_PATH] = "";
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)*(void**)dev, &core) || !GetModuleFileNameA(core, corePath, MAX_PATH))
        return false;
    // RE4 0.4.3: any D3D12Core. A replacement d3d12.dll (e.g. RE4RS, even with Agility SDK)
    // attaches its own objects to pipelines and can crash D3D12Core on a stand-in.
    HMODULE mods[1024]; DWORD need = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return false;
    for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 1024; ++i)
    {
        char p[MAX_PATH];
        if (!GetModuleFileNameA(mods[i], p, MAX_PATH)) continue;
        const char* base = strrchr(p, '\\'); base = base ? base + 1 : p;
        if (_stricmp(base, "d3d12.dll") == 0 && !InSystemDir(p))
        { strncpy_s(mod, modN, p, _TRUNCATE); return true; }
    }
    return false;
}

void PsoGameQueueReady()
{
    if (InterlockedExchange(&s_gameReady, 1) == 0)
    {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        InterlockedExchange64(&s_gameReadyAt, now.QuadPart);
        WakeAllConditionVariable(&s_abCv);
    }
}

static void WaitLoaded();
void PsoDeviceReady(ID3D12Device* dev, PFN_CPS oCPS, PFN_CRS oCRS)
{
    if (s_dev || !oCPS) return;
    WaitLoaded();   // the file check runs on its own thread at startup
    if (s_otherExe)
    {
        char old[MAX_PATH];
        _snprintf_s(old, sizeof(old), _TRUNCATE, "%s.old", s_path);
        MoveFileExA(s_path, old, MOVEFILE_REPLACE_EXISTING);
        PLOG("SHADERS: the game's exe changed since the pipelines were recorded (%llu -> %llu bytes) - old file kept as .old, recording anew",
             (unsigned long long)s_otherExe, (unsigned long long)s_exeSize);
        s_otherExe = 0;
    }
    dev->AddRef();
    AcquireSRWLockExclusive(&s_abLock);
    s_oCRS = oCRS; s_oCPS = oCPS; s_dev = dev;
    ReleaseSRWLockExclusive(&s_abLock);
    WakeAllConditionVariable(&s_abCv);
    PLOG("config: [Shaders] Async = %d | AsyncCompute = %d (guard %d) | AsyncThreads = %d | AsyncMaxQueue = %d", s_async, s_asyncCompute, s_asyncGuard, s_asyncThreads, s_asyncMaxQueue);
    if (s_async && !s_asyncWithMod)
    {
        char mod[MAX_PATH] = "";
        if (D3D12ModOnSystemCore(dev, mod, sizeof(mod)))
        {
            s_async = 0;
            PLOG("SHADERS: stand-in pipelines OFF - a d3d12.dll mod is loaded (%s); "
                 "stand-ins can crash alongside D3D12 wrapper mods ([Shaders] AsyncWithD3D12Mod = 1 forces them on). "
                 "Recording and preloading stay on.", mod);
        }
    }
    if (s_async)
    {
        AsyncPso* probe = new AsyncPso();
        s_proxyVt = *(void**)static_cast<ID3D12PipelineState*>(probe);
        probe->Release();
        s_aOrig = oCPS;
        if (AsyncInstall(dev))
            for (int i = 0; i < s_asyncThreads; ++i)
            {
                HANDLE th = CreateThread(NULL, 0, AsyncWorker, NULL, 0, NULL);
                if (th) CloseHandle(th);
            }
        else s_async = 0;
    }
    LARGE_INTEGER now; QueryPerformanceCounter(&now); s_t0 = now.QuadPart;
    HANDLE t = CreateThread(NULL, 0, PreloadStart, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

// The file is read once at startup, before the game's device exists; anything
// that touches what it filled in waits for it (it takes well under a second).
static void WaitLoaded() { if (s_loaded) WaitForSingleObject(s_loaded, INFINITE); }

HRESULT PsoCreateRootSignature(ID3D12Device* d, UINT node, const void* blob, SIZE_T len, REFIID riid, void** pp, PFN_CRS orig)
{
    WaitLoaded();
    HRESULT hr = orig(d, node, blob, len, riid, pp);
    if (FAILED(hr) || !pp || !*pp || !blob || !len) return hr;
    UINT64 h = Fnv(blob, len) ^ (UINT64)len;
    ID3D12Object* o = NULL;
    if (SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&o))) && o)
    {
        o->SetPrivateData(GUID_GpRootSigHash, sizeof(h), &h);
        o->Release();
    }
    if (s_cfg.record)
    {
        AcquireSRWLockExclusive(&s_lock);
        bool fresh = s_knownRs.insert(h).second;
        ReleaseSRWLockExclusive(&s_lock);
        if (fresh)
        {
            std::string pay;
            Put64(pay, h);
            pay.append((const char*)blob, len);
            Record('R', pay);
        }
    }
    return hr;
}

HRESULT PsoCreateStream(ID3D12Device* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** pp, PFN_CPS orig)
{
    WaitLoaded();
    if (!s_gameReady) PsoGameQueueReady();
    InterlockedIncrement(&s_asked);
    std::string key;
    std::vector<ShaderRef> shaders;
    if (!pp || !MakeKey(desc, key, &shaders))
    {
        InterlockedIncrement(&s_notRecordable);
        return orig(d, desc, riid, pp);
    }
    if (s_scout)
    {
        static SRWLOCK once = SRWLOCK_INIT; static std::unordered_set<std::string> asked;
        AcquireSRWLockExclusive(&once);
        bool first = asked.insert(key).second;
        ReleaseSRWLockExclusive(&once);
        if (first) ScoutPipeline(key, shaders);
    }
    if (s_cfg.hold)
    {
        AcquireSRWLockShared(&s_lock);
        auto it = s_held.find(key);
        ID3D12PipelineState* held = it != s_held.end() ? it->second : NULL;
        if (held) held->AddRef();
        ReleaseSRWLockShared(&s_lock);
        if (held)
        {
            HRESULT hr = held->QueryInterface(riid, pp);
            held->Release();
            if (SUCCEEDED(hr)) { InterlockedIncrement(&s_served); AheadServed(key); return hr; }
        }
    }
    HRESULT hr = S_OK;
    bool stoodIn = false;
    // GLIDEPATH 0.4: a graphics pipeline not held yet - a stand-in at once, compiled in the background
    // a loading burst (the queue already long): made the normal way, as before - stand-ins are for
    // the few new pipelines mid-play, not thousands at once (their objects would stay hidden long)
    bool busy = s_async && s_aQueued >= s_asyncMaxQueue;
    if (busy) InterlockedIncrement(&s_aBusy);
    if (s_async && !busy && s_aOrig && d == s_dev &&
        (riid == __uuidof(ID3D12PipelineState) || riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Pageable) ||
         riid == __uuidof(ID3D12DeviceChild) || riid == __uuidof(ID3D12Object)))
    {
        AcquireSRWLockExclusive(&s_lock);
        auto it = s_aPending.find(key);
        AsyncPso* a = it != s_aPending.end() ? it->second : NULL;
        if (a) a->AddRef();
        ReleaseSRWLockExclusive(&s_lock);
        if (a)
        {
            *pp = static_cast<ID3D12PipelineState*>(a);
            InterlockedIncrement(&s_aShared);
            return S_OK;   // already recorded with the first request
        }
        a = new AsyncPso();
        if (CopyStream(desc, a))
        {
            a->key = key;
            LARGE_INTEGER now; QueryPerformanceCounter(&now); a->made = now.QuadPart;
            AcquireSRWLockExclusive(&s_lock);
            auto ins = s_aPending.emplace(key, a);
            AsyncPso* other = ins.second ? NULL : ins.first->second;
            if (other) other->AddRef();
            ReleaseSRWLockExclusive(&s_lock);
            if (other) { a->Release(); *pp = static_cast<ID3D12PipelineState*>(other); InterlockedIncrement(&s_aShared); return S_OK; }
            a->AddRef();   // the worker's
            AcquireSRWLockExclusive(&s_aqLock);
            s_aq.push_back(a);
            InterlockedIncrement(&s_aQueued);
            ReleaseSRWLockExclusive(&s_aqLock);
            WakeConditionVariable(&s_aqCv);
            *pp = static_cast<ID3D12PipelineState*>(a);
            InterlockedIncrement(&s_aMade);
            if (a->compute) { InterlockedIncrement(&s_aComputeMade); InterlockedIncrement(&s_aComputePending); }
            stoodIn = true;
        }
        else a->Release();   // compute, or a part it can't copy: made the normal way
    }
    if (!stoodIn)
    {
        hr = orig(d, desc, riid, pp);
        InterlockedIncrement(&s_compiled);
        if (FAILED(hr) || !*pp) return hr;
        ID3D12PipelineState* pso = NULL;
        if (s_cfg.hold && SUCCEEDED(((IUnknown*)*pp)->QueryInterface(IID_PPV_ARGS(&pso))) && pso)
        {
            Hold(key, pso, true);
            pso->Release();
        }
    }
    if (s_cfg.record)
    {
        std::vector<const ShaderRef*> newShaders;
        AcquireSRWLockExclusive(&s_lock);
        bool fresh = s_knownPso.insert(key).second;
        if (fresh)
            for (auto& s : shaders)
                if (s_knownShader.insert(s.digest).second) newShaders.push_back(&s);
        ReleaseSRWLockExclusive(&s_lock);
        if (fresh)
        {
            for (auto* s : newShaders)
            {
                std::string pay = s->digest;
                pay.append((const char*)s->p, s->n);
                Record('S', pay);
            }
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            std::string pay;
            Put32(pay, s_t0 ? (UINT32)Secs(now.QuadPart - s_t0) : 0);
            pay += key;
            Record('P', pay);
            InterlockedIncrement(&s_recorded);
        }
    }
    return hr;
}
