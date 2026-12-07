// MGPU Bridge - F2 (2026-12-05): the LEGACY FSR2 API anchor, as its own module.
//
// WHAT IT IS. FSR2 2.x can be integrated two ways:
//   * the legacy FSR2 API:  ffxFsr2ContextCreate / ffxFsr2ContextDispatch  (amd_fidelityfx_dx12.dll)
//   * the FFX API:          ffxCreateContext / ffxDispatch                (F1, alt_ffx_hook.cpp)
// F1 covers the second. This file is the first: it hooks the two legacy entries and feeds the SAME
// calibrator table and the SAME copy doors the FFX route feeds.
//
// STATUS: THEORETICALLY FEASIBLE, NOT VERIFIED ON A TITLE (2026-12-05).
// There is no title with amd_fidelityfx_dx12.dll on this rig (KCD2 ships the FFX loader, RE4 has FSR2
// built into the exe), so this module has never seen a live dispatch. The descriptor offsets below were
// printed by an independent probe compiled against the FSR2 2.x header (80_logs\study_fsr2_api\
// layout_probe.cpp): sizeof(FfxFsr2DispatchDescription)=1560, sizeof(FfxResource)=184, the field offsets
// in D_* / R_* below. The probe is the evidence; a live title is not. The report says the same.
//
// KEY. FfxFsr2Hook=1. Absent or 0: nothing of this file runs beyond one read of mgpu.ini at the one-shot
// and one relaxed load per present. Needs a build that carries SafetyHook; otherwise the key is refused.
//
// NOT DONE HERE, DELIBERATELY: the AOB fallback (export name -> decorated name -> AOB). On x64 the FSR2
// exports are undecorated, so the export rung is the whole rung that can be written without a live title;
// the AOB rung is left as an interface comment, not as a guessed pattern.
//
// Lines: [MGPU][R381f].
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <vector>

#include "alt_fsr2_hook.hpp"
#include "aob_scan.hpp"
#include "calibrator.hpp"
#include "depth_src.hpp"
#include "diag.hpp"
#include "fsr2_core.hpp"
#include "gpu1_context.hpp"
#include "mgpu_ini_parser.hpp"
#include "probe.hpp"
#include "t119_keys.hpp"

#if defined(MGPU_ALT_HOOKS)
#include "safetyhook.hpp"
#endif

namespace mgpu
{
namespace altfsr2
{
namespace
{
std::atomic<bool> g_want{false};
std::atomic<bool> g_live{false};

int ini_int(const char *name, int dflt)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return dflt;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return dflt;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return dflt;
    slash[1] = L'\0';
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", mod);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return dflt;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return dflt;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, name);
    return v != nullptr ? atoi(v) : dflt;
}

// [SYNTHESIS 2026-12-06] the float sibling, for the lens keys. Same file, same resolution, same key syntax -
// the only difference is atof, and a title that states near=0/far=0 needs these to be floats.
float ini_float(const char *name, float dflt)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return dflt;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return dflt;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return dflt;
    slash[1] = L'\0';
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", mod);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return dflt;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return dflt;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, name);
    return v != nullptr ? (float)atof(v) : dflt;
}

#if defined(MGPU_ALT_HOOKS)
// ---- FSR2 2.x: ffx_fsr2.h / ffx_types.h, x64. Every number below is from the probe. ----
const size_t D_SIZE = 1560;
const size_t D_CMD = 0;
const size_t D_COLOR = 8, D_DEPTH = 192, D_MVEC = 376, D_OUTPUT = 1112;
const size_t D_REACTIVE = 744, D_TRANS = 928;
const size_t D_JITTER = 1296, D_MVSCALE = 1304, D_RENDER = 1312, D_RESET = 1336;
// [2026-12-06] preExposure@1332: printed by the same probe (80_logs\study_fsr2_api\layout_probe.exe,
// "preExposure 1332"), between frameTimeDelta@1328 and reset@1336. Not inferred from field order.
const size_t D_PREEXPOSURE = 1332;
// [CAM 2026-12-06] the lens, at the offsets 80_logs/study_fsr2_api/layout_probe.exe printed for this struct
// (cameraNear 1340, cameraFar 1344, cameraFov 1348 - vertical, radians). Not inferred from field order.
const size_t D_CAM_NEAR = 1340, D_CAM_FAR = 1344, D_CAM_FOV = 1348;
// [SYNTHESIS 2026-12-06] the rest of the reference's input set, at the offsets layout_probe printed.
const size_t D_EXPOSURE = 560, D_SHARPNESS = 1324, D_TIMEDELTA = 1328;   // (D_TRANS is above, at 928)
// FfxResource, 184 bytes: resource@0, name[64]@8, description@136 (type,format,width,height,depth,mip,flags),
// state@164, isDepth@168, descriptorData@176. Only the fields read here.
const size_t R_SIZE = 184, R_DESC = 136, R_FORMAT = 140, R_WIDTH = 144, R_HEIGHT = 148, R_STATE = 164;
// FfxFsr2ContextDescription: flags@0, maxRenderSize@4, displaySize@12.
const size_t C_FLAGS = 0;
const uint32_t F_HDR = 1u << 0, F_DISPLAY_MV = 1u << 1, F_MV_JITTER = 1u << 2, F_DEPTH_INV = 1u << 3,
               F_AUTOEXP = 1u << 5;

// ---- M3 (2026-12-05): the AOB rung -------------------------------------------------
//
// THE PATTERNS ARE THE REFERENCE'S, NOT OURS. OptiScaler/inputs/FSR2_Dx12.cpp (master 2026-12-05):
//   create-2.x        line 1138
//   dispatch-2.0      line 1199
//   dispatch-2.x      line 1211  (Lies of P; the generic 2.x prologue)
//   dispatch-AITD     line 1221
//   dispatch-Banishers line 1252
// The rung order is the reference's too: module export -> MSVC decorated name -> AOB.
//
// SCOPE, STATED SO IT CANNOT BE MISREAD: this file maps the FSR2 **2.x** `FfxFsr2DispatchDescription`
// (1560 bytes, offsets printed by 80_logs/study_fsr2_api/layout_probe.cpp). A hit on the 2.0 / AITD /
// Banishers pattern is LOGGED and NOT HOOKED: their description layouts differ, and reading a 2.x
// layout out of a 2.0 struct is exactly the kind of guess this project forbids. A positive live hit
// on a static FSR2 2.x title is NOT AVAILABLE on this rig (no such title installed); the negative
// control is 80_logs: re4.exe (233 MB), both FFX upscaler DLLs, KCD2 and Elden Ring have 0 hits.
struct aob_text { const char *name; const char *text; };
const aob_text kCreate2x = {
    "create-2.x",
    "40 55 57 41 54 41 56 48 8D AC 24 ? ? ? ? 48 81 EC ? ? ? ? 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 ? ? ? ? "
    "4C 8B F2 41 B8 ? ? ? ? 33 D2 48 8B F9 E8" };
const aob_text kDispatch2x = {
    "dispatch-2.x",
    "40 55 53 57 48 8D AC 24 ? ? ? ? B8 ? ? ? ? E8 ? ? ? ? 48 2B E0 80 B9 ? ? ? ? 00 48 8B DA 48 8B 02 48 8B F9" };
const aob_text kDispatchOthers[] = {
    { "dispatch-2.0", "40 55 56 41 57 48 8D AC 24 ? ? ? ? B8 ? ? ? ? E8 ? ? ? ? 48 2B E0 80 B9 ? ? ? ? 00 4C 8B FA 48 8B 02 48 8B F1" },
    { "dispatch-AITD", "40 55 57 41 56 48 8D AC 24 ? ? ? ? B8 ? ? ? ? E8 ? ? ? ? 48 2B E0 80 B9 ? ? ? ? ? 4C 8B F2 48 8B 02 48 8B F9" },
    { "dispatch-Banishers", "40 55 56 57 48 8D AC 24 ? ? ? ? B8 ? ? ? ? E8 ? ? ? ? 48 2B E0 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 ? ? ? ? F7 01 ? ? ? ? 48 8B F2 48 8B F9" },
};
const char *const kMangledDispatch2x = "?ffxFsr2ContextDispatch@@YAHPEAUFfxFsr2Context@@PEBUFfxFsr2DispatchDescription@@@Z";
const char *const kMangledCreate2x = "?ffxFsr2ContextCreate@@YAHPEAUFfxFsr2Context@@PEBUFfxFsr2ContextDescription@@@Z";
const char *const kMangledDispatchTiny = "?ffxFsr2ContextDispatch@@YAHPEAUFfxFsr2Context@@PEBUFfxFsr2DispatchParams@@@Z";

bool g_aob_done = false;          // the AOB rung runs once: the exe's code does not change
void *g_aob_dispatch = nullptr;
void *g_aob_create = nullptr;
const char *g_aob_rung = nullptr;
std::atomic<bool> g_said_no_anchor{false};

typedef uint32_t (*pf_create)(void *context, const void *desc);
typedef uint32_t (*pf_dispatch)(void *context, const void *desc);

safetyhook::InlineHook g_h_create{};
safetyhook::InlineHook g_h_dispatch{};
pf_create g_t_create = nullptr;
pf_dispatch g_t_dispatch = nullptr;
uintptr_t g_self_lo = 0, g_self_hi = 0;
std::atomic<bool> g_busy{false};
thread_local bool t_inside_api = false;   // the fence: set only while the trampoline runs
std::atomic<int> g_tries{0};
std::atomic<unsigned> g_create_flags{0xFFFFFFFFu};

std::atomic<unsigned long long> g_n_dispatch{0}, g_n_published{0}, g_n_yield{0}, g_n_fault{0}, g_n_state{0}, g_n_own{0};
// M6c-API (2026-12-06): the DLSS replacement's own counters, separate from the contract's so the two
// can never be read as each other (a dispatch can publish and fail to replace, and that must be visible).
std::atomic<unsigned long long> g_n_dlss_try{0}, g_n_dlss_ok{0}, g_n_dlss_fail{0};
// 2026-12-06: this route no longer replaces anything, so it must no longer INCREMENT a counter that is
// printed as "replaced". The declaration count has its own name; "replaced" stays at 0 until a replacement
// point actually writes (the pass route). A gauge that reports work nobody did is worse than no gauge.
std::atomic<unsigned long long> g_n_declared{0};

// THE DECLARED preExposure, verbatim (2026-12-06). Stored as raw bits, not as a float: the probe compares it
// to constant-buffer words by bit equality, and a float round-trip would make "equal" a judgement instead of
// a comparison. Zero = nothing declared yet (the struct is zeroed between calls, and a real declaration of
// 0.0f is meaningless for exposure anyway - FSR2 itself substitutes 1.0f for a zero preExposure).
std::atomic<unsigned int> g_pre_bits{0u};

// The frame as declared, for the pass anchor's replacement point (2026-12-06). Written once per dispatch on
// the render thread and read on the same thread inside the same call (the dispatch hook brackets that call),
// so it is a plain struct: the only cross-thread fact is "is there a declaration for the call running NOW",
// and that is the atomic. A torn read can only make a consumer REFUSE the frame, never mis-size a write - the
// backend re-checks the output resource's own extents against these numbers before it writes anything.
declared_frame g_df{};
std::atomic<bool> g_df_valid{false};


unsigned long long g_expect_captures = 0ull;
std::atomic<bool> g_said_first{false}, g_said_state{false}, g_said_dll_miss{false}, g_said_tiny{false};

bool own_call(void *ret)
{
    const uintptr_t ra = reinterpret_cast<uintptr_t>(ret);
    return ra >= g_self_lo && ra < g_self_hi;
}

bool copy_bytes(const void *src, unsigned char *dst, size_t n)
{
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// FfxResourceStates is NOT FfxApiResourceStates. Its five values are:
//   UAV 1, COMPUTE_READ 2, COPY_SRC 4, COPY_DEST 8, GENERIC_READ = COPY_SRC|COMPUTE_READ = 6.
bool d3d_state(uint32_t s, unsigned &out)
{
    switch (s)
    {
    case 1u: out = (unsigned)D3D12_RESOURCE_STATE_UNORDERED_ACCESS; return true;
    case 2u: out = (unsigned)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; return true;
    case 4u: out = (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE; return true;
    case 8u: out = (unsigned)D3D12_RESOURCE_STATE_COPY_DEST; return true;
    case 6u: out = (unsigned)(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); return true;
    default: return false;
    }
}

template <class T> T rd(const unsigned char *b, size_t off) { T v; memcpy(&v, b + off, sizeof v); return v; }

// ---------------------------------------------------------------- M6c-API: the replacement point
//
// WHY HERE, AND NOT AT AN ACCUMULATE DISPATCH. On the pass-chain route (RE4) FSR2 is a chain of compute
// passes and the accumulate is the one that writes the output. On THIS route FSR2 2.x is a single API
// call, and the game hands us the whole FfxFsr2DispatchDescription: colour, depth, vectors, output,
// jitter, motionVectorScale, preExposure, reset and the create-time flags. So the replacement point is
// this call: run DLSS SR on the game's own command list from those inputs and, if it wrote, do NOT call
// the original. Every failure path falls through to the original, i.e. the game's FSR2 keeps the frame.
//
// THE SAME KEY AS THE ACCUMULATE ROUTE (FfxBackend=1) selects the backend: one name for "which backend",
// wherever the replacement point happens to be. Preset and the HDR lever are the same two keys.
//
// WHAT IS NOT DONE HERE: no format conversion, no motion-vector dilation, no resource-state barriers.
// The vectors go in as the title declared them (the first arm's whole point); DLSS dilates render-sized
// vectors internally per the Programming Guide 3.6.2; and the output was already in UAV state because
// the game set it for FSR2.
// ---------------------------------------------------------------- the DECLARATION, read-only
//
// 2026-12-06. This used to evaluate DLSS right here and skip the whole API call. That was wrong, and the
// log proved it: skipping the call stops every pass of the game's own FSR2, and with them the binds that
// the vector lane's copy trigger rides on - [R78] copies went 12477/12610 -> 2/1801, which is the flicker
// the user saw. The reference replaces ONE dispatch and lets the chain run (RE4DLSS OnAccumulate).
//
// So this function now does the only thing the API route is good for: it publishes what the game DECLARED
// (four resources, extents, jitter, scale, flags) so that (a) the contract keeps flowing to the lanes and
// (b) the pass scanner in fsr2_core.cpp can find the accumulate dispatch by matching these resources.
bool try_dlss(const unsigned char *b, void *cmd, const mgpu::calibrator::table &t, unsigned cf, bool have_cf, bool r_ok)
{
    static const int backend = (ini_int("FfxBackend", 0) == 1) ? 1 : 0;
    if (backend != 1) return false;
    if (cmd == nullptr) return false;
    g_n_dlss_try.fetch_add(1ull, std::memory_order_relaxed);


    const unsigned long long n = g_n_declared.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if (n == 1ull || (n % 600ull) == 0ull)
    {
        // The DECLARED preExposure, printed next to the frame it belongs to. fsr2_core's pass probe prints the
        // same bits in the same frame, so "which cb word carries preExposure" becomes an equality, not a guess.
        const uint32_t pre_bits = rd<uint32_t>(b, D_PREEXPOSURE);
        float pre = 0.0f;
        memcpy(&pre, &pre_bits, sizeof pre);
        char l[520];
        snprintf(l, sizeof l,
                 "[MGPU][R381f] FRAME DECLARED #%llu (read-only, no replacement here): colour=0x%llx depth=0x%llx "
                 "mvec=0x%llx output=0x%llx | render %ux%u display %ux%u | jitter %.3f,%.3f | pre %.6f (%08x) | "
                 "mask %s | flags %s0x%X. "
                 "The accumulate is identified by fsr2_core's scanner; this line only states the frame.",
                 n, t.color, t.depth, t.mvec, t.output, t.render_w, t.render_h, t.display_w, t.display_h,
                 (double)t.jitter_x, (double)t.jitter_y, (double)pre, pre_bits,
                 r_ok ? "seen" : "absent",
                 have_cf ? "" : "NOT SEEN ", have_cf ? cf : 0u);
        mgpu::diag::info(l);
    }
    return false;   // NEVER skip the original dispatch from this route
}

unsigned long long scene_caps()
{
    const unsigned long long s = mgpu::calibrator::scene_captures();
    const unsigned long long f = mgpu::calibrator::fg_captures();
    return (s >= f) ? (s - f) : 0ull;
}

bool on_dispatch(const void *desc)
{
    unsigned char b[D_SIZE];
    if (!copy_bytes(desc, b, sizeof b)) { g_n_fault.fetch_add(1ull, std::memory_order_relaxed); return false; }

    void *cmd = rd<void *>(b, D_CMD);
    const unsigned long long color = (unsigned long long)(uintptr_t)rd<void *>(b, D_COLOR);
    const unsigned long long depth = (unsigned long long)(uintptr_t)rd<void *>(b, D_DEPTH);
    const unsigned long long mvec = (unsigned long long)(uintptr_t)rd<void *>(b, D_MVEC);
    const unsigned long long output = (unsigned long long)(uintptr_t)rd<void *>(b, D_OUTPUT);
    const unsigned long long reactive = (unsigned long long)(uintptr_t)rd<void *>(b, D_REACTIVE);
    const unsigned long long transparency = (unsigned long long)(uintptr_t)rd<void *>(b, D_TRANS);
    const unsigned rw = rd<uint32_t>(b, D_RENDER), rh = rd<uint32_t>(b, D_RENDER + 4);
    const uint32_t pre_bits = rd<uint32_t>(b, D_PREEXPOSURE);
    g_pre_bits.store(pre_bits, std::memory_order_relaxed);
    float pre = 0.0f;
    memcpy(&pre, &pre_bits, sizeof pre);
    const unsigned uw = rd<uint32_t>(b, D_OUTPUT + R_WIDTH), uh = rd<uint32_t>(b, D_OUTPUT + R_HEIGHT);
    const bool has_display = (uw != 0u && uh != 0u);
    const unsigned depth_fmt = rd<uint32_t>(b, D_DEPTH + R_FORMAT), depth_state = rd<uint32_t>(b, D_DEPTH + R_STATE);
    const unsigned mvec_fmt = rd<uint32_t>(b, D_MVEC + R_FORMAT), mvec_state = rd<uint32_t>(b, D_MVEC + R_STATE);
    const unsigned mrw = rd<uint32_t>(b, D_REACTIVE + R_WIDTH), mrh = rd<uint32_t>(b, D_REACTIVE + R_HEIGHT);
    const unsigned mtw = rd<uint32_t>(b, D_TRANS + R_WIDTH), mth = rd<uint32_t>(b, D_TRANS + R_HEIGHT);

    // Sanity before publishing: a title that hands a null colour or a nonsense extent is not a contract.
    if (color == 0ull || mvec == 0ull || output == 0ull || rw == 0u || rh == 0u || rw > 16384u || rh > 16384u)
        return false;

    const unsigned long long cap = scene_caps();
    if (cap != g_expect_captures)
    {
        g_expect_captures = cap;
        g_n_yield.fetch_add(1ull, std::memory_order_relaxed);
        return false;
    }

    const unsigned cf = g_create_flags.load(std::memory_order_relaxed);
    const bool have_cf = (cf != 0xFFFFFFFFu);
    const bool r_ok = reactive != 0ull && mrw >= rw && mrh >= rh;
    const bool t_ok = transparency != 0ull && mtw >= rw && mth >= rh;

    mgpu::calibrator::table t{};
    t.color = color; t.depth = depth; t.mvec = mvec; t.output = output;
    t.reactive = r_ok ? reactive : 0ull;
    t.transparency = t_ok ? transparency : 0ull;
    t.mv_scale_x = rd<float>(b, D_MVSCALE); t.mv_scale_y = rd<float>(b, D_MVSCALE + 4);
    t.jitter_x = rd<float>(b, D_JITTER); t.jitter_y = rd<float>(b, D_JITTER + 4);
    t.reset = rd<unsigned char>(b, D_RESET) != 0u ? 1u : 0u;
    t.render_w = rw; t.render_h = rh; t.display_w = uw; t.display_h = uh;
    t.sub_w = rw; t.sub_h = rh;
    t.have = mgpu::calibrator::KEY_MV_SCALE | mgpu::calibrator::KEY_JITTER | mgpu::calibrator::KEY_RESET |
             mgpu::calibrator::KEY_RENDER_EXT |
             (has_display ? (unsigned)mgpu::calibrator::KEY_DISPLAY_EXT : 0u) |
             (color != 0ull ? (unsigned)mgpu::calibrator::KEY_COLOR : 0u) | (depth != 0ull ? (unsigned)mgpu::calibrator::KEY_DEPTH : 0u) |
             (mvec != 0ull ? (unsigned)mgpu::calibrator::KEY_MVEC : 0u) | (output != 0ull ? (unsigned)mgpu::calibrator::KEY_OUTPUT : 0u) |
             (r_ok ? (unsigned)mgpu::calibrator::KEY_REACTIVE : 0u) | (t_ok ? (unsigned)mgpu::calibrator::KEY_TRANSPARENCY : 0u);
    if (have_cf)
    {
        t.depth_inverted = (cf & F_DEPTH_INV) ? 1u : 0u;
        t.mv_low_res = (cf & F_DISPLAY_MV) ? 0u : 1u;
        t.mv_jittered = (cf & F_MV_JITTER) ? 1u : 0u;
        t.is_hdr = (cf & F_HDR) ? 1u : 0u;
        t.auto_exposure = (cf & F_AUTOEXP) ? 1u : 0u;
        t.have |= mgpu::calibrator::KEY_FLAGS;
    }
    // ONE DECLARATION, FOUR HANDLES + THE NUMBERS THAT GO WITH THEM. Recorded AFTER the sanity check and
    // after the yield gate, so a garbage or refused dispatch can never become "the frame" a consumer acts on.
    // The pass anchor's replacement point uses this instead of a constant-buffer layout: for a title that
    // states its own frame, the declaration IS the contract (one source, no second copy to disagree with).
    g_df.color = color; g_df.depth = depth; g_df.mvec = mvec; g_df.output = output;
    g_df.reactive = r_ok ? reactive : 0ull;
    // The reference's remaining inputs, each read from the same description it reads them from:
    //   exposure    -> NVSDK_NGX_Parameter_ExposureTexture
    //   transparency-> "FSR.transparencyAndComposition"
    //   sharpness   -> NVSDK_NGX_Parameter_Sharpness (only when the title enables its own sharpening)
    //   frameTimeDelta -> "FSR.frameTimeDelta"
    g_df.exposure = (unsigned long long)(uintptr_t)rd<void *>(b, D_EXPOSURE);
    g_df.transparency = t_ok ? transparency : 0ull;
    g_df.sharpness = (rd<uint32_t>(b, 1320) != 0u) ? rd<float>(b, D_SHARPNESS) : 0.0f;
    g_df.frame_time_ms = rd<float>(b, D_TIMEDELTA);
    g_df.rw = rw; g_df.rh = rh; g_df.dw = uw; g_df.dh = uh;
    g_df.jitter_x = t.jitter_x; g_df.jitter_y = t.jitter_y;
    g_df.mv_scale_x = t.mv_scale_x; g_df.mv_scale_y = t.mv_scale_y;
    g_df.pre_exposure = pre;
    g_df.reset = t.reset;
    g_df.have_flags = have_cf ? 1u : 0u;
    g_df.depth_inverted = t.depth_inverted; g_df.mv_low_res = t.mv_low_res;
    g_df.mv_jittered = t.mv_jittered; g_df.is_hdr = t.is_hdr; g_df.auto_exposure = t.auto_exposure;

    // [SYNTHESIS 2026-12-06] THE LENS, PORTED FROM THE REFERENCE'S MAPPING.
    //
    // OptiScaler feeds exactly these three to NGX: params->Set("FSR.cameraNear"/"cameraFar"/
    // "cameraFovAngleVertical") = dispatchDesc->cameraNear/cameraFar/cameraFovAngleVertical
    // (OptiScaler/inputs/FfxApi_Dx12.cpp). The bridge's consumer is already there and already the reference's:
    // calibrator::cam.lens_ok -> gpu1_context's cam_build_proj, which is XMMatrixPerspectiveFovLH with the
    // inverted-depth near/far swap (its own comment cites OptiScaler's XeFG_Dx12.cpp). So the missing piece was
    // never a formula, a pass to hunt, or a matrix - it was a PUBLISHER of four scalars. This is it. Nothing
    // derived is published: near, far, vertical fov and the aspect the frame itself states.
    // [ROLLBACK 2026-12-06] THE LENS IS OFF BY DEFAULT (FsrPublishLens=0), AND WHY.
    //
    // The build that published a lens fed the frame generator a projection built from CONFIGURED near/far
    // (two guessed numbers). Three consecutive runs then ended in DXGI_ERROR_DEVICE_HUNG during the arm, while
    // the build without the lens had run clean the hour before. A guessed projection is not a camera, and the
    // GPU is not the place to find out whether the guess was right.
    //
    // So: the lens stays available (the reference's whole fallback chain, its key names, its source line), but
    // it publishes ONLY when a run asks for it with FsrPublishLens=1 - and the honest way to fill it is the
    // read-only CamProbe that reads the engine's own matrix, never a default value baked into code.
    // The five keys are read ONCE here (they were read every frame at first, which is file I/O on the render
    // thread - a bug in its own right).
    const float cam_near = rd<float>(b, D_CAM_NEAR);
    const float cam_far  = rd<float>(b, D_CAM_FAR);
    const float cam_fov  = rd<float>(b, D_CAM_FOV);
    static const bool lens_on = (ini_int("FsrPublishLens", 0) == 1);
    static const bool use_inputs = (ini_int("FsrUseFsrInputValues", 1) != 0);
    static const float cfg_near = ini_float("FsrCameraNear", 0.0f);   // 0 = NOT STATED, not a guess
    static const float cfg_far  = ini_float("FsrCameraFar", 0.0f);
    static const float cfg_vfov_deg = ini_float("FsrVerticalFov", 0.0f);
    static const float cfg_hfov_deg = ini_float("FsrHorizontalFov", 0.0f);
    if (lens_on)
    {
        float lens_near = 0.0f, lens_far = 0.0f;
        const char *nf_src = "the title";
        if (!use_inputs || (cam_near == 0.0f && cam_far == 0.0f))
        {
            lens_near = cfg_near; lens_far = cfg_far;
            nf_src = "the FsrCameraNear/Far keys";
        }
        else if (cam_near > 0.0f && cam_far > cam_near) { lens_near = cam_near; lens_far = cam_far; }
        else { lens_near = cfg_near; lens_far = cfg_far; nf_src = "the FsrCameraNear/Far keys"; }
        float lens_fov = 0.0f;
        const char *fov_src = "";
        if (use_inputs && cam_fov > 0.01f && cam_fov < 3.2f) { lens_fov = cam_fov; fov_src = "the title"; }
        else if (cfg_vfov_deg > 0.0f) { lens_fov = cfg_vfov_deg * 0.0174532925f; fov_src = "FsrVerticalFov"; }
        else if (cfg_hfov_deg > 0.0f && rw != 0u && rh != 0u)
        {
            const float h = cfg_hfov_deg * 0.0174532925f;
            lens_fov = 2.0f * atanf(tanf(h * 0.5f) / ((float)rw / (float)rh));
            fov_src = "FsrHorizontalFov";
        }
        else { lens_fov = 1.0471975512f; fov_src = "the reference's 60 degrees"; }
        static std::atomic<bool> said_lens{false};
        if (!said_lens.exchange(true))
        {
            char lc[420];
            snprintf(lc, sizeof lc, "[MGPU][R381f] LENS (FsrPublishLens=1): the title states near=%.4f far=%.4f fovY=%.4f rad | "
                     "lens in use: near=%.4f far=%.4f fovY=%.4f rad from %s / %s | render %ux%u",
                     (double)cam_near, (double)cam_far, (double)cam_fov, (double)lens_near, (double)lens_far,
                     (double)lens_fov, nf_src, fov_src, rw, rh);
            mgpu::diag::info(lc);
        }
        if (lens_near > 0.0f && lens_far > lens_near && lens_fov > 0.01f && rw != 0u && rh != 0u)
        {
            mgpu::calibrator::cam lc{};
            lc.near_v = lens_near; lc.far_v = lens_far; lc.vfov = lens_fov;
            lc.aspect = static_cast<float>(rw) / static_cast<float>(rh);
            lc.lens_ok = true;
            lc.src = 3u;
            mgpu::calibrator::publish_camera_external(lc);
        }
    }

    // ONE WRITER, TWO FACTS. The chain publishes the contract when a chain profile owns the frame; this route
    // still publishes the LENS (above) and still records that THIS CALL DECLARED A FRAME - which is what the
    // backend's gate reads. Getting the order wrong here cost one whole run: the early return used to skip the
    // validity flag too, so the declared-inputs route saw "no declaration" on every frame and DLSS never ran
    // (measured 2026-12-06 12:33: 4200 refusals, [R381p] 0 lines, the picture was the game's own FSR2).
    const bool chain_owns = mgpu::fsr2core::chain_will_publish();
    if (!chain_owns && !mgpu::calibrator::publish_external(t, 4u)) return false;
    g_expect_captures = scene_caps();
    g_n_published.fetch_add(1ull, std::memory_order_relaxed);
    g_df_valid.store(true, std::memory_order_release);

    // [DEPTH 2026-12-06 / ARM 2026-12-06] THIS ROUTE STATES FACTS; IT NO LONGER DELIVERS DEPTH.
    //
    // It used to declare the depth itself (depthsrc::on_declared) before the chain's early return. With the chain
    // also publishing, that made a SECOND declarer: two handles in one frame (this call's declared raw depth and
    // the chain's reconstruct u2) aiming at the same lane slot, and the first one wins - the second is refused as
    // "slot already filled". That is the parallel scheme the DI2 arm removes. The depth is now declared exactly
    // once, at the DLSS evaluate, on the handle the upscaler is handed (fsr2_core's accumulate branch).
    //
    // What stays here is the STATE MAPPING (below): a declared FFX state has no meaning to depthsrc, and this call
    // is the only place it can be seen. WHAT THE REFERENCE CHAIN FEEDS ITS CONSUMERS is the RAW depth (RE4: the
    // depth-convert pass's R32_FLOAT); on FSR2 2.2 the only R32F depth the chain exposes is the DILATED one, so
    // the arm feeds the generator the same handle the upscaler reads rather than a second, differently-filtered one.
    //
    // CORRECTION TO THE COMMENT THAT USED TO SIT HERE: it said the legacy call is almost never made ("attempts
    // 0 -> 1 in 9,901 frames"). That was a reading of a run in which this block sat AFTER the early return below;
    // FfxFsr2Hook=1 IS live on this title - [R381f] HOOK LIVE via exe export, dispatch=9,922 in the 13:35 run.
    unsigned ms = 0u, ds = 0u;
    const bool ms_ok = d3d_state(mvec_state, ms);
    const bool ds_ok = d3d_state(depth_state, ds);
    if (ms_ok) g_df.mvec_state_d3d = ms;
    if (ds_ok) g_df.depth_state_d3d = ds;
    if (chain_owns) return false;   // the chain owns the contract AND the depth declaration (fsr2_core's evaluate)

    if (mvec != 0ull && mgpu::t119::mvec_contract()) mgpu::probe::set_mvec_override(mvec);

    if (cmd != nullptr && mvec != 0ull)
    {
        if (ms_ok) mgpu::gpu1::stream_mvec_copy_declared(cmd, mvec, ms);
        else g_n_state.fetch_add(1ull, std::memory_order_relaxed);
    }
    if ((!ms_ok || !ds_ok) && !g_said_state.exchange(true))
    {
        char l[300];
        snprintf(l, sizeof l, "[MGPU][R381f] a legacy FSR2 resource state has no D3D12 mapping (vectors 0x%X, depth 0x%X): that "
                 "resource is not copied by this route. Said once.", mvec_state, depth_state);
        mgpu::diag::warn(l);
    }
    if (!g_said_first.exchange(true))
    {
        char l[560];
        snprintf(l, sizeof l,
                 "[MGPU][R381f] FIRST LEGACY FSR2 CONTRACT: color=0x%llx depth=0x%llx (format %u) mvec=0x%llx (format %u) "
                 "output=0x%llx | render %ux%u display %ux%u | vector scale %.3f,%.3f | jitter %.3f,%.3f | reset %u | flags %s0x%X",
                 color, depth, depth_fmt, mvec, mvec_fmt, output, rw, rh, uw, uh,
                 (double)t.mv_scale_x, (double)t.mv_scale_y, (double)t.jitter_x, (double)t.jitter_y, t.reset,
                 have_cf ? "" : "NOT SEEN ", have_cf ? cf : 0u);
        mgpu::diag::info(l);
    }

    // M6c-API: THE CONTRACT IS PUBLISHED FIRST, then the backend is offered the frame. Publishing first
    // is M6a's order and it is load-bearing: the bridge keeps this frame's depth and vectors even on the
    // frames the replacement refuses. True = DLSS wrote the output, so the original dispatch must not run.
    return try_dlss(b, cmd, t, have_cf ? cf : 0u, have_cf, r_ok);
}

uint32_t det_create(void *context, const void *desc)
{
    if (!own_call(_ReturnAddress()) && desc != nullptr)
    {
        unsigned char c[4];
        if (copy_bytes(desc, c, sizeof c)) g_create_flags.store(rd<uint32_t>(c, C_FLAGS), std::memory_order_relaxed);
    }
    return g_t_create(context, desc);
}

uint32_t det_dispatch(void *context, const void *desc)
{
    if (own_call(_ReturnAddress()))
    {
        g_n_own.fetch_add(1ull, std::memory_order_relaxed);
        return g_t_dispatch(context, desc);
    }
    g_n_dispatch.fetch_add(1ull, std::memory_order_relaxed);
    g_df_valid.store(false, std::memory_order_release);   // THIS call has not declared anything yet
    const bool replaced = (desc != nullptr) ? on_dispatch(desc) : false;
    // FFX_API_RETURN_OK = 0. Returning it instead of calling through is what makes the replacement a
    // replacement: the game's FSR2 dispatch does not run on this frame, and the output it would have
    // written is the one DLSS just wrote.
    if (replaced) return 0u;
    struct fence { fence() { t_inside_api = true; } ~fence() { t_inside_api = false; } } f;
    return g_t_dispatch(context, desc);
}

void refuse(const char *why)
{
    g_h_create.reset(); g_h_dispatch.reset();
    g_want.store(false, std::memory_order_release);
    char l[360];
    snprintf(l, sizeof l, "[MGPU][R381f] the legacy FSR2 route refused: %s. FfxFsr2Hook=1 is ignored for this session; nothing else changes.",
             why);
    mgpu::diag::warn(l);
}

const char *module_name(HMODULE mod, wchar_t *buf, size_t n)
{
    static char name[MAX_PATH];
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(n));
    if (len == 0 || len >= n) return "?";
    const wchar_t *slash = wcsrchr(buf, L'\\');
    const wchar_t *base = slash ? slash + 1 : buf;
    WideCharToMultiByte(CP_UTF8, 0, base, -1, name, MAX_PATH, nullptr, nullptr);
    return name;
}

// The AOB rung, run ONCE. Returns true when a 2.x dispatch was found; the hit is left in
// g_aob_dispatch/g_aob_create and the caller installs it.
bool run_aob(HMODULE exe)
{
    g_aob_done = true;   // once, whatever the outcome: the module's code does not change
    mgpu::aob::pattern create_pat, dispatch_pat, other_pat[3];
    const bool ok_c = mgpu::aob::parse(kCreate2x.text, create_pat);
    const bool ok_d = mgpu::aob::parse(kDispatch2x.text, dispatch_pat);
    for (int i = 0; i < 3; ++i) mgpu::aob::parse(kDispatchOthers[i].text, other_pat[i]);
    if (!ok_c || !ok_d)
    {
        mgpu::diag::warn("[MGPU][R381f] AOB: the built-in pattern text is malformed; the rung is skipped.");
        g_aob_done = true;
        return false;
    }

    const ULONGLONG t0 = GetTickCount64();
    const unsigned char *create = mgpu::aob::find_in_module(exe, create_pat, nullptr);
    const unsigned char *dispatch = mgpu::aob::find_in_module(exe, dispatch_pat, create);
    if (dispatch == nullptr && create != nullptr)   // create may sit after dispatch; rescan whole
        dispatch = mgpu::aob::find_in_module(exe, dispatch_pat, nullptr);
    const unsigned long long rva_d = mgpu::aob::rva_of(exe, dispatch);
    const unsigned long long rva_c = mgpu::aob::rva_of(exe, create);
    const unsigned long long ms = GetTickCount64() - t0;

    wchar_t path[MAX_PATH];
    const char *name = module_name(exe, path, MAX_PATH);
    // A short list of what the OTHER patterns found: a 2.0 title must not look like "nothing here".
    char others[256] = "";
    int at = 0;
    if (dispatch == nullptr)
    {
        for (int i = 0; i < 3; ++i)
        {
            const unsigned char *hit = mgpu::aob::find_in_module(exe, other_pat[i], nullptr);
            if (hit != nullptr)
                at += snprintf(others + at, sizeof others - at, " %s=HIT@0x%llx", kDispatchOthers[i].name,
                               mgpu::aob::rva_of(exe, hit));
        }
        if (at == 0) snprintf(others, sizeof others, " 2.0/AITD/Banishers=miss");
    }

    char l[640];
    if (dispatch != nullptr)
    {
        g_aob_dispatch = const_cast<void *>(static_cast<const void *>(dispatch));
        g_aob_create = const_cast<void *>(static_cast<const void *>(create));
        g_aob_rung = "AOB dispatch-2.x";
        snprintf(l, sizeof l, "[MGPU][R381f] AOB SCAN exe=%s in %llu ms: dispatch-2.x=HIT rva=0x%llx | create-2.x=%s"
                 "%s%s%s. The pattern is OptiScaler's (FSR2_Dx12.cpp:1211); the 2.x description layout is the one this "
                 "file maps.",
                 name, ms, rva_d, create ? "HIT" : "miss",
                 create ? "" : " (flags will be absent)", at ? " |" : "", at ? others : "");
        mgpu::diag::info(l);
        return true;
    }
    snprintf(l, sizeof l, "[MGPU][R381f] AOB SCAN exe=%s in %llu ms: dispatch-2.x=miss, create-2.x=%s%s%s. NOT hooked "
             "(a miss is a result; the patterns are the reference's, not guesses).",
             name, ms, create ? "HIT" : "miss", others[0] ? " |" : "", others);
    mgpu::diag::info(l);
    return false;
}

// Installs the hooks on the addresses the rung found. `rung` is what the log names.
bool install_anchor(void *e_dispatch, void *e_create, const char *rung)
{
    auto hd = safetyhook::InlineHook::create(e_dispatch, reinterpret_cast<void *>(&det_dispatch), safetyhook::InlineHook::StartDisabled);
    if (!hd) { refuse("SafetyHook could not build a trampoline for ffxFsr2ContextDispatch"); return false; }
    g_h_dispatch = std::move(*hd);
    g_t_dispatch = g_h_dispatch.original<pf_dispatch>();
    bool ok_c = false;
    if (e_create != nullptr)
    {
        auto hc = safetyhook::InlineHook::create(e_create, reinterpret_cast<void *>(&det_create), safetyhook::InlineHook::StartDisabled);
        if (hc) { g_h_create = std::move(*hc); g_t_create = g_h_create.original<pf_create>(); }
    }
    g_expect_captures = scene_caps();
    if (g_h_create) ok_c = g_h_create.enable().has_value();
    if (!g_h_dispatch.enable().has_value()) { refuse("ffxFsr2ContextDispatch's entry could not be patched"); return false; }
    g_live.store(true, std::memory_order_release);
    char l[560];
    snprintf(l, sizeof l, "[MGPU][R381f] HOOK LIVE via %s: ffxFsr2ContextDispatch=%p ffxFsr2ContextCreate=%s. The game's legacy "
             "FSR2 dispatch now states its colour, depth, vectors, scale, jitter and render size to the bridge. "
             "Layout=FSR2 2.x (1560 B); 2.0/Tiny are NOT mapped.",
             rung, e_dispatch, ok_c ? "YES" : "no");
    mgpu::diag::info(l);
    return true;
}
#endif

void print_counters()
{
#if defined(MGPU_ALT_HOOKS)
    char l[520];
    snprintf(l, sizeof l,
             "[MGPU][R381f] LEGACY FSR2 COUNTERS: dispatch=%llu | published=%llu | yielded=%llu | fault=%llu | "
             "state-unmapped=%llu | own=%llu | dlss try=%llu replaced=%llu fell-back=%llu | declared=%llu",
             g_n_dispatch.load(std::memory_order_relaxed), g_n_published.load(std::memory_order_relaxed),
             g_n_yield.load(std::memory_order_relaxed), g_n_fault.load(std::memory_order_relaxed),
             g_n_state.load(std::memory_order_relaxed), g_n_own.load(std::memory_order_relaxed),
             g_n_dlss_try.load(std::memory_order_relaxed), g_n_dlss_ok.load(std::memory_order_relaxed),
             g_n_dlss_fail.load(std::memory_order_relaxed), g_n_declared.load(std::memory_order_relaxed));
    mgpu::diag::info(l);
#endif
}
}   // namespace

void init()
{
    if (ini_int("FfxFsr2Hook", 0) != 1) return;
#if defined(MGPU_ALT_HOOKS)
    static const int anchor = 0;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &self) || self == nullptr)
    {
        mgpu::diag::error("[MGPU][R381f] FfxFsr2Hook=1: the bridge's own image could not be found. Nothing is installed.");
        return;
    }
    const unsigned char *base = reinterpret_cast<const unsigned char *>(self);
    const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const IMAGE_NT_HEADERS *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    g_self_lo = reinterpret_cast<uintptr_t>(base);
    g_self_hi = g_self_lo + nt->OptionalHeader.SizeOfImage;
    g_want.store(true, std::memory_order_release);
    mgpu::diag::info("[MGPU][R381f] FfxFsr2Hook=1: the LEGACY FSR2 API route. Rungs in order: legacy DLL export -> module "
                     "export -> MSVC decorated name -> AOB (OptiScaler's 2.x prologue). Layout mapped: FSR2 2.x (1560 B); "
                     "2.0/Tiny are NOT mapped and are never guessed. A live positive hit is NOT available on this rig (no "
                     "static legacy-FSR2 title installed); the AOB SCAN line is the result, hit or miss.");
    try_install();
#else
    mgpu::diag::warn("[MGPU][R381f] FfxFsr2Hook=1 is in mgpu.ini but THIS BUILD DOES NOT CARRY the route (SafetyHook was not "
                     "fetched when the build was configured). The key is ignored.");
#endif
}

bool wanted() { return g_want.load(std::memory_order_relaxed); }
bool live()
{
#if defined(MGPU_ALT_HOOKS)
    return g_live.load(std::memory_order_acquire);
#else
    return false;
#endif
}
bool pending()
{
#if defined(MGPU_ALT_HOOKS)
    return g_want.load(std::memory_order_relaxed) && !g_live.load(std::memory_order_relaxed);
#else
    return false;
#endif
}

void try_install()
{
#if defined(MGPU_ALT_HOOKS)
    if (!pending()) return;
    if (g_busy.exchange(true, std::memory_order_acquire)) return;
    struct unbusy { ~unbusy() { g_busy.store(false, std::memory_order_release); } } ub;

    void *d = nullptr;
    void *c = nullptr;
    const char *rung = nullptr;

    // 1) The legacy FSR2 DLL's exports. The known-safe rung, and the only one a DLL can offer.
    static const wchar_t *names[3] = { L"amd_fidelityfx_dx12.dll", L"ffx_fsr2_api_x64.dll", L"ffx_fsr2_api_dx12_x64.dll" };
    HMODULE api = nullptr;
    for (int k = 0; k < 3 && api == nullptr; ++k) api = GetModuleHandleW(names[k]);
    if (api != nullptr)
    {
        d = reinterpret_cast<void *>(GetProcAddress(api, "ffxFsr2ContextDispatch"));
        c = reinterpret_cast<void *>(GetProcAddress(api, "ffxFsr2ContextCreate"));
        if (d != nullptr) rung = "DLL export";
        else if (!g_said_dll_miss.exchange(true))
            mgpu::diag::warn("[MGPU][R381f] a legacy FSR2 DLL is loaded but exports no ffxFsr2ContextDispatch. "
                             "Trying the module's own exports and the AOB rung.");
    }

    // 2) The MODULE's own exports: a statically linked title may still export the symbols.
    HMODULE exe = GetModuleHandleW(nullptr);
    if (d == nullptr && exe != nullptr)
    {
        d = reinterpret_cast<void *>(GetProcAddress(exe, "ffxFsr2ContextDispatch"));
        c = reinterpret_cast<void *>(GetProcAddress(exe, "ffxFsr2ContextCreate"));
        if (d != nullptr) rung = "exe export";
    }
    if (d == nullptr && exe != nullptr)
    {
        d = reinterpret_cast<void *>(GetProcAddress(exe, kMangledDispatch2x));
        c = reinterpret_cast<void *>(GetProcAddress(exe, kMangledCreate2x));
        if (d != nullptr) rung = "exe decorated (2.x)";
        else if (GetProcAddress(exe, kMangledDispatchTiny) != nullptr && !g_said_tiny.exchange(true))
            mgpu::diag::warn("[MGPU][R381f] the module exports the Tiny Tina dispatch name. Its description layout is NOT "
                             "the 2.x one this file maps; not hooked. (No guessing.)");
    }

    // 3) The AOB rung: once for the module, because its code does not change.
    if (d == nullptr && exe != nullptr)
    {
        if (!g_aob_done) run_aob(exe);
        if (g_aob_dispatch != nullptr)
        {
            d = g_aob_dispatch;
            c = g_aob_create;
            rung = g_aob_rung;
        }
    }

    if (d != nullptr)
    {
        install_anchor(d, c, rung != nullptr ? rung : "unknown rung");
        return;
    }

    // A miss is a result. Say which rungs were tried, once; a DLL may still load later, so the
    // cheap rungs keep being retried every present while the expensive AOB scan does not.
    if (!g_said_no_anchor.exchange(true))
    {
        char l[560];
        snprintf(l, sizeof l, "[MGPU][R381f] no legacy FSR2 anchor yet: legacy DLL (amd_fidelityfx_dx12.dll / "
                 "ffx_fsr2_api_x64.dll / ffx_fsr2_api_dx12_x64.dll) not loaded, exe export=none, exe decorated=none, "
                 "AOB=%s. The AOB scan is not repeated; the DLL/export rungs are retried on every present.",
                 g_aob_done ? "miss (see the AOB SCAN line)" : "not run");
        mgpu::diag::info(l);
    }
#endif
}

void tick()
{
#if defined(MGPU_ALT_HOOKS)
    if (!g_want.load(std::memory_order_relaxed)) return;
    static std::atomic<unsigned long long> n{0};
    if (((n.fetch_add(1ull, std::memory_order_relaxed) + 1ull) % 600ull) == 0ull) print_counters();
#endif
}

bool inside_api() { return t_inside_api; }
unsigned int declared_pre_bits() { return g_pre_bits.load(std::memory_order_relaxed); }
bool declared(declared_frame &out)
{
    // Validity first: the flag is cleared at the top of every API call and set only after a frame is actually
    // published. So "the call running now declared nothing" reads as false here, and a consumer refuses the
    // frame instead of acting on the previous one - a stale declaration is the shape that would feed DLSS the
    // last frame's colour for one frame, which looks exactly like a glitch we would then chase elsewhere.
    if (!g_df_valid.load(std::memory_order_acquire)) return false;
    out = g_df;
    return out.color != 0ull && out.output != 0ull;
}

void uninstall()
{
#if defined(MGPU_ALT_HOOKS)
    g_h_create.reset();
    g_h_dispatch.reset();
    g_live.store(false, std::memory_order_release);
#endif
}
}   // namespace altfsr2
}   // namespace mgpu
