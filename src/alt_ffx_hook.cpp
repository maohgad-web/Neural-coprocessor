// MGPU Bridge - R381 (0.5.1 discovery): the FSR contract route. See alt_ffx_hook.hpp.
// Method and original code: N01950 (ffx_hook.cpp of the PR "non-native frame generation").
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <utility>
#include <vector>

#include "alt_ffx_hook.hpp"
#include "calibrator.hpp"
#include "depth_src.hpp"
#include "diag.hpp"
#include "gpu1_context.hpp"
#include "mgpu_ini_parser.hpp"
#include "probe.hpp"        // [DF-20] set_mvec_override: the FSR contract names the transport source
#include "t119_keys.hpp"    // [DF-20] t119::mvec_contract(): the same key the NGX route's override obeys

#if defined(MGPU_ALT_HOOKS)
#include "safetyhook.hpp"
// F1 (2026-12-05): AMD's own descriptor types. The headers are fetched at configure time and pinned by
// SHA-256 (CMakeLists.txt), so this is the producer's declaration, not a copy of it. When they are absent
// the build keeps the pre-F1 byte table and says so at configure time AND in the run log.
#if defined(MGPU_FFX_API) && MGPU_FFX_API
#include "ffx_upscale.h"
#define MGPU_FFX_PARSER "official ffxDispatchDescUpscale (" MGPU_FFX_API_PIN ")"
#else
#define MGPU_FFX_PARSER "byte offsets (AMD headers not fetched)"
#endif
#endif

namespace mgpu
{
namespace altffx
{
namespace
{
std::atomic<bool> g_want{false};
std::atomic<bool> g_live{false};
// [F1] FfxMaskTest=1: the fault-injection switch for the guide size gate (off by default, read once at
// install). Without a switch that can make the gate fire on demand, a quiet `rejected=0` would be
// indistinguishable from a gate that never ran.
std::atomic<bool> g_mask_test{false};

// One bounded read of mgpu.ini's value for `name`, as an integer. The pre-F1 function only knew "FfxHook is
// 1"; F1 needs a second key, so the file walk is shared rather than copied.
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

bool key_is_one() { return ini_int("FfxHook", 0) == 1; }

#if defined(MGPU_ALT_HOOKS)
#if defined(MGPU_FFX_API) && MGPU_FFX_API
// ---- AMD's API, as AMD declares it: FidelityFX-SDK 2.4.0, ffx_api.h / ffx_api_types.h / ffx_upscale.h.
//      No offset below is hand-written; the type words come from the header's own macros. ----
const uint64_t TYPE_CREATE_UPSCALE = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;   // 0x00010000
const uint64_t TYPE_DISPATCH_UPSCALE = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;       // 0x00010001

// [F1 SELF-CHECK] This is the point of the step: the reader names fields, and these assertions make "the
// header still lays them out where the transport thinks" a build-time fact instead of a comment. The
// numbers are what an independent probe compiled against the same headers printed on 2026-12-05
// (80_logs\study_ffx_api\layout_probe.cpp): sizeof 432, the ten dispatch offsets below, resource 48.
static_assert(sizeof(ffxDispatchDescUpscale) == 432, "F1: upscale dispatch is not 432 bytes in this header");
static_assert(offsetof(ffxDispatchDescUpscale, color) == 24, "F1: color offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, depth) == 72, "F1: depth offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, motionVectors) == 120, "F1: motionVectors offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, output) == 312, "F1: output offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, jitterOffset) == 360, "F1: jitterOffset offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, motionVectorScale) == 368, "F1: motionVectorScale offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, renderSize) == 376, "F1: renderSize offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, upscaleSize) == 384, "F1: upscaleSize offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, reset) == 408, "F1: reset offset moved");
static_assert(sizeof(FfxApiResource) == 48, "F1: FfxApiResource is not 48 bytes in this header");
static_assert(offsetof(FfxApiResource, resource) == 0, "F1: FfxApiResource::resource offset moved");
static_assert(offsetof(FfxApiResource, state) == 40, "F1: FfxApiResource::state offset moved");
// Only the 24-byte prefix of the create descriptor is ever copied (header + flags); the flag word's
// offset is the one that matters.
static_assert(offsetof(ffxCreateContextDescUpscale, flags) == 16, "F1: create flags offset moved");
// The create-flag bits, by the header's own names. The table fields keep their historical meaning:
// mv_low_res is "vectors are NOT display-resolution", so the enum bit is inverted at the mapping site.
const uint32_t UP_DISPLAY_RES_MVEC = FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
const uint32_t UP_MVEC_JITTERED = FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
const uint32_t UP_DEPTH_INVERTED = FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
const uint32_t UP_HDR = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
const uint32_t UP_AUTO_EXPOSURE = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
const uint32_t MGPU_FFX_DESC_BYTES = (uint32_t)sizeof(ffxDispatchDescUpscale);
#else
// ---- The pre-F1 reader, kept ONLY for a build that could not fetch AMD's headers. It is byte-for-byte
//      the layout the official header declares (proved by the F1 probe, 2026-12-05), and no field may be
//      added here that the producer's header has not been checked against. ----
const uint64_t TYPE_CREATE_UPSCALE = 0x00010000ull;     // ffxCreateContextDescUpscale: flags at 16
const uint64_t TYPE_DISPATCH_UPSCALE = 0x00010001ull;   // ffxDispatchDescUpscale, 432 bytes
const size_t D_SIZE = 432;
const size_t D_CMD = 16, D_COLOR = 24, D_DEPTH = 72, D_MVEC = 120, D_OUTPUT = 312;
const size_t D_REACTIVE = 216, D_TRANS = 264;
const size_t D_JITTER = 360, D_MVSCALE = 368, D_RENDER = 376, D_UPSCALE = 384, D_RESET = 408;
const size_t R_PTR = 0, R_FORMAT = 12, R_WIDTH = 16, R_HEIGHT = 20, R_STATE = 40;   // FfxApiResource, 48 bytes
const uint32_t UP_DISPLAY_RES_MVEC = 1u << 1, UP_MVEC_JITTERED = 1u << 2, UP_DEPTH_INVERTED = 1u << 3, UP_HDR = 1u << 0, UP_AUTO_EXPOSURE = 1u << 5;
const uint32_t MGPU_FFX_DESC_BYTES = (uint32_t)D_SIZE;
#endif

typedef uint32_t (*pf_create)(void **context, void *desc, const void *memCb);
typedef uint32_t (*pf_dispatch)(void **context, const void *desc);

safetyhook::InlineHook g_h_create{};
safetyhook::InlineHook g_h_dispatch{};
pf_create g_t_create = nullptr;
pf_dispatch g_t_dispatch = nullptr;
uintptr_t g_self_lo = 0, g_self_hi = 0;
std::atomic<bool> g_busy{false};
std::atomic<int> g_tries{0};

std::atomic<unsigned> g_create_flags{0xFFFFFFFFu};     // the newest upscale context's flags; all ones = no create seen
std::atomic<unsigned long long> g_n_dispatch{0}, g_n_upscale{0}, g_n_published{0}, g_n_yield{0}, g_n_fault{0}, g_n_state{0}, g_n_own{0};
// [F1] the size gate's two outcomes, and the one-shot line that says what the gate saw. A counter with no
// line is silent; the line without the counter cannot be checked against the dispatches around it.
std::atomic<unsigned long long> g_n_mask_bound{0}, g_n_mask_rejected{0};
// [N1-a 2026-11-25] the yield split and the present clock. The 21:22 run could not answer "did the FSR upscale
// call keep arriving?" because the only line that printed these counters was the uninstall total, which lands
// after ReShade closes its log. These four make the answer visible while the game is still running, and the
// present clock keeps printing even if nothing arrives (a probe that cannot report its own silence is not one).
std::atomic<unsigned long long> g_n_yield_fg{0}, g_n_yield_scene{0}, g_n_present{0}, g_last_up_dispatch{0};
unsigned long long g_expect_captures = 0ull;           // the calibrator's capture count after this route's last publish (game's render thread)
std::atomic<bool> g_said_first{false}, g_said_state{false}, g_said_masks{false};

inline bool own_call(void *ret)
{
    const uintptr_t ra = reinterpret_cast<uintptr_t>(ret);
    return ra >= g_self_lo && ra < g_self_hi;
}

// The only dereference of the game's descriptor: alone, in a function with no C++ object.
bool copy_bytes(const void *src, unsigned char *dst, size_t n)
{
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// ffxGetDX12StateFromResourceState (AMD's backend, dx12/ffx_dx12.cpp): the state the game DECLARED, as D3D12 states.
bool d3d_state(uint32_t ffx_state, unsigned &out)
{
    switch (ffx_state)
    {
    case (1u << 4) | (1u << 2): out = (unsigned)D3D12_RESOURCE_STATE_GENERIC_READ; return true;
    case 1u << 1: out = (unsigned)D3D12_RESOURCE_STATE_UNORDERED_ACCESS; return true;
    case (1u << 3) | (1u << 2): out = (unsigned)(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE); return true;
    case 1u << 2: out = (unsigned)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; return true;
    case 1u << 3: out = (unsigned)D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; return true;
    case 1u << 4: out = (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE; return true;
    case 1u << 5: out = (unsigned)D3D12_RESOURCE_STATE_COPY_DEST; return true;
    case 1u << 0: out = (unsigned)D3D12_RESOURCE_STATE_COMMON; return true;
    case 1u << 8: out = (unsigned)D3D12_RESOURCE_STATE_RENDER_TARGET; return true;
    case 1u << 9: out = (unsigned)D3D12_RESOURCE_STATE_DEPTH_WRITE; return true;
    default: return false;
    }
}

template <class T> T rd(const unsigned char *b, size_t off) { T v; memcpy(&v, b + off, sizeof v); return v; }

// [F1 2026-12-05] WHAT THE UPSCALE CALL DECLARED, in one shape. The body of on_upscale reads only this;
// the two branches of read_up() differ solely in HOW the same bytes are named (AMD's fields vs offsets).
struct up_fields
{
    void *cmd;
    unsigned long long color, depth, mvec, output, reactive, transparency;
    unsigned mvec_format, mvec_state, depth_format, depth_state;
    unsigned rw, rh, uw, uh;          // render size / upscale size, as declared
    unsigned ow, oh;                  // the output resource's own extent (fallback when upscaleSize is 0)
    unsigned mrw, mrh, mtw, mth;      // the two optional guides' declared extents
    float jitter_x, jitter_y, ms_x, ms_y;
    bool reset;
};

enum class read_result { not_upscale, fault, ok };

// The one place the game's dispatch descriptor is interpreted. The 8-byte type word is read first and the
// full descriptor only after it names an upscale - a dispatch for something else is never over-read.
read_result read_up(const void *src, up_fields &f)
{
    uint64_t type = 0ull;
    if (!copy_bytes(src, reinterpret_cast<unsigned char *>(&type), sizeof type)) return read_result::fault;
    if (type != TYPE_DISPATCH_UPSCALE) return read_result::not_upscale;
#if defined(MGPU_FFX_API) && MGPU_FFX_API
    ffxDispatchDescUpscale d{};
    if (!copy_bytes(src, reinterpret_cast<unsigned char *>(&d), sizeof d)) return read_result::fault;
    const auto res = [](const FfxApiResource &r) { return (unsigned long long)(uintptr_t)r.resource; };
    f.cmd = d.commandList;
    f.color = res(d.color); f.depth = res(d.depth); f.mvec = res(d.motionVectors); f.output = res(d.output);
    f.reactive = res(d.reactive); f.transparency = res(d.transparencyAndComposition);
    f.mvec_format = d.motionVectors.description.format; f.mvec_state = d.motionVectors.state;
    f.depth_format = d.depth.description.format; f.depth_state = d.depth.state;
    f.rw = d.renderSize.width; f.rh = d.renderSize.height;
    f.uw = d.upscaleSize.width; f.uh = d.upscaleSize.height;
    f.ow = d.output.description.width; f.oh = d.output.description.height;
    f.mrw = d.reactive.description.width; f.mrh = d.reactive.description.height;
    f.mtw = d.transparencyAndComposition.description.width; f.mth = d.transparencyAndComposition.description.height;
    f.jitter_x = d.jitterOffset.x; f.jitter_y = d.jitterOffset.y;
    f.ms_x = d.motionVectorScale.x; f.ms_y = d.motionVectorScale.y;
    f.reset = d.reset;
#else
    unsigned char b[D_SIZE];
    if (!copy_bytes(src, b, sizeof b)) return read_result::fault;
    f.cmd = rd<void *>(b, D_CMD);
    f.color = (unsigned long long)(uintptr_t)rd<void *>(b, D_COLOR + R_PTR);
    f.depth = (unsigned long long)(uintptr_t)rd<void *>(b, D_DEPTH + R_PTR);
    f.mvec = (unsigned long long)(uintptr_t)rd<void *>(b, D_MVEC + R_PTR);
    f.output = (unsigned long long)(uintptr_t)rd<void *>(b, D_OUTPUT + R_PTR);
    f.reactive = (unsigned long long)(uintptr_t)rd<void *>(b, D_REACTIVE + R_PTR);
    f.transparency = (unsigned long long)(uintptr_t)rd<void *>(b, D_TRANS + R_PTR);
    f.mvec_format = rd<uint32_t>(b, D_MVEC + R_FORMAT); f.mvec_state = rd<uint32_t>(b, D_MVEC + R_STATE);
    f.depth_format = rd<uint32_t>(b, D_DEPTH + R_FORMAT); f.depth_state = rd<uint32_t>(b, D_DEPTH + R_STATE);
    f.rw = rd<uint32_t>(b, D_RENDER); f.rh = rd<uint32_t>(b, D_RENDER + 4);
    f.uw = rd<uint32_t>(b, D_UPSCALE); f.uh = rd<uint32_t>(b, D_UPSCALE + 4);
    f.ow = rd<uint32_t>(b, D_OUTPUT + R_WIDTH); f.oh = rd<uint32_t>(b, D_OUTPUT + R_HEIGHT);
    f.mrw = rd<uint32_t>(b, D_REACTIVE + R_WIDTH); f.mrh = rd<uint32_t>(b, D_REACTIVE + R_HEIGHT);
    f.mtw = rd<uint32_t>(b, D_TRANS + R_WIDTH); f.mth = rd<uint32_t>(b, D_TRANS + R_HEIGHT);
    f.jitter_x = rd<float>(b, D_JITTER); f.jitter_y = rd<float>(b, D_JITTER + 4);
    f.ms_x = rd<float>(b, D_MVSCALE); f.ms_y = rd<float>(b, D_MVSCALE + 4);
    f.reset = rd<unsigned char>(b, D_RESET) != 0u;
#endif
    return read_result::ok;
}

// [N1-b 2026-11-25] THE ONE-WRITER RULE COUNTS SCENE WRITERS, NOT THE FRAME GENERATOR.
//
// Measured 2026-11-25 22:00 (FSR upscaling + the game's own frame generation, both on): ffxDispatch and the
// upscale command were 1:1 every frame (dispatch=2164, upscale=2164), but `published` froze at 524 for 40 s
// while `yielded` climbed to 1153 with fg=1152 / scene=1. When game_fg_active() fell to 0 for one sample,
// `published` jumped +125 in the same window and the depth lane's kept jumped +161 with it ([R809c] 238 ->
// 399). The cause is this comparison: the rule was written for "another UPSCALER declared a table this frame",
// but scene_captures() counts every NGX evaluate the calibrator reads, and the game's DLSS-G evaluate (id 11)
// is not an upscaler. On an FSR title it is the ONLY NGX evaluate, so the route stood down permanently.
//
// The comparison is now against captures that did NOT come from the frame generator. A real DLSS/NGX scene
// feature still moves that number and still makes this route yield -- which is the rule's actual purpose.
unsigned long long scene_caps()
{
    const unsigned long long s = mgpu::calibrator::scene_captures();
    const unsigned long long f = mgpu::calibrator::fg_captures();
    return (s >= f) ? (s - f) : 0ull;   // fg is counted after s, so this cannot be negative; clamp is belt and braces
}

void on_upscale(const up_fields &f)
{
    g_n_upscale.fetch_add(1ull, std::memory_order_relaxed);
    // ONE WRITER: another SCENE route captured since this route's last frame -> the table is that route's.
    const unsigned long long cap = scene_caps();
    if (cap != g_expect_captures)
    {
        g_expect_captures = cap;
        g_n_yield.fetch_add(1ull, std::memory_order_relaxed);
        // [N1-a] WHO bumped it. game_fg_active() is the id-11 (frame generation) detector: the feature was
        // declared and evaluated within the last 100 ms. After [N1-b] this should read scene almost always;
        // an fg count that keeps climbing here means the subtraction and this detector disagree, and the
        // subtraction is the one to suspect.
        if (mgpu::calibrator::game_fg_active()) g_n_yield_fg.fetch_add(1ull, std::memory_order_relaxed);
        else g_n_yield_scene.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    void *cmd = f.cmd;
    const unsigned long long color = f.color;
    const unsigned long long depth = f.depth;
    const unsigned long long mvec = f.mvec;
    const unsigned long long output = f.output;
    const uint32_t rw = f.rw, rh = f.rh;
    uint32_t uw = f.uw, uh = f.uh;
    if (uw == 0u || uh == 0u) { uw = f.ow; uh = f.oh; }
    const unsigned cf = g_create_flags.load(std::memory_order_relaxed);
    const bool have_cf = (cf != 0xFFFFFFFFu);

    // [F1] THE TWO OPTIONAL GUIDES AND THE SIZE RULE. A guide smaller than the render size is not a mask of
    // this frame's colour, and OptiScaler states the same rule where it binds FSR2's dispatch to NGX
    // (FfxApi_Dx12.cpp:665-672: "Masks smaller than the render size are not used"). Binding one would make a
    // consumer read last frame's mask, which is exactly the silent-wrong-input failure this project keeps
    // paying for, so the rule is applied here and the decision is logged, not inferred.
    //
    // FfxMaskTest=1 forces the size comparison to fail for a declared guide. It is the fault-injection switch
    // for this gate (METHOD rule 1: a check that has never been seen to fire is not known to work); it is read
    // once at install, is off by default, and changes nothing else.
    const bool mask_test = g_mask_test.load(std::memory_order_relaxed) != 0;
    const bool r_ok = f.reactive != 0ull && f.mrw >= rw && f.mrh >= rh && !mask_test;
    const bool t_ok = f.transparency != 0ull && f.mtw >= rw && f.mth >= rh && !mask_test;
    if (f.reactive != 0ull)
    {
        if (r_ok) g_n_mask_bound.fetch_add(1ull, std::memory_order_relaxed);
        else g_n_mask_rejected.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (f.transparency != 0ull)
    {
        if (t_ok) g_n_mask_bound.fetch_add(1ull, std::memory_order_relaxed);
        else g_n_mask_rejected.fetch_add(1ull, std::memory_order_relaxed);
    }

    mgpu::calibrator::table t{};
    t.color = color; t.depth = depth; t.mvec = mvec; t.output = output;
    t.reactive = r_ok ? f.reactive : 0ull;
    t.transparency = t_ok ? f.transparency : 0ull;
    t.mv_scale_x = f.ms_x; t.mv_scale_y = f.ms_y;   // AMD: pixelSpaceMV = motionVector * motionVectorScale
    t.jitter_x = f.jitter_x; t.jitter_y = f.jitter_y;
    t.reset = f.reset ? 1u : 0u;
    t.render_w = rw; t.render_h = rh; t.display_w = uw; t.display_h = uh;
    t.sub_w = rw; t.sub_h = rh;
    t.have = mgpu::calibrator::KEY_MV_SCALE | mgpu::calibrator::KEY_JITTER | mgpu::calibrator::KEY_RESET |
             mgpu::calibrator::KEY_RENDER_EXT | mgpu::calibrator::KEY_DISPLAY_EXT |
             (color != 0ull ? (unsigned)mgpu::calibrator::KEY_COLOR : 0u) | (depth != 0ull ? (unsigned)mgpu::calibrator::KEY_DEPTH : 0u) |
             (mvec != 0ull ? (unsigned)mgpu::calibrator::KEY_MVEC : 0u) | (output != 0ull ? (unsigned)mgpu::calibrator::KEY_OUTPUT : 0u) |
             (r_ok ? (unsigned)mgpu::calibrator::KEY_REACTIVE : 0u) | (t_ok ? (unsigned)mgpu::calibrator::KEY_TRANSPARENCY : 0u);
    if (have_cf)
    {
        t.depth_inverted = (cf & UP_DEPTH_INVERTED) ? 1u : 0u;
        t.mv_low_res = (cf & UP_DISPLAY_RES_MVEC) ? 0u : 1u;
        t.mv_jittered = (cf & UP_MVEC_JITTERED) ? 1u : 0u;
        t.is_hdr = (cf & UP_HDR) ? 1u : 0u;
        t.auto_exposure = (cf & UP_AUTO_EXPOSURE) ? 1u : 0u;
        t.have |= mgpu::calibrator::KEY_FLAGS;
    }
    if (!mgpu::calibrator::publish_external(t)) return;   // Calib=0: no table in this session
    g_expect_captures = scene_caps();
    g_n_published.fetch_add(1ull, std::memory_order_relaxed);
    g_last_up_dispatch.store(g_n_dispatch.load(std::memory_order_relaxed), std::memory_order_relaxed);   // [N1-a] "how long ago"

    // ---- [DF-20 2026-11-25] THE FSR CONTRACT NAMES THE TRANSPORT SOURCE, LIKE THE NGX ONE DOES ----
    //
    // Publishing the table was not enough, and this run proved it: the FSR upscale call declared
    // mvec=0x13da60ed00 every frame ([R381]), the table carried it, and the lane still copied
    // 0x14216317e0 - the census/barrier pick - because the only thing that rewrites TRANSPORT SOURCE
    // from a contract is R103, and R103 lives on the NGX/Streamline route. On a title whose upscaler is
    // FSR there is no NGX upscale evaluate, so nothing ever pointed the lane at the declared handle and
    // [R139b] read SAME=no for the whole run. This is the FSR equivalent of that rewrite: the same
    // per-frame override, from the same kind of source (an upstream declaration), gated by the same key
    // (MVecContract, default 1) so it can be switched off in one place.
    //
    // It changes WHICH declared resource the lane copies. It does not copy, scale or edit anything, and
    // the consumer side is untouched: the declaration says what this frame's field is, and we transport
    // that one.
    if (mvec != 0ull && mgpu::t119::mvec_contract())
        mgpu::probe::set_mvec_override(mvec);

    // The copies, on the game's own list, before FSR reads the same resources - with the states the game declared.
    unsigned ms = 0u, ds = 0u;
    const bool ms_ok = d3d_state(f.mvec_state, ms);
    const bool ds_ok = d3d_state(f.depth_state, ds);
    if (cmd != nullptr && mvec != 0ull)
    {
        if (ms_ok) mgpu::gpu1::stream_mvec_copy_declared(cmd, mvec, ms);
        else g_n_state.fetch_add(1ull, std::memory_order_relaxed);
    }
    if (cmd != nullptr && depth != 0ull && mgpu::depthsrc::wants_fsr())
    {
        if (ds_ok) mgpu::depthsrc::on_declared(cmd, depth, ds, rw, rh);
        else g_n_state.fetch_add(1ull, std::memory_order_relaxed);
    }
    if ((!ms_ok || !ds_ok) && !g_said_state.exchange(true))
    {
        char l[300];
        snprintf(l, sizeof l, "[MGPU][R381] the game declared a resource state this build has no D3D12 state for (vectors 0x%X, depth 0x%X): "
                 "that resource is not copied by this route. Said once.", f.mvec_state, f.depth_state);
        mgpu::diag::warn(l);
    }
    if (!g_said_first.exchange(true))
    {
        char l[620];
        snprintf(l, sizeof l,
                 "[MGPU][R381] FIRST FSR CONTRACT: color=0x%llx depth=0x%llx (format %u, state 0x%X) mvec=0x%llx (format %u, state 0x%X) "
                 "output=0x%llx | render %ux%u display %ux%u | vector scale %.3f,%.3f (to pixels) | jitter %.3f,%.3f | reset %u | "
                 "context flags %s0x%X. Published to the calibrator's table; the vectors are copied with the declared state.",
                 color, depth, f.depth_format, f.depth_state,
                 mvec, f.mvec_format, f.mvec_state, output, rw, rh, uw, uh,
                 (double)t.mv_scale_x, (double)t.mv_scale_y, (double)t.jitter_x, (double)t.jitter_y, t.reset,
                 have_cf ? "" : "NOT SEEN (the context was made before the hook) ", have_cf ? cf : 0u);
        mgpu::diag::info(l);
    }
    // [F1] One line that says what the size gate saw and decided. It prints even when both guides are absent:
    // a gate that can only report itself when it fires is a gate whose silence proves nothing.
    if (!g_said_masks.exchange(true))
    {
        char l[460];
        snprintf(l, sizeof l,
                 "[MGPU][R381] FSR MASKS: reactive=0x%llx %ux%u %s | transparency=0x%llx %ux%u %s | rule: declared guide must be >= render %ux%u%s",
                 f.reactive, f.mrw, f.mrh, f.reactive == 0ull ? "absent" : (r_ok ? "bound" : "rejected"),
                 f.transparency, f.mtw, f.mth, f.transparency == 0ull ? "absent" : (t_ok ? "bound" : "rejected"),
                 rw, rh, mask_test ? " | FfxMaskTest=1 forced reject" : "");
        mgpu::diag::info(l);
    }
}

uint32_t det_create(void **context, void *desc, const void *memCb)
{
    if (!own_call(_ReturnAddress()) && desc != nullptr)
    {
#if defined(MGPU_FFX_API) && MGPU_FFX_API
        // Only the 24-byte prefix (header + flags) is copied: the rest of the create descriptor is never read.
        ffxCreateContextDescUpscale c{};
        constexpr size_t prefix = offsetof(ffxCreateContextDescUpscale, maxRenderSize);
        if (copy_bytes(desc, reinterpret_cast<unsigned char *>(&c), prefix) && c.header.type == TYPE_CREATE_UPSCALE)
            g_create_flags.store(c.flags, std::memory_order_relaxed);
#else
        unsigned char h[24];
        if (copy_bytes(desc, h, sizeof h) && rd<uint64_t>(h, 0) == TYPE_CREATE_UPSCALE)
            g_create_flags.store(rd<uint32_t>(h, 16), std::memory_order_relaxed);
#endif
    }
    return g_t_create(context, desc, memCb);
}

uint32_t det_dispatch(void **context, const void *desc)
{
    if (own_call(_ReturnAddress()))
    {
        g_n_own.fetch_add(1ull, std::memory_order_relaxed);
        return g_t_dispatch(context, desc);
    }
    g_n_dispatch.fetch_add(1ull, std::memory_order_relaxed);
    if (desc != nullptr)
    {
        up_fields f{};
        switch (read_up(desc, f))
        {
        case read_result::not_upscale: break;   // a dispatch for something else: passed through, never over-read
        case read_result::fault: g_n_fault.fetch_add(1ull, std::memory_order_relaxed); break;
        case read_result::ok: on_upscale(f); break;
        }
    }
    return g_t_dispatch(context, desc);
}

void refuse(const char *why)
{
    g_h_create.reset(); g_h_dispatch.reset();
    g_want.store(false, std::memory_order_release);
    char l[360];
    snprintf(l, sizeof l, "[MGPU][R381] FfxHook=1 REFUSED: %s. The FSR DLL is as it was; the bridge runs as it does without the key.", why);
    mgpu::diag::error(l);
}
#endif   // MGPU_ALT_HOOKS
}   // namespace

bool wanted() { return g_want.load(std::memory_order_relaxed); }
bool pending() { return g_want.load(std::memory_order_relaxed) && !g_live.load(std::memory_order_relaxed); }
bool live()
{
#if defined(MGPU_ALT_HOOKS)
    return g_live.load(std::memory_order_acquire);
#else
    return false;
#endif
}

void init()
{
    if (!key_is_one()) return;
#if defined(MGPU_ALT_HOOKS)
    static const int anchor = 0;
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &self) || self == nullptr)
    {
        mgpu::diag::error("[MGPU][R381] FfxHook=1: the bridge's own image could not be found. Nothing is installed.");
        return;
    }
    const unsigned char *base = reinterpret_cast<const unsigned char *>(self);
    const IMAGE_DOS_HEADER *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const IMAGE_NT_HEADERS *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    g_self_lo = reinterpret_cast<uintptr_t>(base);
    g_self_hi = g_self_lo + nt->OptionalHeader.SizeOfImage;
    g_want.store(true, std::memory_order_release);
    // [F1] Which reader this binary carries, and the size it trusts. This line is the run-time half of the
    // build-time proof: it names the parser, so "F1 is in the deployed binary" is read, not assumed.
    g_mask_test.store(ini_int("FfxMaskTest", 0) != 0, std::memory_order_relaxed);
    {
        char l[420];
        snprintf(l, sizeof l, "[MGPU][R381] F1 descriptor parser: %s; sizeof(dispatch)=%u bytes; sizeof(resource)=48; the guide size gate is %s.",
                 MGPU_FFX_PARSER, MGPU_FFX_DESC_BYTES, g_mask_test.load(std::memory_order_relaxed) ? "FORCED TO REJECT (FfxMaskTest=1)" : "live");
        mgpu::diag::info(l);
    }
    mgpu::diag::info("[MGPU][R381] FfxHook=1: the FSR contract route (N01950's inline hook on the FidelityFX API). It installs "
                     "when the game has loaded its FSR DLL; until then one check per present. It reads the game's FSR upscale "
                     "call; while the game's DLSS evaluates, it stays out.");
    try_install();
#else
    mgpu::diag::warn("[MGPU][R381] FfxHook=1 is in mgpu.ini but THIS BUILD DOES NOT CARRY the route (SafetyHook was not fetched "
                     "when the build was configured). The key is ignored.");
#endif
}

void try_install()
{
#if defined(MGPU_ALT_HOOKS)
    if (!pending()) return;
    if (g_busy.exchange(true, std::memory_order_acquire)) return;
    struct unbusy { ~unbusy() { g_busy.store(false, std::memory_order_release); } } ub;
    static const wchar_t *names[4] = { L"amd_fidelityfx_dx12.dll", L"amd_fidelityfx_loader_dx12.dll",
                                       L"amd_fidelityfx_upscaler_dx12.dll", L"ffx_api.dll" };
    HMODULE api = nullptr; const wchar_t *which = L"";
    for (int k = 0; k < 4 && api == nullptr; ++k) { api = GetModuleHandleW(names[k]); which = names[k]; }
    if (api == nullptr)
    {
        if (g_tries.fetch_add(1, std::memory_order_relaxed) == 0)
            mgpu::diag::info("[MGPU][R381] no FidelityFX API DLL is loaded yet (amd_fidelityfx_dx12.dll, amd_fidelityfx_loader_dx12.dll, "
                             "amd_fidelityfx_upscaler_dx12.dll, ffx_api.dll). Checked again on every present. Said once.");
        return;
    }
    void *e_dispatch = reinterpret_cast<void *>(GetProcAddress(api, "ffxDispatch"));
    void *e_create = reinterpret_cast<void *>(GetProcAddress(api, "ffxCreateContext"));
    if (e_dispatch == nullptr) { refuse("the DLL exports no ffxDispatch"); return; }
    auto hd = safetyhook::InlineHook::create(e_dispatch, reinterpret_cast<void *>(&det_dispatch), safetyhook::InlineHook::StartDisabled);
    if (!hd) { refuse("SafetyHook could not build a trampoline for ffxDispatch"); return; }
    g_h_dispatch = std::move(*hd);
    g_t_dispatch = g_h_dispatch.original<pf_dispatch>();
    if (e_create != nullptr)
    {
        auto hc = safetyhook::InlineHook::create(e_create, reinterpret_cast<void *>(&det_create), safetyhook::InlineHook::StartDisabled);
        if (hc) { g_h_create = std::move(*hc); g_t_create = g_h_create.original<pf_create>(); }
    }
    g_expect_captures = scene_caps();
    const bool ok_c = g_h_create ? g_h_create.enable().has_value() : false;
    if (!g_h_dispatch.enable().has_value()) { refuse("ffxDispatch's entry could not be patched"); return; }
    g_live.store(true, std::memory_order_release);
    char l[520];
    snprintf(l, sizeof l, "[MGPU][R381] HOOK LIVE on %ls %p: ffxDispatch=YES ffxCreateContext=%s. The game's FSR upscale call now "
             "states its depth, vectors, scale, jitter and render size to the bridge; the bridge's own FidelityFX calls "
             "(image %p-%p) pass straight through. Method: N01950.", which, (void *)api, ok_c ? "YES" : "no",
             (void *)g_self_lo, (void *)g_self_hi);
    mgpu::diag::info(l);
#endif
}

void uninstall()
{
#if defined(MGPU_ALT_HOOKS)
    if (!g_live.exchange(false, std::memory_order_acq_rel)) return;
    g_want.store(false, std::memory_order_release);
    g_h_create.reset(); g_h_dispatch.reset();
    char l[420];
    snprintf(l, sizeof l, "[MGPU][R381] hook removed. Totals: game dispatches %llu, of them FSR upscale %llu | published %llu | "
             "left to DLSS %llu | state not mapped %llu | read faults %llu | the bridge's own calls %llu.",
             g_n_dispatch.load(std::memory_order_relaxed), g_n_upscale.load(std::memory_order_relaxed),
             g_n_published.load(std::memory_order_relaxed), g_n_yield.load(std::memory_order_relaxed),
             g_n_state.load(std::memory_order_relaxed), g_n_fault.load(std::memory_order_relaxed), g_n_own.load(std::memory_order_relaxed));
    mgpu::diag::info(l);
#endif
}

// [N1-a 2026-11-25] THE ROUTE'S COUNTERS, ON A CLOCK THE ROUTE CANNOT STOP.
//
// The 21:22 run (FSR upscale + the game's own frame generation, both selected) published the FSR contract three
// times and then never again: depth declarations froze at kept=121 and [R139b] read declared mvec=0x0 src=ngx
// for the rest of the run. The counters that should explain it existed, but the only line that printed them was
// the uninstall total, which lands after ReShade closes its log -- so the route was silent, and a silent route
// reads as "nothing happened" (METHOD rule 1: a probe that has never been seen to report is not a probe).
//
// What each field answers:
//   dispatch        non-own ffxDispatch calls the hook saw. Zero while the game runs FSR = the hook is not on
//                   the path the game calls (loader export vs the interface's own function pointer).
//   upscale         of those, how many were ffxDispatchDescUpscale. dispatch grows but this does not = the game
//                   calls FidelityFX for something else (frame generation), not for upscaling.
//   published       table writes that succeeded. upscale grows but this does not = publish_external refused.
//   yielded         the one-writer rule fired: a DLSS capture happened since this route's last frame.
//   yielded(fg)     ... and the game's own frame generation (id 11) was evaluating within 100 ms.
//   yielded(scene)  ... and it was some other NGX scene feature.
//   last-upscale-at-dispatch (N dispatch ago)   self-check: upscale>0 with this stuck at 0 means the bookkeeping is broken.
//   scene_captures  the calibrator counter the one-writer rule compares.
//   game_fg_active  0/1 at the moment the line is written.
//   masks bound/rejected  [F1] the optional-guide size gate's two outcomes: a declared guide at least the
//                   render size is bound to the table, a smaller one is rejected (and never published).
#if defined(MGPU_ALT_HOOKS)
namespace
{
void print_counters()
{
    const unsigned long long d = g_n_dispatch.load(std::memory_order_relaxed);
    const unsigned long long lu = g_last_up_dispatch.load(std::memory_order_relaxed);
    char l[760];
    snprintf(l, sizeof l,
             "[MGPU][R381] FSR COUNTERS: dispatch=%llu | upscale=%llu | published=%llu | yielded=%llu (fg=%llu scene=%llu) | "
             "state-unmapped=%llu | fault=%llu | own=%llu | last-upscale-at-dispatch=%llu (%llu dispatch ago) | "
             "scene_captures=%llu | fg_captures=%llu | scene_nonfg=%llu | game_fg_active=%d | masks bound=%llu rejected=%llu",
             d, g_n_upscale.load(std::memory_order_relaxed), g_n_published.load(std::memory_order_relaxed),
             g_n_yield.load(std::memory_order_relaxed), g_n_yield_fg.load(std::memory_order_relaxed),
             g_n_yield_scene.load(std::memory_order_relaxed), g_n_state.load(std::memory_order_relaxed),
             g_n_fault.load(std::memory_order_relaxed), g_n_own.load(std::memory_order_relaxed),
             lu, (d >= lu) ? (d - lu) : 0ull, mgpu::calibrator::scene_captures(),
             mgpu::calibrator::fg_captures(), scene_caps(),
             mgpu::calibrator::game_fg_active() ? 1 : 0,
             g_n_mask_bound.load(std::memory_order_relaxed), g_n_mask_rejected.load(std::memory_order_relaxed));
    mgpu::diag::info(l);
}
}   // namespace
#endif

void tick()
{
#if defined(MGPU_ALT_HOOKS)
    if (!g_want.load(std::memory_order_relaxed)) return;
    // One present per game frame. 600 frames = ~10 s at 60: ~15 lines per 2.5-minute run, fine enough to bracket
    // the save-load moment where the 21:22 run's FSR contract stopped. The line appears whether or not a single
    // FidelityFX call arrived -- that is the point.
    const unsigned long long n = g_n_present.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    if ((n % 600ull) == 0ull) print_counters();
#endif
}
}   // namespace altffx
}   // namespace mgpu
