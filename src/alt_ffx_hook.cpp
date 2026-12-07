// MGPU Bridge - R381 (0.5.1 discovery): the FSR contract route. See alt_ffx_hook.hpp.
// Method and original code: N01950 (ffx_hook.cpp of the PR "non-native frame generation").
#include <windows.h>
#include <d3d12.h>
#include <intrin.h>
#include <atomic>
#include <cmath>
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
#include "ffx_desc_guard.hpp"   // [A3 2026-12-08] the descriptor's sanity checks (pure, self-checked offline)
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

// One bounded read of mgpu.ini's value TEXT for `name`. The int and float readers share it, so there is still
// exactly one place that walks the file (F1's reason for sharing it was I/O on the render thread; the lens keys
// below are read once, but the rule is the rule).
bool ini_text(const char *name, char *out, size_t cap)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm)) return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsmgpu.ini", mod);
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return false;
    std::vector<char> buf(mgpu::config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, mgpu::config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > mgpu::config::MAX_BYTES) return false;
    buf[got] = '\0';
    const char *v = mgpu::config::find(buf.data(), got, name);
    if (v == nullptr || cap == 0u) return false;
    size_t i = 0;
    for (; v[i] != '\0' && v[i] != '\r' && v[i] != '\n' && i + 1u < cap; ++i) out[i] = v[i];
    out[i] = '\0';
    return true;
}

int ini_int(const char *name, int dflt)
{
    char b[64];
    return ini_text(name, b, sizeof b) ? atoi(b) : dflt;
}

float ini_float(const char *name, float dflt)
{
    char b[64];
    return ini_text(name, b, sizeof b) ? (float)atof(b) : dflt;
}

bool key_is_one() { return ini_int("FfxHook", 0) == 1; }

#if defined(MGPU_ALT_HOOKS)
#if defined(MGPU_FFX_API) && MGPU_FFX_API
// ---- AMD's API, as AMD declares it: FidelityFX-SDK 2.4.0 (tag v2.4.0, commit pinned in CMakeLists.txt),
//      ffx_api.h / ffx_api_types.h / ffx_upscale.h. No offset below is hand-written; the type words come
//      from the header's own macros. ----
const uint64_t TYPE_CREATE_UPSCALE = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;   // 0x00010000
const uint64_t TYPE_DISPATCH_UPSCALE = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;       // 0x00010001
// [A2 2026-12-08] FSR 4's create-time version negotiation. AMD added this descriptor in SDK 2.1.0 (upscaler
// 4.0.3); the 3.1.x-era header (v1.1.3) does not contain it at all - proved by compiling that header, see
// 90_archive/ffx_sdk_probe. A title built against 3.1.x therefore sends no version descriptor, and that
// absence is a FACT ABOUT THE TITLE, not a gap in this reader: the [R381] UPSCALER VERSION line has to say so.
const uint64_t TYPE_CREATE_UPSCALE_VERSION = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;   // 0x0001000b
// The create-time backend descriptor (dx12/ffx_api_dx12.h, type 0x2, carries ID3D12Device*). This file never
// reads its payload; it only notes whether the chain carried one, because that is what a 3.1/4.x title must do
// to get a context at all (measured 2026-10-27: no backend desc -> every create returns rc=1).
const uint64_t TYPE_CREATE_BACKEND_DX12 = 0x2ull;
const unsigned MGPU_FFX_UPSCALER_VERSION = (unsigned)FFX_UPSCALER_VERSION;       // 0x01000002 = 4.1.2
const char *const MGPU_FFX_VERSION_WHY = "from the pinned header";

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
// [A1/A2 2026-12-08] The rest of the create prefix this round reads, and the fields the backend hijack (B2)
// needs. Every number here was checked against THREE AMD headers, not one: v1.1.3 (FSR 3.1.x era), v2.1.0
// (upscaler 4.0.3) and v2.4.0 (4.1.2) lay these fields out identically - the probes live in
// 90_archive/ffx_sdk_probe. A layout change in any future SDK therefore fails the BUILD, not a frame.
static_assert(offsetof(ffxCreateContextDescUpscale, maxRenderSize) == 20, "A2: create maxRenderSize offset moved");
static_assert(offsetof(ffxCreateContextDescUpscale, maxUpscaleSize) == 28, "A2: create maxUpscaleSize offset moved");
static_assert(sizeof(ffxCreateContextDescUpscale) == 48, "A2: the create descriptor is not 48 bytes in this header");
static_assert(offsetof(ffxDispatchDescUpscale, exposure) == 168, "B2: exposure offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, enableSharpening) == 392, "B2: enableSharpening offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, sharpness) == 396, "B2: sharpness offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, frameTimeDelta) == 400, "B2: frameTimeDelta offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, preExposure) == 404, "B2: preExposure offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, cameraNear) == 412, "B2: cameraNear offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, cameraFar) == 416, "B2: cameraFar offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, cameraFovAngleVertical) == 420, "B2: cameraFovAngleVertical offset moved");
static_assert(offsetof(ffxDispatchDescUpscale, flags) == 428, "B2: dispatch flags offset moved");
// The version descriptor itself: header 16 bytes, then the version word. A2 decodes that word.
static_assert(offsetof(ffxCreateContextDescUpscaleVersion, version) == 16, "A2: version desc's version offset moved");
static_assert(FFX_UPSCALER_MAKE_VERSION(3, 1, 0) == ((3u << 22) | (1u << 12) | 0u), "A2: the version packing is not (major<<22|minor<<12|patch)");
static_assert(FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION == 0x0001000Bull, "A2: the version descriptor's type id moved");
// The create-flag bits, by the header's own names. The table fields keep their historical meaning:
// mv_low_res is "vectors are NOT display-resolution", so the enum bit is inverted at the mapping site.
const uint32_t UP_DISPLAY_RES_MVEC = FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
const uint32_t UP_MVEC_JITTERED = FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
const uint32_t UP_DEPTH_INVERTED = FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
const uint32_t UP_HDR = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
const uint32_t UP_AUTO_EXPOSURE = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
// [R2b 2026-12-08] THE ONE DISPATCH FLAG THERE IS. `ffxDispatchDescUpscale::flags` is "zero or a combination of
// values from FfxApiDispatchFsrUpscaleFlags", and that enum defines a single bit: DRAW_DEBUG_VIEW - "the output
// resource will contain debug views with relevant information". A debug view is not the game's frame; handing it
// downstream would transport a visualisation (and the frame generator would interpolate it). Read here, gated in
// on_upscale; the static_assert makes a future header that moves the bit fail the build.
const uint32_t UP_DISPATCH_DEBUG_VIEW = (uint32_t)FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW;
static_assert(FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW == 1, "R2b: the dispatch debug-view bit is no longer 1");
const uint32_t MGPU_FFX_DESC_BYTES = (uint32_t)sizeof(ffxDispatchDescUpscale);
const uint32_t MGPU_FFX_RESOURCE_BYTES = (uint32_t)sizeof(FfxApiResource);
#else
// ---- The pre-F1 reader, kept ONLY for a build that could not fetch AMD's headers. It is byte-for-byte
//      the layout the official header declares (proved by the F1 probe, 2026-12-05, and by the three-header
//      probes of 2026-12-08), and no field may be added here that the producer's header has not been
//      checked against. ----
const uint64_t TYPE_CREATE_UPSCALE = 0x00010000ull;     // ffxCreateContextDescUpscale: flags at 16
const uint64_t TYPE_DISPATCH_UPSCALE = 0x00010001ull;   // ffxDispatchDescUpscale, 432 bytes
const uint64_t TYPE_CREATE_UPSCALE_VERSION = 0x0001000bull;   // A2: added in SDK 2.1.0 (upscaler 4.0.3)
const uint64_t TYPE_CREATE_BACKEND_DX12 = 0x2ull;
const size_t D_SIZE = 432;
const size_t D_CMD = 16, D_COLOR = 24, D_DEPTH = 72, D_MVEC = 120, D_OUTPUT = 312;
const size_t D_REACTIVE = 216, D_TRANS = 264, D_EXPOSURE = 168;
const size_t D_JITTER = 360, D_MVSCALE = 368, D_RENDER = 376, D_UPSCALE = 384, D_RESET = 408;
const size_t D_ENABLESHARP = 392, D_SHARPNESS = 396, D_FRAMETIME = 400, D_PREEXPOSURE = 404;
const size_t D_CAMNEAR = 412, D_CAMFAR = 416, D_CAMFOV = 420, D_DISPFLAGS = 428;
const size_t C_FLAGS = 16, C_MAXRENDER = 20, C_MAXUPSCALE = 28;   // ffxCreateContextDescUpscale, 48 bytes
const size_t R_PTR = 0, R_FORMAT = 12, R_WIDTH = 16, R_HEIGHT = 20, R_STATE = 40;   // FfxApiResource, 48 bytes
const uint32_t UP_DISPLAY_RES_MVEC = 1u << 1, UP_MVEC_JITTERED = 1u << 2, UP_DEPTH_INVERTED = 1u << 3, UP_HDR = 1u << 0, UP_AUTO_EXPOSURE = 1u << 5;
// [R2b 2026-12-08] the dispatch debug-view bit, from the header's own enum when there is a header (the constant
// above asserts it) and the documented value 1 when there is not.
const uint32_t UP_DISPATCH_DEBUG_VIEW = 1u << 0;
const uint32_t MGPU_FFX_DESC_BYTES = (uint32_t)D_SIZE;
// Without AMD's header there is nothing to ask for the size, so this is the number the three compiled headers
// agree on (48: state is the last field, at 40, and the struct is 8-aligned).
const uint32_t MGPU_FFX_RESOURCE_BYTES = 48u;
// No header, no version macro: the run log must say "unknown", never a made-up number.
const unsigned MGPU_FFX_UPSCALER_VERSION = 0u;
const char *const MGPU_FFX_VERSION_WHY = "unknown: AMD headers not fetched at configure time";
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
// [A2 2026-12-08] the sizes the title said it would run at, packed (w<<32)|h. They are the reference the first
// dispatch is reconciled against: maxRender is a MAXIMUM (dynamic resolution may sit below it), maxUpscale is
// the presentation size and should equal the dispatch's upscaleSize.
std::atomic<unsigned long long> g_create_max_render{0ull}, g_create_max_upscale{0ull};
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

// [A3 2026-12-08] the descriptor guard's switch and its accounts. The checks themselves live in
// ffx_desc_guard.hpp (pure functions, self-checked offline by tests/ffx_desc_guard_test.cpp); what is here is
// the process state: `g_desc_test` is FfxDescTest=1 read once at install, `g_n_desc_bad` counts the frames the
// guard refused, and the per-check latches make each finding say its own line exactly once.
std::atomic<bool> g_desc_test{false};
std::atomic<unsigned long long> g_n_desc_bad{0};
// [R2b 2026-12-08] frames refused because the title asked for the upscaler's DEBUG VIEW. Counted apart from
// desc-bad (that counter means "the descriptor could not be named"; this one means "the frame is a debug view").
std::atomic<unsigned long long> g_n_debug_view{0};
std::atomic<bool> g_said_check[mgpu::altffx::dc_count];
// [F1b 2026-12-08] THE INJECTION IS BOUNDED. `FfxDescTest=1` used to refuse EVERY upscale frame, so a test
// arm did not merely show the alarm - it turned the session into a title that never publishes a contract.
// That is not a neutral state: `vectors_contract()` answers "no contract", which several modules read as a
// property of the TITLE, and on 2026-12-07 23:30 that is exactly how MVecLearned=99 got written into
// mgpu.ini (the next four launches then armed the vector lane synthetic 30-38 s before the title's own FSR
// context existed, and the frame generator never got a vector). The test now refuses the first
// `FfxDescTestCount` upscale frames (default 1) and passes every later one: the alarm is still seen
// (METHOD rule 1) and the session stays an ordinary contract title.
std::atomic<unsigned> g_desc_test_left{0u};   // frames still to refuse; 0 = not injecting
static unsigned g_desc_test_n = 0u;           // what FfxDescTestCount said, for the one-shot line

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
    unsigned long long color, depth, mvec, output, reactive, transparency, exposure;
    unsigned mvec_format, mvec_state, depth_format, depth_state;
    unsigned rw, rh, uw, uh;          // render size / upscale size, as declared
    unsigned ow, oh;                  // the output resource's own extent (fallback when upscaleSize is 0)
    unsigned mrw, mrh, mtw, mth;      // the two optional guides' declared extents
    float jitter_x, jitter_y, ms_x, ms_y;
    bool reset;
    // [A3 2026-12-08] the rest of the descriptor the guard and the backend need. All of it is read from the
    // same bytes the FSR runtime reads; nothing here is derived, guessed or clamped.
    bool enable_sharpening;
    float sharpness, frame_time_ms, pre_exposure;
    float cam_near, cam_far, cam_fov_vertical;
    unsigned dispatch_flags;
    unsigned char raw64[64];          // the first 64 bytes, for the guard's named-failure line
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
    f.exposure = res(d.exposure);
    f.enable_sharpening = d.enableSharpening;
    f.sharpness = d.sharpness;
    f.frame_time_ms = d.frameTimeDelta;
    f.pre_exposure = d.preExposure;
    f.cam_near = d.cameraNear; f.cam_far = d.cameraFar; f.cam_fov_vertical = d.cameraFovAngleVertical;
    f.dispatch_flags = d.flags;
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
    f.exposure = (unsigned long long)(uintptr_t)rd<void *>(b, D_EXPOSURE + R_PTR);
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
    f.enable_sharpening = rd<unsigned char>(b, D_ENABLESHARP) != 0u;
    f.sharpness = rd<float>(b, D_SHARPNESS);
    f.frame_time_ms = rd<float>(b, D_FRAMETIME);
    f.pre_exposure = rd<float>(b, D_PREEXPOSURE);
    f.cam_near = rd<float>(b, D_CAMNEAR); f.cam_far = rd<float>(b, D_CAMFAR); f.cam_fov_vertical = rd<float>(b, D_CAMFOV);
    f.dispatch_flags = rd<uint32_t>(b, D_DISPFLAGS);
#endif
    // The same guarded read for the 64 bytes the guard's named-failure line prints.
    if (!copy_bytes(src, f.raw64, sizeof f.raw64)) memset(f.raw64, 0, sizeof f.raw64);
    return read_result::ok;
}

// ---- A3 (2026-12-08): THE DESCRIPTOR SANITY GUARD ------------------------------------------------
//
// WHY. Everything this file hands downstream (the calibrator's table, the vector lane, the depth lane) is
// named by the descriptor that arrived. Until now the reader trusted it completely: no extent was checked,
// no handle was required to be non-null, no vector format was looked at. A layout that moved, a title that
// declared a zero render size, an output one byte too small - each of those would have been transported as
// if it were true, which is the exact failure mode this project has paid for most often (a plausible-looking
// wrong input survives every downstream check because every downstream check measures something else).
//
// WHAT IT IS. Nine named checks over the fields that were already read. A failing frame publishes NOTHING
// and hands NOTHING to the lanes: the game's own FSR dispatch still runs, so the title keeps working, and the
// frame is no poorer than with FfxHook absent. One line per check per process, naming the check and dumping
// the first 64 bytes.
//
// WHY A ONE-SHOT PER CHECK AND NOT ONE TOTAL. "The guard fired" and "the guard fired for jitter" are
// different findings; a single latch would let the first one silence the others for the rest of the run -
// the same mistake the size gate made in F1 and the DLSS output check made in M6c.
//
// FfxDescTest=1 injects BOUNDED failures (check `injected`) so the alarm can be seen to fire. Without having
// seen it fire, a quiet `desc-bad=0` is indistinguishable from a guard that never ran (METHOD rule 1).
// [F1b 2026-12-08] HOW MANY, AND WHY NOT "ALL". The first version refused every frame of the session. That
// made the alarm visible and simultaneously made the session a title with no contract - which other modules
// then measured as a fact about the title (23:30 KCD2 wrote MVecLearned=99 out of exactly that state; see
// g_desc_test_left's note). The count is `FfxDescTestCount` (default 1, once per process), so a test run
// still prints `check=injected`, and every frame after the budget publishes normally.
//
// The nine checks, their ids and their names live in ffx_desc_guard.hpp, so they can be - and are - proven
// one at a time without a game (tests/ffx_desc_guard_test.cpp). This file owns only the calling, the counting
// and the line.

// What this file hands the guard, taken from the descriptor it already parsed. `uw/uh` are the RESOLVED
// upscale extent (the declared one, or the output's own extent when the title left upscaleSize at 0); the
// declared pair is kept so "not stated" stays distinguishable from "stated 0".
mgpu::altffx::desc_fields to_desc_fields(const up_fields &f, unsigned uw, unsigned uh)
{
    mgpu::altffx::desc_fields d{};
    d.color = f.color; d.depth = f.depth; d.mvec = f.mvec; d.output = f.output;
    d.render_w = f.rw; d.render_h = f.rh;
    d.upscale_w = uw; d.upscale_h = uh;
    d.declared_upscale_w = f.uw; d.declared_upscale_h = f.uh;
    d.output_w = f.ow; d.output_h = f.oh;
    d.mvec_format = f.mvec_format;
    d.jitter_x = f.jitter_x; d.jitter_y = f.jitter_y;
    // [F2 2026-12-08] the create descriptor's ceiling, as the create hook stored it. 0/0 = no create was
    // intercepted (the context predates the hook), and then the two checks stay silent - refusing on an absent
    // ceiling would be a gate invented from an absence.
    const unsigned long long mre = g_create_max_render.load(std::memory_order_relaxed);
    const unsigned long long mup = g_create_max_upscale.load(std::memory_order_relaxed);
    d.create_max_w = (unsigned)(mre >> 32); d.create_max_h = (unsigned)mre;
    d.create_max_uw = (unsigned)(mup >> 32); d.create_max_uh = (unsigned)mup;
    return d;
}

// ---- [A3/EVIDENCE 2026-12-08] TWO NUMBERINGS, SAID OUT LOUD ONCE ---------------------------------
//
// `FfxApiResourceDescription::format` is an `FfxApiSurfaceFormat` (AMD's own enum, ffx_api_types.h); the
// resource's own `D3D12_RESOURCE_DESC.Format` is a DXGI_FORMAT. They are unrelated: R16G16_FLOAT is 18 in the
// first and 34 in the second, and AMD's enum has no depth formats at all. Until this line existed, the route's
// log lines printed the descriptor's number while every other line in the tree printed the resource's, which is
// how a whitelist written in DXGI numbers came to refuse a legitimate title.
//
// The line prints both numbers for the same four handles, once, from the frame that declares them: the two
// columns agreeing in MEANING (both "R16G16 float") is the in-run proof that the mapping is understood, and it
// is the evidence the guard's whitelist is written against.
void say_formats(const up_fields &f)
{
    static std::atomic<bool> said{false};
    if (said.exchange(true)) return;
    struct row { const char *what; unsigned long long h; unsigned decl; };
    const row rows[4] = { {"colour", f.color, 0u}, {"depth", f.depth, 0u}, {"mvec", f.mvec, 0u}, {"output", f.output, 0u} };
    const unsigned decl[4] = {0u, f.depth_format, f.mvec_format, 0u};   // colour/output formats are not read by this route
    char l[900];
    int used = snprintf(l, sizeof l, "[MGPU][R381] RESOURCE FORMATS (declared as FfxApiSurfaceFormat vs the resource's own DXGI_FORMAT):");
    for (int i = 0; i < 4 && used > 0 && (size_t)used < sizeof l; ++i)
    {
        unsigned dxgi = 0xFFFFFFFFu, w = 0, h = 0;
        if (rows[i].h != 0ull)
        {
            __try
            {
                const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource *>(rows[i].h)->GetDesc();
                dxgi = (unsigned)d.Format; w = (unsigned)d.Width; h = d.Height;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { dxgi = 0xFFFFFFFEu; }
        }
        if (rows[i].h == 0ull)
            used += snprintf(l + used, sizeof l - used, " %s=absent", rows[i].what);
        else if (decl[i] == 0u && (i == 0 || i == 3))
            used += snprintf(l + used, sizeof l - used, " %s=DXGI %u %ux%u (declared number not read by this route)",
                             rows[i].what, dxgi, w, h);
        else
            used += snprintf(l + used, sizeof l - used, " %s=%u (%s) vs DXGI %u %ux%u",
                             rows[i].what, decl[i], mgpu::altffx::surface_format_name(decl[i]), dxgi, w, h);
    }
    if (used > 0 && (size_t)used < sizeof l)
        snprintf(l + used, sizeof l - used, ". The guard judges the descriptor's numbering; the lanes judge the resource's.");
    mgpu::diag::info(l);
}

void say_unknown(const up_fields &f, mgpu::altffx::desc_check_id id, bool injected)
{
    char hex[129];
    static const char *digits = "0123456789abcdef";
    for (int i = 0; i < 64; ++i) { hex[i * 2] = digits[f.raw64[i] >> 4]; hex[i * 2 + 1] = digits[f.raw64[i] & 0xF]; }
    hex[128] = '\0';
    char l[720];
    snprintf(l, sizeof l,
             "[MGPU][R381] UNKNOWN FSR DESCRIPTOR VERSION (type=0x%08llX, hex=%s, check=%s%s): this frame is NOT "
             "published and nothing from it is handed to the vector or depth lane; the game's own FSR dispatch still "
             "runs, so the title is no poorer than without FfxHook. Said once per check.",
             (unsigned long long)TYPE_DISPATCH_UPSCALE, hex, mgpu::altffx::check_name(id),
             injected ? " (FfxDescTest=1 forced this one; bounded, the route publishes again after the budget)" : "");
    // A fault is an error (something we cannot name would otherwise have been transported); the injection is a
    // warning, because it is our own doing and says so.
    if (injected) mgpu::diag::warn(l); else mgpu::diag::error(l);
}

// ---- [LENS 2026-12-08] THE CAMERA THE TITLE ALREADY STATES, WIRED TO THE CONSUMER THAT WAS WAITING FOR IT ----
//
// The FFX descriptor carries cameraNear / cameraFar / cameraFovAngleVertical: the exact three scalars a frame
// generator needs, and the exact three OptiScaler forwards as "FSR.cameraNear / FSR.cameraFar /
// FSR.cameraFovAngleVertical" (inputs/FfxApi_Dx12.cpp). This route has parsed them since A1 and dropped them on
// the floor. Measured on KCD2 2026-12-07 23:29:16, with the descriptor in hand, the consumer's own line read
//     feed f=625 ... view=identity(no-camera) proj=identity(no-camera) | cam=absent
// i.e. frame generation was interpolating with no projection at all. That is what this publishes.
//
// The publisher and the consumer are NOT new: calibrator::publish_camera_external and gpu1_context's
// cam_build_proj (XMMatrixPerspectiveFovLH with the reference's inverted-depth near/far swap) are the same pair
// the legacy FSR2 route uses. This file computes no matrix and invents no number; it forwards four scalars.
//
// SAME KEY, SAME DEFAULT, SAME REASON AS THE LEGACY ROUTE - FsrPublishLens, off by default. The 2026-12-06
// rollback that made it off was about a projection built from CONFIGURED near/far, two guessed numbers, which
// ended three runs in DXGI_ERROR_DEVICE_HUNG during the arm. Here the rule is narrower than the legacy route's:
//   - near/far: the title's own pair when both are usable, else FsrCameraNear/Far, and 0 means NOT STATED;
//   - fov:      the title's when it is a plausible vertical fov, else FsrVerticalFov, else FsrHorizontalFov
//               through the frame's own aspect - and NOTHING after that.
// The legacy route ends its fov chain at "the reference's 60 degrees" because OptiScaler does; this one does not.
// A default fov is the same class of guess as a default near plane, and the consumer cannot tell the difference.
// With nothing stated and nothing configured, this publishes nothing and the feed line keeps saying cam=absent -
// which is an honest absence, not a silent 60 degrees.
//
// What is printed unconditionally (key or no key) is WHAT THE TITLE STATED. That is a measurement, and it is the
// only way to answer "does this title's descriptor actually carry a camera" without arming anything.
//
// [F4 2026-12-08] THE KEYS ARE READ IN init(), NOT HERE. They used to be function-local `static const`s, so the
// first upscale frame opened mgpu.ini on the game's render thread - the one place this route is otherwise
// careful never to do I/O (FfxMaskTest/FfxDescTest are read at install for exactly that reason).
// [F4] AND THE ONE-SHOT CANNOT LATCH A DEGENERATE FIRST FRAME. The old latch printed the first upscale frame
// whatever it saw; a title whose first dispatch carries near=0/0 (or render=0) then read usable=NO for the rest
// of the run while every later frame was fine. Now: the first frame is printed, the first USABLE tuple is
// printed again, and a change is printed once (rate-limited - a scope/zoom moves fov continuously).
bool  g_lens_on = false, g_lens_use_inputs = true;
float g_lens_cfg_near = 0.0f, g_lens_cfg_far = 0.0f, g_lens_cfg_vfov_deg = 0.0f, g_lens_cfg_hfov_deg = 0.0f;
void publish_lens(const up_fields &f, unsigned rw, unsigned rh, bool may_publish)
{
    float lens_near = 0.0f, lens_far = 0.0f, lens_fov = 0.0f;
    const char *nf_src = "nothing stated";
    const char *fov_src = "nothing stated";

    if (g_lens_use_inputs && f.cam_near > 0.0f && f.cam_far > f.cam_near)
    {
        lens_near = f.cam_near; lens_far = f.cam_far; nf_src = "the title";
    }
    else if (g_lens_cfg_near > 0.0f && g_lens_cfg_far > g_lens_cfg_near)
    {
        lens_near = g_lens_cfg_near; lens_far = g_lens_cfg_far; nf_src = "FsrCameraNear/Far";
    }

    if (g_lens_use_inputs && f.cam_fov_vertical > 0.01f && f.cam_fov_vertical < 3.2f)
    {
        lens_fov = f.cam_fov_vertical; fov_src = "the title";
    }
    else if (g_lens_cfg_vfov_deg > 0.0f)
    {
        lens_fov = g_lens_cfg_vfov_deg * 0.0174532925f; fov_src = "FsrVerticalFov";
    }
    else if (g_lens_cfg_hfov_deg > 0.0f && rw != 0u && rh != 0u)
    {
        const float h = g_lens_cfg_hfov_deg * 0.0174532925f;
        lens_fov = 2.0f * atanf(tanf(h * 0.5f) / ((float)rw / (float)rh));
        fov_src = "FsrHorizontalFov (through the frame's aspect)";
    }

    const bool complete = lens_near > 0.0f && lens_far > lens_near && lens_fov > 0.01f && rw != 0u && rh != 0u;

    // [F5 2026-12-08] WHAT THE fov NUMBER IMPLIES HORIZONTALLY. `cameraFovAngleVertical` is documented as a
    // vertical fov, but a title that puts its HORIZONTAL (or its engine's `fov` setting) in this field produces
    // exactly the same shape of number - nothing in the descriptor distinguishes them. Printing the implied
    // horizontal lets a reader compare it with the game's own FOV setting; the SUSPECT latch below fires only
    // for values no perspective camera has, because 71 deg vertical on a 16:9 frame (=> 100 deg horizontal) is
    // wide but legal, and calling it wrong without evidence is the kind of guess this project forbids.
    double implied_hdeg = 0.0;
    if (lens_fov > 0.01f && rw != 0u && rh != 0u)
        implied_hdeg = 2.0 * atan(tan((double)lens_fov * 0.5) * ((double)rw / (double)rh)) * 57.29577951;
    const bool fov_from_title = (fov_src[0] == 't');   // "the title"
    const bool fov_suspect = fov_from_title &&
                             (f.cam_fov_vertical > 1.5708f || f.cam_fov_vertical < 0.0873f);   // > 90 deg or < 5 deg

    const unsigned long long uf = g_n_upscale.load(std::memory_order_relaxed);
    static bool said_first = false, said_usable = false, said_suspect = false;
    static float last_near = 0.0f, last_far = 0.0f, last_fov = 0.0f;
    static unsigned last_rw = 0u, last_rh = 0u;
    static unsigned long long last_said_uf = 0ull;
    auto differs = [](float a, float b)
    {
        const float d = (a > b) ? (a - b) : (b - a);
        const float m = (a < 0.0f ? -a : a) + (b < 0.0f ? -b : b);
        return d > 1.0e-3f * (m > 1.0f ? m : 1.0f);
    };
    const bool changed = said_first && (differs(lens_near, last_near) || differs(lens_far, last_far) ||
                                        differs(lens_fov, last_fov) || rw != last_rw || rh != last_rh);
    const bool first = !said_first;
    const bool became_usable = !first && complete && !said_usable;
    if (first || became_usable || (changed && uf - last_said_uf >= 600ull))
    {
        // [F4] fovY is the value IN FORCE (the title's own when it is usable, else the configured one), because
        // that is what builds the projection; when the title DID state one and it was not usable, say what it
        // stated. The old line always printed the title's raw number, so a config fallback looked like the title's.
        char stated[110];
        stated[0] = '\0';
        if (!fov_from_title && f.cam_fov_vertical > 0.0f)
            snprintf(stated, sizeof stated, " (the title stated %.4f rad, not usable)",
                     (double)f.cam_fov_vertical);
        char l[880];
        snprintf(l, sizeof l,
                 "[MGPU][R381] FSR LENS %s: near=%.4f far=%.4f fovY=%.4f rad (%.2f deg)%s, render %ux%u | implies "
                 "hFOV=%.2f deg at aspect %.3f | usable=%s (near/far from %s, fov from %s) | FsrPublishLens=%d. "
                 "This is what the descriptor states (or the configured fallback) - printed whether or not the key "
                 "lets it be published.",
                 first ? "DECLARED at the title's upscale call"
                       : (became_usable ? "NOW USABLE (the first frames did not state a whole lens)" : "CHANGED"),
                 (double)lens_near, (double)lens_far, (double)lens_fov,
                 (double)lens_fov * 57.29577951, stated, rw, rh, implied_hdeg,
                 (rw != 0u && rh != 0u) ? (double)rw / (double)rh : 0.0,
                 complete ? "yes" : "NO", nf_src, fov_src, g_lens_on ? 1 : 0);
        mgpu::diag::info(l);
        said_first = true;
        if (complete) said_usable = true;
        last_near = lens_near; last_far = lens_far; last_fov = lens_fov; last_rw = rw; last_rh = rh;
        last_said_uf = uf;
    }
    if (fov_suspect && !said_suspect)
    {
        said_suspect = true;
        char l[520];
        snprintf(l, sizeof l,
                 "[MGPU][R381] FSR LENS fov SUSPECT: the descriptor states fovY=%.4f rad (%.2f deg), which implies a "
                 "%.2f deg horizontal at this frame's aspect - no perspective camera has that. Check whether this "
                 "field carries a horizontal or a diagonal fov (the game's own FOV setting is the reference), and "
                 "use FsrPublishLens=0 for an A/B if it does. Nothing was changed here.",
                 (double)f.cam_fov_vertical, (double)f.cam_fov_vertical * 57.29577951, implied_hdeg);
        mgpu::diag::warn(l);
    }

    if (!may_publish || !g_lens_on || !complete) return;

    mgpu::calibrator::cam c{};
    c.near_v = lens_near;
    c.far_v = lens_far;
    c.vfov = lens_fov;
    c.aspect = static_cast<float>(rw) / static_cast<float>(rh);
    c.lens_ok = true;
    c.basis_ok = false;   // no view basis here, and the consumer only needs one for the VIEW
    c.w2v_ok = false;
    c.v2c_ok = false;
    c.src = 3u;           // 3 = stated by the upscaler's own call (the legacy FSR2 route's source too)
    if (!mgpu::calibrator::publish_camera_external(c)) return;

    static std::atomic<bool> said_pub{false};
    if (!said_pub.exchange(true))
    {
        char l[420];
        snprintf(l, sizeof l,
                 "[MGPU][R381] FSR LENS PUBLISHED (FsrPublishLens=1): near=%.4f far=%.4f vfovY=%.4f rad aspect=%.4f, "
                 "src=3. The frame generator's cam_build_proj reads these; nothing here is derived or defaulted.",
                 (double)c.near_v, (double)c.far_v, (double)c.vfov, (double)c.aspect);
        mgpu::diag::info(l);
    }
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

    // [A3 2026-12-08] THE GUARD RUNS BEFORE ANYTHING LEAVES THIS FILE. A refused frame hands nothing to the
    // table and nothing to the lanes (see the block above descriptor_fault); the game's FSR dispatch still
    // runs, so a refusal costs a frame of guidance and never a frame of picture.
    // The formats line comes first: it is the evidence the guard's whitelist is written against, and it must
    // print on the frames the guard refuses too.
    say_formats(f);
    // [LENS 2026-12-08] the measurement half, before the guard: what the title stated about its camera is a
    // property of the descriptor, and the answer must be readable even on a frame the guard refuses.
    publish_lens(f, rw, rh, false);
    {
        const bool inject = g_desc_test_left.load(std::memory_order_relaxed) != 0u;
        if (inject) g_desc_test_left.fetch_sub(1u, std::memory_order_relaxed);
        const mgpu::altffx::desc_fields d = to_desc_fields(f, uw, uh);
        const mgpu::altffx::desc_check_id bad = mgpu::altffx::descriptor_fault(d, inject);
        if (bad != mgpu::altffx::dc_count)
        {
            g_n_desc_bad.fetch_add(1ull, std::memory_order_relaxed);
            bool say = false;
            if (!g_said_check[bad].exchange(true)) say = true;
            if (say) say_unknown(f, bad, inject);
            return;
        }
    }

    // [R2b 2026-12-08] A DEBUG VIEW IS NOT THE GAME'S FRAME. `ffxDispatchDescUpscale::flags` carries one defined
    // bit (DRAW_DEBUG_VIEW): the output is a visualisation of the upscaler's internals, not the picture. Until
    // this gate existed the flag was parsed and dropped, so a title with a debug view enabled would have had
    // that view transported, published as the contract and tagged for interpolation. Refused here, before the
    // masks, the camera effect and the table: the game still draws its own FSR frame, we simply hand nothing on.
    // Counted apart from desc-bad (this is not "a descriptor we cannot name") and named once.
    if ((f.dispatch_flags & UP_DISPATCH_DEBUG_VIEW) != 0u)
    {
        g_n_debug_view.fetch_add(1ull, std::memory_order_relaxed);
        static std::atomic<bool> said_dbg{false};
        if (!said_dbg.exchange(true))
        {
            char l[420];
            snprintf(l, sizeof l,
                     "[MGPU][R381] FSR DISPATCH DRAW_DEBUG_VIEW: the title asked the upscaler for its debug view "
                     "(flags=0x%X). The frame is NOT published and nothing from it is handed to the lanes - a "
                     "visualisation is not the game's picture. Counted apart from desc-bad; said once.",
                     (unsigned)f.dispatch_flags);
            mgpu::diag::warn(l);
        }
        return;
    }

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

    // [LENS 2026-12-08] the effect half, after the guard: only a descriptor we could name gets to hand the frame
    // generator a projection, and only when FsrPublishLens=1 asked for one.
    publish_lens(f, rw, rh, true);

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
        // [A2 2026-12-08] The create-time sizes are reconciled HERE, once, next to the dispatch that has to live
        // inside them: maxRender is a maximum the dispatch may sit under (dynamic resolution), maxUpscale is the
        // presentation size and a dispatch that exceeds it is the shape that would write past a buffer.
        const unsigned long long mr = g_create_max_render.load(std::memory_order_relaxed);
        const unsigned long long mu = g_create_max_upscale.load(std::memory_order_relaxed);
        const unsigned mr_w = (unsigned)(mr >> 32), mr_h = (unsigned)mr;
        const unsigned mu_w = (unsigned)(mu >> 32), mu_h = (unsigned)mu;
        const char *recon = "no create desc was intercepted, so there is nothing to reconcile against";
        if (mr != 0ull || mu != 0ull)
        {
            const bool render_fits = (mr_w == 0u) || (rw <= mr_w && rh <= mr_h);
            const bool upscale_is = (mu_w == 0u) || (uw == mu_w && uh == mu_h);
            recon = (render_fits && upscale_is) ? "consistent with the create desc"
                                               : "INCONSISTENT with the create desc (see the UPSCALE CREATE line)";
        }
        char l[860];
        snprintf(l, sizeof l,
                 "[MGPU][R381] FIRST FSR CONTRACT: color=0x%llx depth=0x%llx (format %u %s, state 0x%X) mvec=0x%llx (format %u %s, state 0x%X) "
                 "output=0x%llx | render %ux%u display %ux%u | vector scale %.3f,%.3f (to pixels) | jitter %.3f,%.3f | reset %u | "
                 "context flags %s0x%X | create said maxRender=%ux%u maxUpscale=%ux%u (%s). Published to the calibrator's "
                 "table; the vectors are copied with the declared state. (The two formats are FfxApiSurfaceFormat values, "
                 "the numbering the descriptor uses - see the RESOURCE FORMATS line.)",
                 color, depth, f.depth_format, mgpu::altffx::surface_format_name(f.depth_format), f.depth_state,
                 mvec, f.mvec_format, mgpu::altffx::surface_format_name(f.mvec_format), f.mvec_state, output, rw, rh, uw, uh,
                 (double)t.mv_scale_x, (double)t.mv_scale_y, (double)t.jitter_x, (double)t.jitter_y, t.reset,
                 have_cf ? "" : "NOT SEEN (the context was made before the hook) ", have_cf ? cf : 0u,
                 mr_w, mr_h, mu_w, mu_h, recon);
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

// ---- A2 (2026-12-08): WHAT THE TITLE DECLARES WHEN IT MAKES THE UPSCALE CONTEXT -------------------
//
// FSR 4 negotiates its API version at create time: the title puts ffxCreateContextDescUpscaleVersion
// (type 0x0001000b) somewhere in the pNext chain of the upscale create descriptor and states the upscaler
// version it was built against. Reading that word is the only way to know, at run time, WHICH layout the
// dispatch that follows will have - and because AMD's three headers we compiled (v1.1.3 / v2.1.0 / v2.4.0)
// lay the dispatch out identically, the answer today is always "the 432-byte one". The line still matters:
// it is the evidence for that claim on this machine, and the day a version shows up that is not in the table
// the guard in on_upscale is the thing that catches it.
//
// THREE HONEST OUTCOMES, and the log distinguishes them:
//   1. a version descriptor was found      -> print major.minor.patch and compare with this build's header
//   2. the chain was walked, none present  -> the title predates version negotiation (FSR <= 3.1.x era). This
//                                             is a fact about the title, not a failure of the reader.
//   3. no upscale create was seen at all   -> the context may predate the hook; we say so instead of implying
//                                             a version we never read.
struct create_scan
{
    unsigned long long flags = 0ull;
    unsigned max_rw = 0, max_rh = 0, max_uw = 0, max_uh = 0;
    unsigned version = 0u;            // 0 = no version descriptor in the chain
    unsigned links = 0u;              // how many pNext links were walked (0 = no chain)
    bool have_create = false;
    bool have_version = false;
    bool have_backend = false;
    bool chain_fault = false;
};

// Walk the pNext chain for the two descriptors this route cares about. Bounded (8 links) and SEH-guarded: a
// title that hands a broken chain must cost us one line, never a crash. Only 16-byte headers and the 4-byte
// version word are ever read out of it.
bool scan_create_chain(const void *first, create_scan &out)
{
    __try
    {
        const unsigned char *p = reinterpret_cast<const unsigned char *>(first);
        for (unsigned i = 0; i < 8u && p != nullptr; ++i)
        {
            uint64_t type = 0ull;
            memcpy(&type, p, sizeof type);
            out.links = i + 1u;
            if (type == TYPE_CREATE_UPSCALE_VERSION)
            {
                unsigned v = 0u;
                memcpy(&v, p + 16, sizeof v);
                out.version = v;
                out.have_version = true;
                break;   // the first one is the title's declaration; a second is not ours to interpret
            }
            if (type == TYPE_CREATE_BACKEND_DX12) out.have_backend = true;
            void *next = nullptr;
            memcpy(&next, p + 8, sizeof next);
            p = reinterpret_cast<const unsigned char *>(next);
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out.chain_fault = true;
        return false;
    }
}

const char *layout_for(unsigned version)
{
    if (version == 0u) return "layout_432 (no version stated: 3.1.x-era titles do not negotiate)";
    const unsigned mj = version >> 22, mn = (version >> 12) & 0x3FFu;
    if (mj == 3u) return "layout_432";
    if (mj == 4u && (mn == 0u || mn == 1u)) return "layout_432";
    return "layout_UNKNOWN (this build has verified 3.x and 4.0/4.1 only; the guard in on_upscale decides what is published)";
}

// The two one-shot lines. They are printed from the create hook, i.e. from the game's own thread, exactly
// where the declaration is made - not derived later from the dispatches.
void say_create(const create_scan &cs)
{
    static std::atomic<unsigned> logged_version{0xFFFFFFFFu};
    if (!cs.have_create) return;

    if (logged_version.load(std::memory_order_relaxed) != cs.version)
    {
        logged_version.store(cs.version, std::memory_order_relaxed);
        char l[900];
        if (cs.have_version)
        {
            const unsigned mj = cs.version >> 22, mn = (cs.version >> 12) & 0x3FFu, pt = cs.version & 0xFFFu;
            snprintf(l, sizeof l,
                     "[MGPU][R381] UPSCALER VERSION: the title requested %u.%u.%u (0x%08X) via type 0x0001000B at "
                     "pNext link %u of %u. This build was compiled against FFX_UPSCALER_VERSION=0x%08X (%u.%u.%u, %s). "
                     "Same major version = the dispatch layout this reader trusts is the one the title writes.",
                     mj, mn, pt, cs.version, cs.links, cs.links,
                     MGPU_FFX_UPSCALER_VERSION, MGPU_FFX_UPSCALER_VERSION >> 22,
                     (MGPU_FFX_UPSCALER_VERSION >> 12) & 0x3FFu, MGPU_FFX_UPSCALER_VERSION & 0xFFFu,
                     MGPU_FFX_VERSION_WHY);
        }
        else
        {
            snprintf(l, sizeof l,
                     "[MGPU][R381] UPSCALER VERSION: the title sends no version descriptor (type 0x0001000B) - "
                     "%u pNext link(s) walked, none of them a version%s. That is what a title built against FSR 3.1.x "
                     "does: AMD's v1.1.3 header has no such descriptor at all (proved by compiling it, "
                     "90_archive/ffx_sdk_probe). The dispatch layout is the same 432 bytes either way, so the route "
                     "stays armed and this is said once.",
                     cs.links, cs.chain_fault ? " (the chain walk faulted)" : "");
        }
        mgpu::diag::info(l);

        snprintf(l, sizeof l,
                 "[MGPU][R381] version table: 3.x -> %s | 4.0.x -> %s | 4.1.x -> %s | this title -> %s. "
                 "Evidence: AMD headers v1.1.3 (3.1.x), v2.1.0 (4.0.3) and the pinned v2.4.0 (4.1.2) compiled to the "
                 "same offsets; the 10 static_asserts in this file fail the build if that stops being true.",
                 layout_for((3u << 22) | (1u << 12)), layout_for((4u << 22) | (0u << 12)),
                 layout_for(MGPU_FFX_UPSCALER_VERSION), layout_for(cs.version));
        mgpu::diag::info(l);
    }

    static std::atomic<bool> said_create{false};
    if (!said_create.exchange(true))
    {
        char l[520];
        snprintf(l, sizeof l,
                 "[MGPU][R381] UPSCALE CREATE: flags=0x%llX maxRender=%ux%u maxUpscale=%ux%u | version desc %s | "
                 "DX12 backend desc %s | %u pNext link(s) walked. These are the sizes the title says it will run at; "
                 "a dispatch that EXCEEDS either is refused by the A3 guard (render-exceeds-create / "
                 "upscale-exceeds-create), a dispatch below them is legal (dynamic resolution).",
                 cs.flags, cs.max_rw, cs.max_rh, cs.max_uw, cs.max_uh,
                 cs.have_version ? "present (0x0001000B)" : "absent",
                 cs.have_backend ? "present (0x2)" : "NOT SEEN", cs.links);
        mgpu::diag::info(l);
    }
}

uint32_t det_create(void **context, void *desc, const void *memCb)
{
    if (!own_call(_ReturnAddress()) && desc != nullptr)
    {
#if defined(MGPU_FFX_API) && MGPU_FFX_API
        // The whole fixed prefix is copied now (header + flags + both max sizes = 48 bytes): A2 needs the sizes,
        // and A3 checks each dispatch against them. Nothing beyond the struct is ever touched.
        ffxCreateContextDescUpscale c{};
        if (copy_bytes(desc, reinterpret_cast<unsigned char *>(&c), sizeof c) && c.header.type == TYPE_CREATE_UPSCALE)
        {
            g_create_flags.store(c.flags, std::memory_order_relaxed);
            g_create_max_render.store(((unsigned long long)c.maxRenderSize.width << 32) | c.maxRenderSize.height,
                                      std::memory_order_relaxed);
            g_create_max_upscale.store(((unsigned long long)c.maxUpscaleSize.width << 32) | c.maxUpscaleSize.height,
                                       std::memory_order_relaxed);
            create_scan cs{};
            cs.have_create = true;
            cs.flags = (unsigned long long)c.flags;
            cs.max_rw = c.maxRenderSize.width; cs.max_rh = c.maxRenderSize.height;
            cs.max_uw = c.maxUpscaleSize.width; cs.max_uh = c.maxUpscaleSize.height;
            scan_create_chain(c.header.pNext, cs);
            say_create(cs);
        }
#else
        unsigned char h[48];
        if (copy_bytes(desc, h, sizeof h) && rd<uint64_t>(h, 0) == TYPE_CREATE_UPSCALE)
        {
            g_create_flags.store(rd<uint32_t>(h, C_FLAGS), std::memory_order_relaxed);
            g_create_max_render.store(((unsigned long long)rd<uint32_t>(h, C_MAXRENDER) << 32) | rd<uint32_t>(h, C_MAXRENDER + 4),
                                      std::memory_order_relaxed);
            g_create_max_upscale.store(((unsigned long long)rd<uint32_t>(h, C_MAXUPSCALE) << 32) | rd<uint32_t>(h, C_MAXUPSCALE + 4),
                                       std::memory_order_relaxed);
            create_scan cs{};
            cs.have_create = true;
            cs.flags = rd<uint32_t>(h, C_FLAGS);
            cs.max_rw = rd<uint32_t>(h, C_MAXRENDER); cs.max_rh = rd<uint32_t>(h, C_MAXRENDER + 4);
            cs.max_uw = rd<uint32_t>(h, C_MAXUPSCALE); cs.max_uh = rd<uint32_t>(h, C_MAXUPSCALE + 4);
            void *pnext = rd<void *>(h, 8);
            scan_create_chain(pnext, cs);
            say_create(cs);
        }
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
    // [A1 2026-12-08] It now also carries the header's OWN upscaler version and the resource size taken from
    // the header (not a literal). The pair "which header" + "which version that header says it is" is what
    // makes the A2 line below comparable against a title's declared version.
    g_mask_test.store(ini_int("FfxMaskTest", 0) != 0, std::memory_order_relaxed);
    g_desc_test.store(ini_int("FfxDescTest", 0) != 0, std::memory_order_relaxed);
    {
        // [F1b 2026-12-08] the injection's size, read here with the switch. Absent = 1 frame, which is what
        // "show the alarm" needs; anything above it is a deliberate stress run and says so in the log.
        int dn = ini_int("FfxDescTestCount", 1);
        if (dn < 0) dn = 0;
        if (dn > 1000000) dn = 1000000;
        g_desc_test_n = g_desc_test.load(std::memory_order_relaxed) ? (unsigned)dn : 0u;
        g_desc_test_left.store(g_desc_test_n, std::memory_order_relaxed);
    }
    // [F4 2026-12-08] the lens keys, here with the switches (they used to be function-local statics in
    // publish_lens, i.e. a file read on the game's render thread at the first upscale frame).
    g_lens_on = (ini_int("FsrPublishLens", 0) == 1);
    g_lens_use_inputs = (ini_int("FsrUseFsrInputValues", 1) != 0);
    g_lens_cfg_near = ini_float("FsrCameraNear", 0.0f);     // 0 = NOT STATED, not a guess
    g_lens_cfg_far = ini_float("FsrCameraFar", 0.0f);
    g_lens_cfg_vfov_deg = ini_float("FsrVerticalFov", 0.0f);
    g_lens_cfg_hfov_deg = ini_float("FsrHorizontalFov", 0.0f);
    {
        char l[640];
        snprintf(l, sizeof l,
                 "[MGPU][R381] F1 descriptor parser: %s; sizeof(dispatch)=%u bytes; sizeof(resource)=%u; "
                 "FFX_UPSCALER_VERSION=0x%08X (%u.%u.%u, %s); the guide size gate is %s; the descriptor sanity guard "
                 "is %s.",
                 MGPU_FFX_PARSER, MGPU_FFX_DESC_BYTES, MGPU_FFX_RESOURCE_BYTES,
                 MGPU_FFX_UPSCALER_VERSION, MGPU_FFX_UPSCALER_VERSION >> 22, (MGPU_FFX_UPSCALER_VERSION >> 12) & 0x3FFu,
                 MGPU_FFX_UPSCALER_VERSION & 0xFFFu, MGPU_FFX_VERSION_WHY,
                 g_mask_test.load(std::memory_order_relaxed) ? "FORCED TO REJECT (FfxMaskTest=1)" : "live",
                 g_desc_test.load(std::memory_order_relaxed) ? "INJECTING: the first N upscale frame(s) refused (FfxDescTest=1)" : "live");
        mgpu::diag::info(l);
        if (g_desc_test.load(std::memory_order_relaxed))
        {
            char li[360];
            snprintf(li, sizeof li, "[MGPU][R381] FfxDescTest=1: %u upscale frame(s) will be refused (check=injected), "
                     "then the route publishes normally. This is bounded on purpose: a session that never publishes a "
                     "contract reads as a title with no contract, and that is not a property of the title (2026-12-08).",
                     g_desc_test_n);
            mgpu::diag::info(li);
        }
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
             "left to DLSS %llu | state not mapped %llu | read faults %llu | the bridge's own calls %llu | "
             "descriptor refused %llu | draw-debug-view refused %llu.",
             g_n_dispatch.load(std::memory_order_relaxed), g_n_upscale.load(std::memory_order_relaxed),
             g_n_published.load(std::memory_order_relaxed), g_n_yield.load(std::memory_order_relaxed),
             g_n_state.load(std::memory_order_relaxed), g_n_fault.load(std::memory_order_relaxed), g_n_own.load(std::memory_order_relaxed),
             g_n_desc_bad.load(std::memory_order_relaxed), g_n_debug_view.load(std::memory_order_relaxed));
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
    // [F1b 2026-12-08] the injection is bounded now, so the suffix must say where it is (left of N), not
    // "every frame refused" - that sentence was true of the old switch and is false of this one.
    char dt[132];
    dt[0] = '\0';
    if (g_desc_test.load(std::memory_order_relaxed))
        snprintf(dt, sizeof dt, " (FfxDescTest=1: %u of %u injected refusal(s) left)",
                 g_desc_test_left.load(std::memory_order_relaxed), g_desc_test_n);
    char l[860];
    snprintf(l, sizeof l,
             "[MGPU][R381] FSR COUNTERS: dispatch=%llu | upscale=%llu | published=%llu | yielded=%llu (fg=%llu scene=%llu) | "
             "state-unmapped=%llu | fault=%llu | own=%llu | last-upscale-at-dispatch=%llu (%llu dispatch ago) | "
             "scene_captures=%llu | fg_captures=%llu | scene_nonfg=%llu | game_fg_active=%d | masks bound=%llu rejected=%llu | "
             "desc-bad=%llu | debug-view=%llu%s",
             d, g_n_upscale.load(std::memory_order_relaxed), g_n_published.load(std::memory_order_relaxed),
             g_n_yield.load(std::memory_order_relaxed), g_n_yield_fg.load(std::memory_order_relaxed),
             g_n_yield_scene.load(std::memory_order_relaxed), g_n_state.load(std::memory_order_relaxed),
             g_n_fault.load(std::memory_order_relaxed), g_n_own.load(std::memory_order_relaxed),
             lu, (d >= lu) ? (d - lu) : 0ull, mgpu::calibrator::scene_captures(),
             mgpu::calibrator::fg_captures(), scene_caps(),
             mgpu::calibrator::game_fg_active() ? 1 : 0,
             g_n_mask_bound.load(std::memory_order_relaxed), g_n_mask_rejected.load(std::memory_order_relaxed),
             g_n_desc_bad.load(std::memory_order_relaxed), g_n_debug_view.load(std::memory_order_relaxed), dt);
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
