// MGPU Bridge - XeSS-FG handover, port of the 0.5.1 reference sequence.
//
// Scope of this file, deliberately small:
//   gate (5 steps)  +  handover arm/disarm  +  nothing else.
// No tap, no pacing, no unlock, no tag_frame yet. Tags belong to the 2b-2 arm
// (`enable_generation=true`); the 2b-1 arm that runs first never calls them.
#include <windows.h>
#include <intrin.h>   // [PORT R499] _ReturnAddress() - the caller RVA is how the burst loop is identified
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <atomic>

#include "xess_fg.hpp"
#include "diag.hpp"
#include "mgpu_ini_parser.hpp"
#include "fg_instr.hpp"   // [AUTO-XFG 2026-12-01] refresh_period_ms(): the other half of the auto pick

#include "../third_party/xess_fg/xefg_swapchain.h"
#include "../third_party/xess_fg/xefg_swapchain_d3d12.h"
#include "../third_party/xess_fg/xefg_swapchain_debug.h"
#include "../third_party/xess_fg/xell.h"
#include "../third_party/xess_fg/xell_d3d12.h"

namespace mgpu::xess_fg
{
namespace
{
std::atomic<bool> g_active{false};   // the gate is running or has passed
std::atomic<bool> g_passed{false};   // all five steps said yes

HMODULE g_fg_lib   = nullptr;        // libxess_fg.dll
HMODULE g_xell_lib = nullptr;        // libxell.dll

xefg_swapchain_handle_t g_ctx  = nullptr;
xell_context_handle_t   g_xell = nullptr;   // the proxy will not initialize without one

unsigned           g_frames_req  = 1;       // XeFGFrames, 1..7
// [AUTO-XFG 2026-12-01] NO XeFGFrames KEY = "PICK IT FOR ME". See auto_tune().
bool               g_frames_auto = false;
int                g_unlock_arm  = 0;       // XeFGUnlock: 0 off / 1 verify only / 2 U5 only / 3 all five
int                g_unlock_n    = 5;       // XeFGMaxInterp: ceiling baked into the immediates (5 = 6x, the table's last)
// [KEYS 2026-12-01] the only two numbers in this file that were picked against a measurement on this
// machine. Both keep their old value as the default, so a run without the keys behaves exactly as the
// run before them; they exist so the next title can move them without a rebuild.
float              g_scene_thresh  = 0.7f;   // XeFGSceneThreshold: the guide's 0.7 default (S:434-446)
unsigned           g_gap_floor_ms  = 100u;   // XeFGGapResetMs: floor of the gap-reset trigger (0 = off)
int                g_unlock_ok   = 0;       // sites verified-and-in-effect this arm
// [GUIDE 2026-12-01] The one-way `g_unlock_poisoned` latch that stood here is GONE. It was set by the page
// preflight and read by nobody, so it documented a policy the code did not implement. The policy itself is real
// and now lives where it acts: a site that fails its preflight stops the whole run (the `break` below), and the
// functional check after GATE 4/5 reverts every site that failed to move the ceiling.
// [GUIDE 2026-12-01] g_real_only (XeFGRealOnly) is GONE with the skip block it armed.
// [GUIDE 2026-12-01] XeFGSlotFault / XeFGFault are gone: both were gauge self-tests that injected a condition to
// watch a checker speak (a forced slot distance of 0, and DEPTH tagged at half size). They had to be switched off
// by hand, one of them shipped ON, and neither told us anything the clean arms did not. A checker is trusted
// because its clean run is clean, not because it was once made to shout.
int                g_sched_on    = 0;       // [PORT R500] XeFGSched: the provider's own per-frame burst scheduler
// [SRCUP 2026-11-30] XeFGPeriod: WHICH interval is published as const.frameRenderTime.
//   0 = the tag interval  - what every arm before this one used. It is measured in OUR present loop, so it
//       contains whatever that loop did; arm A proved that costs 10 ms of published period when the loop waits.
//   1 = the interval between GAME frames, stamped on the game's own render thread, which our present loop
//       cannot delay. This is the "measure upstream" the 06:16 handoff asked for, applied to the consumer that
//       actually reads the number (the provider's constant block), not to a CPU pacer we no longer have.
// The default stays 0: a new behaviour must never be the one that ships unmeasured.
// [GUIDE 2026-12-01] g_src_period_mode (XeFGPeriod) is GONE: frameRenderTime is always the tag interval.
// [GUIDE 2026-12-01] `g_slot_fault_on` (XeFGSlotFault) is GONE - see the tombstone further down: it was a gauge
// self-test that injected a fake slot distance, and it shipped ON in mgpu.ini.
bool               g_gen_want    = false;   // XeFGGen=1: ask the provider to interpolate
unsigned           g_inverted    = 0;       // XeFGInverted
// [GUIDE 2026-12-01] g_fg_hudless is gone with the tag and the publish that used it.
int                g_fg_debug    = -1;      // XeFGDebug: 0..2 = that SDK debug feature, -1 = off
// [LIBLOG 2026-11-30] XeFGLibLog: the SDK logging level, in the SDK's own enum (0 DEBUG, 1 INFO, 2 WARNING,
// 3 ERROR). Absent = 2, which is exactly the literal this file used before the key existed.
int                g_fg_liblog   = 2;
// [GUIDE 2026-12-01] `g_fg_fault` (XeFGFault) is GONE: it tagged DEPTH at half its real size to make the library
// complain once. Same class as the slot fault above, and the clean arms say more than the injected one did.
// [XELL 2026-11-30] XeLLMarkers: 1 (default) supplies the six "required" latency markers per presented frame,
// 0 leaves the old behaviour (none). Measured before this key existed: xellAddMarkerFailed 2,228 times in 95 s,
// every one XELL_RESULT_ERROR_INVALID_ARGUMENT, never a success. 0 exists so the arm can be reverted without a build.
int                g_xell_markers = 1;
// [XELL 2026-11-30] XeLLSleep: 1 makes xell_frame_begin call xellSleep - the ONLY XeLL call here that can
// BLOCK, and therefore the one that is off by default. The marker fix does not need it.
int                g_xell_sleep_on = 0;
// [SCENE 2026-11-30] the library's own scene-change notice, seen in its logging callback. A COUNTER, not a flag:
// the 05:00 arm showed the library announcing two cuts 8 ms apart and a boolean collapsing them into one reset,
// which costs one frame of history for no reason. One is consumed per tag, so two notices are two resets.
// [GUIDE 2026-12-01] g_scene_pending (one forced reset per library-log notice) is GONE: see the log-callback
// tombstone. The guide's control for the same thing is SetSceneChangeThreshold, called at the arm.
// [RESET 2026-11-30] the pending reason for the next tag, and one counter per name so a run can be summarised.
std::atomic<unsigned> g_reset_reason{0u};
std::atomic<unsigned long long> g_reset_n[RESET_COUNT];
// [R3-1 2026-12-01] HOW MANY TIMES THE GAP TRIGGER FIRED. Its own counter, not folded into g_reset_n[],
// because "the guide's obligation was met N times" and "the provider asked for a reset N times" are two
// different facts and the run summary has to be able to say which happened without re-reading lines.
static std::atomic<unsigned long long> g_gap_resets{0ull};

const char *reset_name_impl(unsigned reason)
{
    switch (reason)
    {
    case RESET_ARM:        return "arm";
    case RESET_GAP:        return "gap";
    case RESET_SCENE_LIB:  return "scene-lib";
    case RESET_PROVIDER:   return "provider";
    default:               return "none";
    }
}
void reset_note_impl(unsigned reason)
{
    if (reason < (unsigned)RESET_COUNT) g_reset_reason.store(reason, std::memory_order_release);
}
unsigned long long reset_count_impl(unsigned reason)
{
    return (reason < (unsigned)RESET_COUNT) ? g_reset_n[reason].load(std::memory_order_relaxed) : 0ull;
}
// [GUIDE 2026-12-01] g_scene_seen (the count of library-log scene notices) is GONE with the parser that fed it.
// [GUIDE 2026-12-01] the HUD-less handle the tag site used to read is gone with the tag itself.
unsigned long long g_max_interp  = 0;
unsigned long long g_desc_count  = 0;
unsigned long long g_buf_heap    = 0;
unsigned long long g_tex_heap    = 0;
unsigned long long g_const_size  = 0;
unsigned           g_w = 0, g_h = 0;

// ---- the exports, by pointer (the same by-pointer rule as every other seam:
// nothing is linked, a missing export is a logged refusal, not a load failure) ----
typedef xefg_swapchain_result_t (*pfn_efg_get_version)(xefg_swapchain_version_t *);
typedef xefg_swapchain_result_t (*pfn_efg_create_ctx)(ID3D12Device *, xefg_swapchain_handle_t *);
typedef xefg_swapchain_result_t (*pfn_efg_props)(xefg_swapchain_handle_t,
                                                 const xefg_swapchain_d3d12_init_params_t *,
                                                 uint32_t, uint32_t, DXGI_FORMAT,
                                                 xefg_swapchain_properties_t *);
typedef xefg_swapchain_result_t (*pfn_efg_build)(xefg_swapchain_handle_t, ID3D12PipelineLibrary *,
                                                 uint8_t, uint32_t);
typedef xefg_swapchain_result_t (*pfn_efg_pipe_status)(xefg_swapchain_handle_t);
typedef xefg_swapchain_result_t (*pfn_efg_destroy)(xefg_swapchain_handle_t);
typedef xefg_swapchain_result_t (*pfn_efg_init_sc)(xefg_swapchain_handle_t, ID3D12CommandQueue *,
                                                   const xefg_swapchain_d3d12_init_params_t *);
typedef xefg_swapchain_result_t (*pfn_efg_get_sc_ptr)(xefg_swapchain_handle_t, REFIID, void **);
typedef xefg_swapchain_result_t (*pfn_efg_set_enabled)(xefg_swapchain_handle_t, uint32_t);
typedef xefg_swapchain_result_t (*pfn_efg_last_status)(xefg_swapchain_handle_t, xefg_swapchain_present_status_t *);
typedef xefg_swapchain_result_t (*pfn_efg_tag_res)(xefg_swapchain_handle_t, ID3D12CommandList *,
                                                   uint32_t, const xefg_swapchain_d3d12_resource_data_t *);
typedef xefg_swapchain_result_t (*pfn_efg_tag_const)(xefg_swapchain_handle_t, uint32_t,
                                                     const xefg_swapchain_frame_constant_data_t *);
typedef xefg_swapchain_result_t (*pfn_efg_set_pid)(xefg_swapchain_handle_t, uint32_t);
// [HOT 2026-11-29] the live multiplier: init only sets the STARTING count, this sets the one in
// use (0.5.1 R497 did the same). Absent in old SDKs - then the panel's multiplier is next-launch.
typedef xefg_swapchain_result_t (*pfn_efg_set_num)(xefg_swapchain_handle_t, uint32_t);
// [GUIDE 2026-12-01] The scene-change threshold is part of the SDK's documented surface (S:434-446, default 0.7)
// and we resolve it now instead of guessing an equivalent from the library's log text.
typedef xefg_swapchain_result_t (*pfn_efg_scene_thresh)(xefg_swapchain_handle_t, float);
typedef xefg_swapchain_result_t (*pfn_efg_set_latency)(xefg_swapchain_handle_t, void *);
// [R442 2026-12-01] THE ONE SDK ENTRY THE HEADER NAMES AS REQUIRED AND THIS MODULE NEVER CALLED.
// xefg_swapchain_d3d12.h:258-272, verbatim: "Informs the XeSS-FG swap chain library of the descriptor
// heap to use during frame generation. This API needs to be called before presenting a frame. The
// descriptor heap must be a D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV."
// Until now the module resolved 17 of the 23 exported entry points; this was the only one of the
// missing five whose doc comment carries "needs to be called". The library therefore had no heap to
// program interpolation into and had to fall back to its own storage - which is the one difference
// from the documented path that could show up inside our Present call.
typedef xefg_swapchain_result_t (*pfn_efg_set_log)(xefg_swapchain_handle_t,
                                                   xefg_swapchain_logging_level_t,
                                                   xefg_swapchain_app_log_callback_t, void *);

typedef xell_result_t (*pfn_xell_get_version)(xell_version_t *);
typedef xell_result_t (*pfn_xell_create_ctx)(ID3D12Device *, xell_context_handle_t *);
typedef xell_result_t (*pfn_xell_destroy_ctx)(xell_context_handle_t);
typedef xell_result_t (*pfn_xell_sleep_mode)(xell_context_handle_t, const xell_sleep_params_t *);
// [XELL 2026-11-30] THE TWO CALLS WE NEVER MADE, AND THE 2,228 FAILURES THEY COST.
// The ETW provider recorded `xellAddMarkerFailed` 2,228 times = 2.00 per present, every one a
// XELL_RESULT_ERROR_INVALID_ARGUMENT (-4), never a success. xell.h:74-79 marks six markers "required"
// (SIMULATION / RENDERSUBMIT / PRESENT, START and END) and we supplied none of them: only
// CreateContext, GetVersion, SetSleepMode and DestroyContext were ever resolved. Magpie's XeFG presenter
// (XeSSFGPresenter.cpp:845-1079) is the reference for the order, and it is the order used here.
typedef xell_result_t (*pfn_xell_add_marker)(xell_context_handle_t, uint32_t, xell_latency_marker_type_t);
typedef xell_result_t (*pfn_xell_sleep)(xell_context_handle_t, uint32_t);

pfn_efg_get_version   efg_get_version   = nullptr;
pfn_efg_create_ctx    efg_create_ctx    = nullptr;
pfn_efg_props         efg_props         = nullptr;
pfn_efg_build         efg_build         = nullptr;
pfn_efg_pipe_status   efg_pipe_status   = nullptr;
pfn_efg_destroy       efg_destroy       = nullptr;
pfn_efg_init_sc       efg_init_sc       = nullptr;
pfn_efg_get_sc_ptr    efg_get_sc_ptr    = nullptr;
pfn_efg_set_enabled   efg_set_enabled   = nullptr;
pfn_efg_last_status   efg_last_status   = nullptr;
pfn_efg_tag_res       efg_tag_res       = nullptr;
pfn_efg_tag_const     efg_tag_const     = nullptr;
pfn_efg_set_pid       efg_set_pid       = nullptr;
pfn_efg_set_num       efg_set_num       = nullptr;
pfn_efg_scene_thresh  efg_scene_thresh  = nullptr;
pfn_efg_set_latency   efg_set_latency   = nullptr;
pfn_efg_set_log       efg_set_log       = nullptr;
// [DBG 2026-11-29 15:0x] the SDK's own debug features (xefg_swapchain_debug.h): 0 = show only interpolated
// frames, 1 = tag interpolated frames in the corners, 2 = black instead of a skipped interpolation.
typedef xefg_swapchain_result_t (*pfn_efg_debug)(xefg_swapchain_handle_t, xefg_swapchain_debug_feature_t, uint32_t, void *);
// [RETVAL 2026-11-30] THE GUIDE'S RULE, IN ONE PLACE: SUCCESS IS `int(r) >= 0`, NOT `r == 0`.
//
// Guide L1110-1136 splits the codes three ways - Success = SUCCESS (zero), Warnings = POSITIVE values
// "not a failure", Errors = NEGATIVE - and gives the release-build test verbatim:
//     bool Succeeded(xefg_swapchain_result_t result) { return static_cast<int>(result) >= 0; }
// It also says out loud the one case this project must not mistake for a fault: "It is expected for
// xefgSwapChainGetLastPresentStatus to report warnings after history resets or the swap chain resolution
// changes, all other warnings deserve a second look."
//
// Every call in this file used to test `!= SUCCESS`, so a warning was indistinguishable from a failure: the
// context could be refused, a tag counted failed, and the present status thrown away - all for a code the
// guide calls "not a failure". OptiScaler (XeFG_Dx12.cpp) and Magpie write the same `!= SUCCESS` test; the
// guide is the authority and the references are evidence, not the other way round (this project's P14).
//
// The accounting is deliberately NOT silent. A warning is not a failure, but it is not nothing either, so the
// first few are named and counted, and a running total is printed every 2048 calls - which at ~240 calls/s is
// roughly every 8 seconds. On a healthy run both counts stay at zero, and that zero is now something the log
// states rather than something the reader has to assume.
std::atomic<unsigned long long> g_efg_calls{ 0ull }, g_efg_warns{ 0ull }, g_efg_errs{ 0ull }, g_efg_warn_said{ 0ull };
bool efg_ok(xefg_swapchain_result_t r, const char *call)
{
    const unsigned long long n = g_efg_calls.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
    const int v = (int)r;
    if (v < 0) { g_efg_errs.fetch_add(1ull, std::memory_order_relaxed); return false; }
    if (v > 0)
    {
        g_efg_warns.fetch_add(1ull, std::memory_order_relaxed);
        if (g_efg_warn_said.fetch_add(1ull, std::memory_order_relaxed) < 8ull)
        {
            char lw[320];
            snprintf(lw, sizeof lw, "[MGPU][XFG][RETVAL] %s returned %d - a WARNING, not a failure (guide L1110-1136). "
                     "Treated as success; recorded here because 'not a failure' is not 'nothing to see'.",
                     call ? call : "?", v);
            diag::warn(lw);
        }
    }
    if ((n % 2048ull) == 0ull)
    {
        char ls[300];
        snprintf(ls, sizeof ls, "[MGPU][XFG][RETVAL] provider calls: %llu | warnings %llu | errors %llu | distinct "
                 "warning sites reported %llu. Success is int(result) >= 0, so this warning count is the one "
                 "this project could not see before 2026-11-30.",
                 n, g_efg_warns.load(std::memory_order_relaxed), g_efg_errs.load(std::memory_order_relaxed),
                 g_efg_warn_said.load(std::memory_order_relaxed));
        diag::info(ls);
    }
    return true;
}

pfn_efg_debug         efg_debug         = nullptr;
pfn_xell_get_version  xell_get_version  = nullptr;
pfn_xell_create_ctx   xell_create_ctx   = nullptr;
pfn_xell_destroy_ctx  xell_destroy_ctx  = nullptr;
pfn_xell_sleep_mode   xell_sleep_mode   = nullptr;
pfn_xell_add_marker   xell_add_marker   = nullptr;
pfn_xell_sleep        xell_sleep_now    = nullptr;

// Intel's own log stream. WARNING and above, hard 40-line budget: the first
// lines are the diagnosis, and an unbounded Intel stream inside our log would
// bury every line we wrote it for. The message pointer is only valid inside
// the call (SDK), so it is copied.
std::atomic<unsigned> g_xelog_n{0};
void efg_log_trampoline(const char *message, xefg_swapchain_logging_level_t level, void * /*ud*/)
{
    if (message == nullptr) return;
    const unsigned n = g_xelog_n.fetch_add(1, std::memory_order_relaxed);
    // [LIBLOG 2026-11-30] the budget follows the level: a DEBUG arm is asked to produce evidence, and 40 lines of
    // it cannot cover a session. WARNING/ERROR keep the old 40, which is what the shipped default logs at.
    const unsigned cap = (g_fg_liblog <= 1) ? 600u : 40u;
    if (n >= cap) return;
    char l[512];
    snprintf(l, sizeof l, "[MGPU][XFG][LIB] %s%s",
             (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR) ? "E " :
             (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING) ? "W " :
             (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO) ? "I " : "D ", message);
    if (n == cap - 1u)
    {
        char cl[160];
        snprintf(cl, sizeof cl, "[MGPU][XFG][LIB] (last line of the %u-line budget; further Intel logs dropped)", cap);
        diag::info(cl);
    }
    // [GUIDE 2026-12-01] THE LIBRARY-LOG PARSER IS DELETED. It watched for the string "Scene change" and spent
    // one forced resetHistory per notice. Measured across every arm today: `scene changes taken from the
    // library=0` in all of them - the notice never arrived, so the mechanism never fired, and it depended on a
    // log TEXT that the library is free to reword. The guide exposes the same control as an API instead
    // (S:434-446, xefgSwapChainSetSceneChangeThreshold, default 0.7), which this file now calls at the arm.
    diag::info(l);
}

// ---- handover state: armed on the bridge/present thread, read by the present thread ----
std::atomic<bool> g_ho_key{false};      // XeFGHandover=1 was read at arm
std::atomic<bool> g_ho_live{false};     // the proxy chain is what presents now
bool              g_ho_lost  = false;   // the app chain was consumed and nothing came back
bool              g_ho_ctx_pending = false;   // destroy deferred until the proxy is gone
IDXGISwapChain   *g_ho_chain = nullptr; // module reference to the proxy, released at disarm
// R442: the device the context was created on (borrowed - gpu1_context owns it and outlives this
// module). [GUIDE 2026-12-01] The borrowed device pointer and the heap that hung off it are GONE with the R442
// descriptor-heap attempt - the library manages its own storage, which is what it has always done here.
// Tag bookkeeping, copied from the reference tree. Intel's present ids must be
// consecutive, so the tag interface runs on its own counter - the seal number is
// not consecutive by design (backpressure skips frames) and a gap answers
// FRAMES_ID_MISMATCH (=4) and drops that frame to 1x.
uint32_t           g_ho_seq        = 0u;
unsigned long long g_ho_tags       = 0ull;
unsigned long long g_ho_tag_fails  = 0ull;
unsigned long long g_ho_nov        = 0ull;   // tags that carried NO motion vector
unsigned long long g_ho_stale      = 0ull;   // [S4 2026-11-29] frames NOT tagged: guides not refreshed
unsigned long long g_ho_carried    = 0ull;   // tagged presents whose guides were carried (age >= 1)
unsigned           g_ho_2x         = 0u;
unsigned           g_ho_1x         = 0u;
uint32_t           g_ho_last_tag_id = 0u;
// [S4 2026-11-29] See tag_frame: a guide that was not recorded since the previous
// present belongs to an older frame (the consume path did not deliver this frame's
// depth/vectors - a menu, a cut, a loading stall). Interpolating it moves the picture
// by the PREVIOUS frame's motion. The gate below is "one real frame -> at most one
// tag", the same turnstile the 0.5.1 tap uses for its pairs.
unsigned long long g_ho_seen_depth = 0ull;   // guide counters at the last tag that spent an id
unsigned long long g_ho_seen_mvec  = 0ull;
unsigned long long g_ho_depth_seq  = 0ull;   // guide counters, bumped by the consume path
unsigned long long g_ho_mvec_seq   = 0ull;
// [GUIDE 2026-12-01] `g_ho_skip_on` (XeFGSkip) is gone with the refusal branch it armed.
// [GUIDE 2026-12-01] g_ho_carry_mul (XeFGCarryMul) is GONE: see the tombstone where read_turnstile_cfg was.
// [FEED 2026-11-29] XeFGFeed: which of the game's own per-frame statements are transported
// instead of assumed. 0 = the previous build's behaviour, bit for bit (see xess_fg.hpp).
std::atomic<unsigned> g_feed_mask{0u};
unsigned long long g_feed_lines = 0ull;      // the self-certifying line, once per 600 tags
unsigned long long g_feed_notable = 0ull;    // tags where the calibrator had published no table yet
bool               g_ho_skip_init  = false;

// [HOT 2026-11-29] the live switch. The panel writes a request; the display thread applies it
// before the next tag. Init only sets the STARTING count, SetNumInterpolatedFrames sets the one
// in use, and SetEnabled is the on/off that keeps the feature armed (no re-arm, no chain change).
std::atomic<unsigned> g_live_frames{1u};     // the count in use
std::atomic<unsigned> g_live_want{1u};       // what the panel asked for
std::atomic<bool>     g_live_on{false};      // SetEnabled state as we last set it
std::atomic<bool>     g_live_want_on{false};
std::atomic<bool>     g_live_dirty{false};

void say(const char *fmt, ...)
{
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf_s(line, sizeof line, _TRUNCATE, fmt, ap);
    va_end(ap);
    diag::info(line);
}

// <add-on dir>\mgpu.ini. The add-on's own directory, from a code address:
// GetModuleFileNameW on our own image. SetDllDirectory is deliberately NOT used
// - it would change resolution for the whole process.
bool ini_path(wchar_t *path, size_t n)
{
    static const int anchor = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor), &hm))
        return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    _snwprintf_s(path, n, _TRUNCATE, L"%lsmgpu.ini", mod);
    return true;
}

// XeFG=1 turns it on. XeFGFrames 1..7 (= Frames+1 x output), XeFGInverted=1,
// XeFGHandover=1 arms the chain takeover. Anything absent keeps the old path.
const char *g_inverted_src = "ini";
void read_keys(bool &on, unsigned &frames, unsigned &inverted, int &raw, bool &ho)
{
    on = false; frames = 1; inverted = 0; raw = -1; ho = false;
    wchar_t path[MAX_PATH];
    if (!ini_path(path, MAX_PATH)) return;
    FILE *f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || f == nullptr) return;
    std::vector<char> buf(config::MAX_BYTES + 2u, '\0');
    const size_t got = fread(buf.data(), 1, config::MAX_BYTES + 1u, f);
    fclose(f);
    if (got > config::MAX_BYTES) return;   // whole-document rule
    buf[got] = '\0';
    const char *v = config::find(buf.data(), got, "XeFG");
    if (v == nullptr) return;
    raw = atoi(v);
    if (raw != 1) return;
    on = true;
    const char *fr = config::find(buf.data(), got, "XeFGFrames");
    // [AUTO-XFG 2026-12-01] ABSENT OR 0 = LET THE CONTROLLER PICK. This is the difference between
    // "a settings file" and "it works": the right count is not a constant, it is a function of the
    // source rate and the display (a 40 fps source on a 165 Hz panel wants 4x; the same source at
    // 30 fps wants 5x; a 60 fps source wants 2x). Asking a player to work that out is how a
    // correct feature looks broken - and it is exactly what OptiScaler's dynamic count does for
    // its users.
    g_frames_auto = true;
    if (fr != nullptr)
    {
        const int n = atoi(fr);
        if (n >= 1 && n <= 7) { frames = (unsigned)n; g_frames_auto = false; }
    }
    const char *iv = config::find(buf.data(), got, "XeFGInverted");
    g_inverted_src = "ini";
    if (iv != nullptr)
    {
        char vraw[24] = { 0 };
        size_t k = 0;
        for (; k + 1u < sizeof vraw && iv[k] != 0 && iv[k] != '\r' && iv[k] != '\n' && iv[k] != ' '; ++k) vraw[k] = iv[k];
        vraw[k] = '\0';
        // [AUTO 2026-11-29 12:4x] ONE SOURCE OF TRUTH, AND IT IS ALREADY BEING MEASURED.
        // [R244] measures the depth polarity every run and self-heals DepthInverted in this same
        // ini once two probes agree (it wrote 1 on this title and the A6 run logged "AGREES").
        // XeFGInverted=auto therefore follows that key instead of asking the user to keep a second
        // copy of the same fact up to date. The flag is arm-time, so a first run on a new title
        // still feeds 0 and the NEXT launch gets the measured value - the same one-restart rule
        // OptiScaler has for its FG options.
        if (_strnicmp(vraw, "auto", 4) == 0)
        {
            const char *dv = config::find(buf.data(), got, "DepthInverted");
            inverted = (dv != nullptr && atoi(dv) != 0) ? 1u : 0u;
            g_inverted_src = (dv != nullptr) ? "auto<-DepthInverted (R244 self-healed)"
                                             : "auto<-DepthInverted ABSENT, fed 0";
        }
        else if (atoi(iv) == 1) inverted = 1;
    }
    const char *hv = config::find(buf.data(), got, "XeFGHandover");
    // [AUTO-XFG 2026-12-01] ONE KEY IS ENOUGH. XeFG=1 now means "use XeSS frame generation": the
    // hand-over, the generator and the provider patch stopped being separate switches a player has
    // to find. This is OptiScaler's shape - the feature is on when it is on, and the multi-frame
    // unlock is the default rather than an option. An explicit 0 still turns each part off: the
    // keys keep working, they just stop being REQUIRED.
    ho = true;
    if (hv != nullptr) ho = (atoi(hv) != 0);
    // S3: generation with no guides tagged is a stream of "Missing resource" refusals, which is a
    // different experiment than "the generator is off" - so it follows the same default.
    const char *gv = config::find(buf.data(), got, "XeFGGen");
    g_gen_want = true;
    if (gv != nullptr) g_gen_want = (atoi(gv) != 0);
    // [GUIDE 2026-12-01] FgHudless is no longer read: the tag it fed is deleted (see the tag site). The key may
    // remain in mgpu.ini and does nothing.
    // [DBG 2026-11-29 15:0x] XeFGDebug: absent = off; 0..2 = that SDK debug feature.
    const char *dbg = config::find(buf.data(), got, "XeFGDebug");
    g_fg_debug = -1;
    if (dbg != nullptr)
    {
        const int d = atoi(dbg);
        if (d >= 0 && d <= 2) g_fg_debug = d;
    }
    // [C 2026-11-29] the three keys the multi-frame / real-only arm needs. Read here so one
    // ini read covers the whole arm; absent = the shipped behaviour.
    // [AUTO-XFG 2026-12-01] BOTH NOW DEFAULT TO "DO THE THING". The unlock is the one key whose
    // absence is SILENT and fatal to the point: without the five-site patch the provider reports a
    // ceiling of 1, every live request is clamped, the picture is 2x and no line says why. OptiScaler
    // ships MFG-unlock on for the same reason. The ceiling defaults to the table's last value (5 =
    // 6x) so the live controller can move anywhere up to it without a restart; the count in use is
    // chosen separately (auto or XeFGFrames).
    g_unlock_arm = 3;
    const char *uv = config::find(buf.data(), got, "XeFGUnlock");
    if (uv != nullptr) { const int u = atoi(uv); if (u >= 0 && u <= 3) g_unlock_arm = u; }
    g_unlock_n = 5;
    const char *mv = config::find(buf.data(), got, "XeFGMaxInterp");
    if (mv != nullptr) { const int m = atoi(mv); if (m >= 1 && m <= 5) g_unlock_n = m; }
    // [KEYS 2026-12-01] the two thresholds, same values as the literals they replace.
    g_scene_thresh = 0.7f;
    const char *stv = config::find(buf.data(), got, "XeFGSceneThreshold");
    if (stv != nullptr)
    {
        const double v = atof(stv);
        if (v >= 0.0 && v <= 1.0) g_scene_thresh = (float)v;
    }
    g_gap_floor_ms = 100u;
    const char *gpv = config::find(buf.data(), got, "XeFGGapResetMs");
    if (gpv != nullptr)
    {
        const int v = atoi(gpv);
        if (v >= 0 && v <= 5000) g_gap_floor_ms = (unsigned)v;
    }
    // [HOT-XFG 2026-12-01] THE CEILING IS STRUCTURAL, THE RATE IS NOT - SO THE CEILING IS ALWAYS
    // COOKED AT THE TABLE'S LAST VALUE (5 = 6x), NOT AT THE RATE THE PLAYER PICKED.
    //
    // ip.maxInterpolatedFrames is handed to InitFromSwapChain, and the provider sizes its temporary
    // heaps from it at that moment: the window is fixed once the chain exists. The rate the player
    // picks is SetNumInterpolatedFrames, which the provider clamps to whatever that init said. So a
    // ceiling baked at the picked rate turns every pick ABOVE it into "restart required" - a
    // restart that exists for no reason, because 2x..6x all fit under 5.
    //
    // In memory only: the player's file is not rewritten here (the panel writes the ceiling when a
    // rate is picked). Measured cost of the headroom: tempTextureHeap was 367,329,280 B at both 4x
    // and 5x ceilings, i.e. it is not a function of this number on this rig - watched anyway.
    if (g_unlock_n < 5)
    {
        static bool said = false;
        if (!said)
        {
            said = true;
            char lc[280];
            snprintf(lc, sizeof lc, "[MGPU][XFG][HO] ceiling raised to 5 (6x) in memory, the ini says %d: "
                     "the init time ceiling is structural, so baking it at the picked rate is what made a "
                     "rate change demand a restart. Pick any rate - it is live now.", g_unlock_n);
            diag::info(lc);
        }
        g_unlock_n = 5;
    }
    // [GUIDE 2026-12-01] XeFGRealOnly is no longer read: the skip block it armed is deleted.
    // [PORT R500] the provider's own per-frame burst scheduler (XeFGSched=1).
    // [WLCLOCK 2026-11-30] XeFGSched is a MODE now: 0 off, 1 the provider's own scheduler + deadline rewrite
    // (the intrusive arm, unchanged), 2 wall-clock pacing (nothing inside the provider is written).
    const char *sv = config::find(buf.data(), got, "XeFGSched");
    g_sched_on = 0;
    if (sv != nullptr) { const int v = atoi(sv); if (v >= 0 && v <= 2) g_sched_on = v; }
    // [GUIDE 2026-12-01] XeFGPeriod is no longer read: the switch that published the upstream interval is deleted.
    // frameRenderTime is always the tag interval, which is what every measured arm used.
    // [GUIDE 2026-12-01] XeFGSlotFault is no longer read: the mechanism it drove is deleted. The key may still sit
    // in mgpu.ini; it does nothing, which the log states once below.
    // [LIBLOG 2026-11-30] THE LIBRARY'S OWN VOICE, AT A LEVEL THE ARM CHOOSES.
    // The guide's first step is "register a logging callback and check all relevant log messages", and its own
    // advice is DEBUG during development. Until now the level was that WARNING literal, so a log with no
    // [XFG][LIB] line could not be told apart from "the library had nothing to say" - the exact silent-gauge
    // failure this project treats as a void measurement. Values are the SDK's own enum.
    const char *ll = config::find(buf.data(), got, "XeFGLibLog");
    g_fg_liblog = 2;
    if (ll != nullptr) { const int v = atoi(ll); if (v >= 0 && v <= 3) g_fg_liblog = v; }
    // [GUIDE 2026-12-01] XeFGFault is no longer read: the depth half-size injection is deleted (see the tombstone
    // above the globals). Nothing here replaces it.
    // [XELL 2026-11-30] XeLLMarkers: absent = 1 (supply the six required markers). 0 = the pre-fix behaviour.
    const char *xm = config::find(buf.data(), got, "XeLLMarkers");
    g_xell_markers = 1;
    if (xm != nullptr) { const int v = atoi(xm); if (v == 0 || v == 1) g_xell_markers = v; }
    // [XELL 2026-11-30] XeLLSleep: absent = 0. It is the only call in this file that can block inside the
    // present loop, so it is opt-in and never the default.
    const char *xs = config::find(buf.data(), got, "XeLLSleep");
    g_xell_sleep_on = 0;
    if (xs != nullptr) { const int v = atoi(xs); if (v == 0 || v == 1) g_xell_sleep_on = v; }
}

// The Intel libraries live beside the add-on, in <add-on dir>\mgpu.
bool lib_path(wchar_t *path, size_t n, const wchar_t *name)
{
    static const int anchor2 = 0;
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&anchor2), &hm))
        return false;
    wchar_t mod[MAX_PATH];
    const DWORD len = GetModuleFileNameW(hm, mod, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    wchar_t *slash = wcsrchr(mod, L'\\');
    if (slash == nullptr) return false;
    slash[1] = L'\0';
    _snwprintf_s(path, n, _TRUNCATE, L"%lsmgpu\\%s", mod, name);
    return true;
}

HMODULE load_one(const wchar_t *name)
{
    wchar_t full[MAX_PATH];
    if (!lib_path(full, MAX_PATH, name)) return nullptr;
    if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) return nullptr;
    // LOAD_WITH_ALTERED_SEARCH_PATH: the Intel dlls may pull their own
    // dependencies from the mgpu folder; the flag scopes that to this load.
    return LoadLibraryExW(full, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

// ---- [C 2026-11-29] THE MULTI-FRAME UNLOCK, PORTED FROM THE 0.5.1 DISPLAY SLICE ----
//
// Intel gates multi-frame generation behind "am I the igxess_fg.dll build?" rather than a
// capability query, so the only lever is the provider's own bytes. The five sites and their
// expected bytes come from Coldwood1026/OptiScaler `proxies/XeFGUnlock.h` @70676c5f and were
// re-verified against our copy by the 0.5.1 work (xefg_display.inc:240-300). Each site stands
// alone: wrong bytes = one finding, not a reason to abandon the others; no site is ever left
// half-written.
//
//   U1 0x20DA4F  jne -> jmp      frame-count resolver stops falling back to 2X
//   U2 0x1A5DE4  je  -> jmp      mfgAllowed() always true (init stops downgrading the model)
//   U3 0x1A517D  mov ebx,3       default ceiling (immediate stamped with `n`)
//   U4 0x1A45C2  mov [rdi+0x16C],1  the "MFG unavailable" clamp (immediate stamped with `n`)
//   U5 0x20973B  mov eax,1       what GetProperties REPORTS as maxSupportedInterpolations
//
// ARMS: 0 off | 1 verify only (writes nothing - this must pass first) | 2 U5 only (reporting
// only) | 3 all five. A failed unlock is not fatal: the provider behaves as it shipped.
static const unsigned char U1O[] = { 0x0F, 0x85, 0xCC, 0x00, 0x00, 0x00 };
static const unsigned char U1N[] = { 0xE9, 0xCD, 0x00, 0x00, 0x00, 0x90 };
static const unsigned char U2O[] = { 0x74, 0x09 };
static const unsigned char U2N[] = { 0xEB, 0x06 };
static const unsigned char U3O[] = { 0xBB, 0x03, 0x00, 0x00, 0x00 };
static const unsigned char U3N[] = { 0xBB, 0x00, 0x00, 0x00, 0x00 };
static const unsigned char U4O[] = { 0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 };
static const unsigned char U4N[] = { 0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
static const unsigned char U5O[] = { 0xB8, 0x01, 0x00, 0x00, 0x00 };
static const unsigned char U5N[] = { 0xB8, 0x00, 0x00, 0x00, 0x00 };

struct xfg_patch
{
    unsigned rva;
    const unsigned char *expect;
    const unsigned char *replace;
    unsigned size;
    int imm_off;           // -1 = no immediate to stamp
    const char *name;
};

void xfg_hex(const unsigned char *p, unsigned n, char *out, size_t out_n)
{
    static const char *d = "0123456789ABCDEF";
    size_t o = 0;
    for (unsigned i = 0; i < n && o + 4 < out_n; ++i)
    {
        if (i != 0) out[o++] = ' ';
        out[o++] = d[p[i] >> 4];
        out[o++] = d[p[i] & 0xF];
    }
    out[o] = 0;
}

// ---- [ROBUST 2026-12-01] WHAT THIS TABLE COULD NOT DO, AND WHAT IT DOES NOW ----
//
// The five sites below are RVAs measured on ONE build of libxess_fg 1.3.1, guarded by a PE
// TimeDateStamp and a SizeOfImage. That is a FINGERPRINT OF A COMPILE, not of a behaviour:
// rebuild the same source with a different link order and every offset moves, the stamp
// changes, and the whole unlock silently degrades to "2x, no error anywhere". Three cheap
// things remove most of that fragility, and none of them guesses:
//
//   1. CONTENT IDENTITY. FNV-1a over the whole .text is printed at every arm. A timestamp can
//      collide with itself and cannot tell two builds apart; a hash of the bytes can. Any
//      report about "which provider was patched" should quote THIS number, not the stamp.
//   2. LOCATE BY BYTES WHEN THE OFFSET MOVES. If the expected bytes are not at the RVA, the
//      section is scanned for them - exact first, then with the immediate wildcarded - and the
//      site is patched only when there is EXACTLY ONE hit. Two or more hits is a refusal, never
//      a guess: patching the wrong instruction in somebody else's .text is a crash whose cause
//      would be invisible. Short patterns (U2's two bytes) are never searched - there is no
//      evidence in two bytes.
//   3. UNDO. Every write is recorded, and a functional check after GetProperties puts them all
//      back when the ceiling the provider REPORTS did not move to the number the table asked
//      for. A 4x arm that is really 2x is the failure mode this project keeps paying for; the
//      arm now either verifies or reverts out loud.
struct xfg_site
{
    unsigned char *dst;
    unsigned size;
    unsigned char orig[16];
    const char *name;
    bool patched;
};
xfg_site g_sites[5] = {};
int      g_nsites = 0;

unsigned long long xfg_text_hash(const unsigned char *p, unsigned n)
{
    unsigned long long h = 1469598103934665603ull;
    for (unsigned i = 0; i < n; ++i) { h ^= (unsigned long long)p[i]; h *= 1099511628211ull; }
    return h;
}

struct xfg_hits { const unsigned char *at; int n; };

// Exact scan, or (imm_len > 0) scan with [imm_off, imm_off+imm_len) wildcarded. Stops at 2
// hits: "more than one" and "one" are the only two answers a patch site may act on.
xfg_hits xfg_find(const unsigned char *hay, unsigned hay_n, const unsigned char *pat, unsigned pat_n,
                  int imm_off, int imm_len)
{
    xfg_hits r{ nullptr, 0 };
    if (hay == nullptr || pat == nullptr || pat_n == 0 || hay_n < pat_n) return r;
    const bool wild = (imm_off >= 0 && imm_len > 0 &&
                       (unsigned)imm_off + (unsigned)imm_len <= pat_n);
    for (unsigned i = 0; i + pat_n <= hay_n; ++i)
    {
        bool m = true;
        for (unsigned k = 0; k < pat_n; ++k)
        {
            if (wild && k >= (unsigned)imm_off && k < (unsigned)imm_off + (unsigned)imm_len) continue;
            if (hay[i + k] != pat[k]) { m = false; break; }
        }
        if (m) { if (r.n == 0) r.at = hay + i; if (++r.n >= 2) return r; }
    }
    return r;
}

int unlock_provider(HMODULE mod, int mode, int n)
{
    char l[420];
    if (mode <= 0)
    {
        diag::info("[MGPU][XFG][UNLOCK] XeFGUnlock=0 - the provider runs exactly as shipped.");
        return 0;
    }
    if (mod == nullptr) return 0;
    if (n < 1) n = 1;
    if (n > 5) n = 5;

    unsigned char *base = (unsigned char *)mod;
    if (base[0] != 'M' || base[1] != 'Z')
    {
        diag::error("[MGPU][XFG][UNLOCK] module has no MZ header - skipping");
        return 0;
    }
    const unsigned ptr32 = *(const unsigned *)(base + 0x3C);
    const unsigned char *nt = base + ptr32;
    if (nt[0] != 'P' || nt[1] != 'E' || nt[2] != 0 || nt[3] != 0)
    {
        diag::error("[MGPU][XFG][UNLOCK] no PE signature - skipping");
        return 0;
    }
    const unsigned stamp = *(const unsigned *)(nt + 8);
    const unsigned char *fh = nt + 4;
    const unsigned nsec = *(const unsigned short *)(fh + 2);
    const unsigned optsz = *(const unsigned short *)(fh + 16);
    const unsigned char *opt = fh + 20;
    const unsigned soi = *(const unsigned *)(opt + 56);
    snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] provider: stamp=0x%08X sizeofimage=0x%08X (table expects "
             "0x69CB0F4D/0x015ED000) - %s", stamp, soi,
             (stamp == 0x69CB0F4Du && soi == 0x015ED000u) ? "KNOWN BUILD" : "UNKNOWN BUILD, per-byte checks only");
    diag::info(l);

    const unsigned char *sec = opt + optsz;
    unsigned text_va = 0, text_vs = 0;
    bool have_text = false;
    for (unsigned i = 0; i < nsec; ++i, sec += 40)
    {
        if (sec[0] == '.' && sec[1] == 't' && sec[2] == 'e' && sec[3] == 'x' && sec[4] == 't')
        {
            text_vs = *(const unsigned *)(sec + 8);
            text_va = *(const unsigned *)(sec + 12);
            have_text = true;
            break;
        }
    }
    if (!have_text)
    {
        diag::error("[MGPU][XFG][UNLOCK] no .text section - skipping");
        return 0;
    }

    // [ROBUST 2026-12-01] THE BUILD'S REAL NAME. The PE stamp above is a compile timestamp and
    // says nothing about the code; this is a hash of the bytes the five sites live in, so a
    // "KNOWN BUILD" that is not byte-identical to the measured one cannot hide behind it.
    {
        const unsigned long long th = xfg_text_hash(base + text_va, text_vs);
        snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] .text %u bytes, FNV-1a=0x%016llX - quote THIS number when a run "
                 "is reported (the PE stamp is a compile time, not a content identity).", text_vs, th);
        diag::info(l);
    }

    const xfg_patch tab[5] = {
        { 0x20DA4Fu, U1O, U1N, sizeof U1O, -1, "U1/frame-count-fallback" },
        { 0x1A5DE4u, U2O, U2N, sizeof U2O, -1, "U2/model-downgrade" },
        { 0x1A517Du, U3O, U3N, sizeof U3O,  1, "U3/default-ceiling" },
        { 0x1A45C2u, U4O, U4N, sizeof U4O,  6, "U4/override-clamp" },
        { 0x20973Bu, U5O, U5N, sizeof U5O,  1, "U5/reported-maximum" },
    };
    const bool all_five = (mode != 2);
    const bool sel[5] = { all_five, all_five, all_five, all_five, true };

    int ok = 0, skipped = 0, failed = 0;
    for (int i = 0; i < 5; ++i)
    {
        const xfg_patch &p = tab[i];
        if (!sel[i]) { ++skipped; continue; }
        if (p.rva < text_va || p.rva + p.size > text_va + text_vs)
        {
            snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s at 0x%X is outside .text - skipped", p.name, p.rva);
            diag::warn(l);
            ++failed;
            continue;
        }
        // [ENVELOPE 2026-11-30] THE PREFLIGHT OptiScaler's XeFGUnlock.h does and ours did not: the .text bounds
        // check above only proves the RVA is inside the section. Before a byte is touched, prove the PAGE is what
        // we think it is - committed, backed by the loaded image, executable, and not split across two regions.
        // A patch that straddles a region boundary is the case that writes into something that is not code.
        // [ROBUST 2026-12-01] The preflight is a function of the ADDRESS now, because the address
        // may come from the scan below rather than from the table.
        char why[200] = { 0 };
        auto preflight = [&](unsigned char *d) -> bool
        {
            MEMORY_BASIC_INFORMATION mi{};
            const bool q = VirtualQuery(d, &mi, sizeof mi) != 0;
            const bool same =
                q && reinterpret_cast<unsigned char *>(mi.BaseAddress) + mi.RegionSize >= d + p.size;
            const bool okp = q && mi.State == MEM_COMMIT && mi.Type == MEM_IMAGE &&
                             (mi.Protect == PAGE_EXECUTE_READ || mi.Protect == PAGE_EXECUTE_WRITECOPY ||
                              mi.Protect == PAGE_EXECUTE_READWRITE);
            if (!okp || !same)
            {
                snprintf(why, sizeof why, "query=%d state=%lu type=%lu protect=0x%lX same-region=%d",
                         (int)q, (unsigned long)mi.State, (unsigned long)mi.Type,
                         (unsigned long)mi.Protect, (int)same);
                return false;
            }
            return true;
        };
        unsigned char *dst = base + p.rva;
        const char *how = "rva";
        if (!preflight(dst))
        {
            snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s at 0x%X FAILED the page preflight (%s) - this site is not "
                     "patched, and no further site is attempted: an image whose layout differs this much is not the "
                     "build these bytes were measured on.", p.name, p.rva, why);
            diag::error(l);
            ++failed;
            break;
        }
        if (memcmp(dst, p.expect, p.size) != 0)
        {
            char got[48], want[48];
            xfg_hex(dst, p.size, got, sizeof got);
            xfg_hex(p.expect, p.size, want, sizeof want);
            const unsigned char *text0 = base + text_va;
            xfg_hits h = xfg_find(text0, text_vs, p.expect, p.size, -1, 0);
            // A wildcarded immediate is only searched when at least four fixed bytes precede it:
            // one or two bytes of "evidence" would match a hundred unrelated instructions.
            if (h.n == 0 && p.imm_off >= 4)
                h = xfg_find(text0, text_vs, p.expect, p.size, p.imm_off, 4);
            if (h.n != 1)
            {
                snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s: at 0x%X the bytes are %s and the table expects %s; "
                         "the scan over .text found %s. This site is NOT patched - two or more hits would be somebody "
                         "else's instruction, and patching the provider's .text on a guess is a crash with no visible "
                         "cause. The other sites still apply.",
                         p.name, p.rva, got, want,
                         (h.n == 0) ? "no other occurrence" : "more than one other occurrence");
                diag::warn(l);
                ++failed;
                continue;
            }
            dst = const_cast<unsigned char *>(h.at);
            how = "scan";
            if (!preflight(dst))
            {
                snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s: the scan found it at 0x%X, which FAILED the page "
                         "preflight (%s) - not patched", p.name, (unsigned)(dst - base), why);
                diag::error(l);
                ++failed;
                continue;
            }
            snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s: RVA 0x%X does not hold the expected bytes on this build, "
                     "but .text contains exactly one occurrence, at 0x%X. Patching THAT one - a moved .text is a "
                     "different compile, so the PE stamp above is expected to disagree as well.",
                     p.name, p.rva, (unsigned)(dst - base));
            diag::warn(l);
        }
        char before[48];
        xfg_hex(dst, p.size, before, sizeof before);
        unsigned char orig[16] = {};
        memcpy(orig, dst, p.size);
        if (mode == 1)
        {
            snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s at 0x%X verified (%s) - VERIFY ONLY, nothing written",
                     p.name, p.rva, before);
            diag::info(l);
            ++ok;
            continue;
        }

        unsigned char buf[16] = {};
        memcpy(buf, p.replace, p.size);
        if (p.imm_off >= 0)
        {
            buf[p.imm_off + 0] = (unsigned char)(n & 0xFF);
            buf[p.imm_off + 1] = (unsigned char)((n >> 8) & 0xFF);
            buf[p.imm_off + 2] = (unsigned char)((n >> 16) & 0xFF);
            buf[p.imm_off + 3] = (unsigned char)((n >> 24) & 0xFF);
        }
        DWORD oldp = 0;
        if (!VirtualProtect(dst, p.size, PAGE_EXECUTE_READWRITE, &oldp))
        {
            snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s: VirtualProtect failed (err=%lu) - this site skipped",
                     p.name, (unsigned long)GetLastError());
            diag::warn(l);
            ++failed;
            continue;
        }
        memcpy(dst, buf, p.size);
        FlushInstructionCache(GetCurrentProcess(), dst, p.size);
        DWORD ign = 0;
        VirtualProtect(dst, p.size, oldp, &ign);
        if (memcmp(dst, buf, p.size) != 0)
        {
            if (VirtualProtect(dst, p.size, PAGE_EXECUTE_READWRITE, &oldp))
            {
                // orig[], not p.expect: on a site located by the wildcard scan the immediate in the
                // table is not what this build's instruction held.
                memcpy(dst, orig, p.size);
                FlushInstructionCache(GetCurrentProcess(), dst, p.size);
                DWORD ign2 = 0;
                VirtualProtect(dst, p.size, oldp, &ign2);
            }
            snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s: write verification FAILED - this site restored, "
                     "others kept", p.name);
            diag::warn(l);
            ++failed;
            continue;
        }
        // [ROBUST 2026-12-01] Record what was written, so a failed functional check can undo it.
        if (g_nsites < 5)
        {
            xfg_site &s = g_sites[g_nsites++];
            s.dst = dst;
            s.size = p.size;
            s.name = p.name;
            s.patched = true;
            memcpy(s.orig, orig, p.size);
        }
        ++ok;
        char after[48];
        xfg_hex(dst, p.size, after, sizeof after);
        snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] %s at 0x%X patched (%s): %s -> %s",
                 p.name, (unsigned)(dst - base), how, before, after);
        diag::info(l);
    }
    snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] arm=%d: %d ok, %d failed, %d skipped, ceiling baked=%d, "
             "%d site(s) recorded for undo",
             mode, ok, failed, skipped, n, g_nsites);
    if (failed != 0) diag::warn(l); else diag::info(l);
    return ok;
}

// [ROBUST 2026-12-01] PUT THE PROVIDER BACK. Called when the ceiling the library REPORTS did not
// move to the number the table asked for: at that point the patches either took somewhere that is
// not the ceiling, or did not take at all, and the honest state is the shipped one. Every write
// was recorded with its original bytes, so this is an exact restore rather than a re-patch.
void unlock_revert(const char *why)
{
    int restored = 0;
    for (int i = 0; i < g_nsites; ++i)
    {
        xfg_site &s = g_sites[i];
        if (!s.patched || s.dst == nullptr) continue;
        DWORD oldp = 0;
        if (!VirtualProtect(s.dst, s.size, PAGE_EXECUTE_READWRITE, &oldp)) continue;
        memcpy(s.dst, s.orig, s.size);
        FlushInstructionCache(GetCurrentProcess(), s.dst, s.size);
        DWORD ign = 0;
        VirtualProtect(s.dst, s.size, oldp, &ign);
        s.patched = false;
        ++restored;
    }
    g_nsites = 0;
    g_unlock_ok = 0;
    char l[360];
    snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] REVERTED %d site(s) (%s). The provider is running its shipping bytes "
             "again, so the ceiling is whatever the library itself decides - expect 2x. This line exists because the "
             "alternative is an arm that believes it is 4x while the display shows 2x, which is the failure this "
             "project has paid for before.", restored, why ? why : "no reason given");
    diag::warn(l);
}

// ============================================================================
// [PORT 2026-11-29] R499 / R500 / R502 - THE PROVIDER'S OWN PER-FRAME BURST SCHEDULER.
//
// COPIED FROM 10_upstream/nc-051/src/xefg_display.inc:507-824 (the 0.5.1 display slice),
// line for line and comment for comment, because in this project the comments ARE the
// specification (porting discipline: copy the original, do not rewrite it). The only edits
// are mechanical: mgpu::diag:: -> diag:: (this file already lives in mgpu::xess_fg), and
// R503 (the wall-clock arm) is NOT carried - it is the mutually exclusive alternative to
// this one and needs a QPC clock, which is not what this port is for.
//
// WHY IT MATTERS (the 0.5.1 result, 2026-11-11): above count > 2 the provider computes a
// presentation time for the LAST frame of a burst only, so a 4X burst lands as 0, i, 2i, 2i
// instead of 0, i, 2i, 3i. With the provider's own scheduler plus the deadline correction,
// 40 fps x 4 at 157 fps output measured AnimationError p90 1.4-1.7 ms (8-12 ms without).
// The operator's own words: "after the scheduler change the picture was smooth; before it,
// no gear felt smooth, it felt like native frames."
//
// PROVIDER INTERNALS, libxess_fg.dll 1.3.1.78 (stamp 0x69CB0F4D, sizeofimage 0x015ED000 -
// the same build the unlock table above verified on this machine):
//   thunk 0x25C0 -> 0x21F730   present one frame (16-byte slot: E9 rel32 + int3)
//   call site 0x2202ED         the burst loop's present (1..count-1), arg7 = 1
//   call site 0x220467         the post-loop present of the burst's last frame, arg7 = 0
//   scheduler 0x21EE30         the provider's own "when should frame i go"
//   ring snapshot 0x224CF0     ctx + 0x168, 16 bytes {sample count, median}
//   deadline 0x224B30, thunk 0x3430
// ============================================================================

// ------------------------------------------------------------------
// R499 (slice 5, step 1): LOOK BEFORE TOUCHING.
//
// Only 4X is wrong, and the published analysis says why: above count > 2 the
// provider hands every generated frame of the burst straight to the swapchain
// and computes a presentation time for the LAST one only, so a 4X burst is
// delivered as 0, i, 2i, 2i instead of 0, i, 2i, 3i - the fourth frame reuses
// the third's slot and the picture appears to jump backwards. 3X has count 2
// and never reaches that block, which is exactly the pattern the operator
// reported (4X only, DLSS-G at 4X fine).
//
// The fix is to schedule every frame of the burst through the provider's own
// scheduler. Before writing that, this step only INSTALLS A PASSTHROUGH on the
// present thunk and logs which call sites actually arrive, with which burst
// pointer and flag. Nothing is dereferenced - a wrong pointer arithmetic inside
// someone else's present is a crash, and a log line is not worth one.
typedef long long (*hfg_present_fn)(void *, unsigned, unsigned, unsigned long long, void *, void *, unsigned long long);

unsigned char *g_hfg_base = nullptr;
hfg_present_fn g_hfg_native_present = nullptr;
// [GUIDE 2026-12-01] The R499 observation hook (a passthrough on the present thunk that logged which call sites
// arrived) is DELETED: it had no caller anywhere in the tree, so it was a hook that could never be installed.

// One 16-byte thunk slot -> an absolute jump anywhere. Every entry of the
// provider's thunk table has this same shape (5-byte E9 rel32 + 11 int3), so a
// 14-byte `jmp qword ptr [rip+0]` fits with no instruction to relocate and no
// code cave. Verified before writing and verified again after.
bool hfg_hook_thunk(unsigned char *base, unsigned rva, unsigned target_rva, const unsigned char *expect,
                    void *detour, void **native_out)
{
    static const unsigned char exp[16] = { 0xE9, 0x6B, 0xD1, 0x21, 0x00, 0xCC, 0xCC, 0xCC,
                                           0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC };
    if (expect == nullptr) expect = exp;
    unsigned char *thunk = base + rva;
    if (memcmp(thunk, expect, 16) != 0)
    {
        char l[200];
        snprintf(l, sizeof l, "[MGPU][R499] thunk at 0x%X has unexpected bytes - not hooking", rva);
        diag::warn(l);
        return false;
    }
    unsigned char repl[16] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00, 0xCC, 0xCC,
                               0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC };
    const unsigned long long target = (unsigned long long)detour;
    memcpy(repl + 6, &target, sizeof target);
    DWORD oldp = 0;
    if (!VirtualProtect(thunk, 16, PAGE_EXECUTE_READWRITE, &oldp)) return false;
    memcpy(thunk, repl, 16);
    FlushInstructionCache(GetCurrentProcess(), thunk, 16);
    DWORD ign = 0;
    VirtualProtect(thunk, 16, oldp, &ign);
    if (memcmp(thunk, repl, 16) != 0) return false;
    *native_out = base + target_rva;
    return true;
}

// [GUIDE 2026-12-01] hfg_observe() is deleted (no caller in the tree; see the tombstone above its globals).

// ------------------------------------------------------------------
// R500 (slice 5, step 2): schedule every frame of a 4X burst.
//
// R499 confirmed the call pattern in OUR chain, byte for byte against the
// published analysis: the burst loop's presents arrive from 0x2202ED with
// arg7=1 and arg6 stepping 8 bytes per frame, and the burst's last frame from
// 0x220467 with arg7=0. That is the shape the reconstruction needs.
//
// Above count > 2 the provider computes a presentation time for the last frame
// only, so a 4X burst is delivered as 0, i, 2i, 2i - the fourth frame reuses the
// third's slot, which is exactly the "picture jumps backwards while panning"
// the operator reported at 4X and nowhere else. The provider has a scheduler of
// its own (0x21EE30) that computes the right time for a frame given its index;
// it is simply never called for the frames the loop presents. This calls it.
//
// Everything is validated before it is used, and the whole body is inside an SEH
// guard: a wrong pointer in someone else's present must disable this arm, not
// kill the game. If any check fails the frame is forwarded untouched, i.e. the
// provider behaves exactly as it did before this was written.
typedef bool (*hfg_sched_fn)(void *, void *, unsigned char, void *, unsigned);
typedef void *(*hfg_ring_fn)(void *, void *);

hfg_sched_fn g_hfg_sched = nullptr;
hfg_ring_fn g_hfg_ring_snap = nullptr;
int g_hfg_sched_on = 0;
int g_hfg_sched_log = 0;
int g_hfg_sched_calls = 0;
int g_hfg_sched_refused = 0;
int g_hfg_sched_bad = 0;
unsigned char *g_hfg_ring = nullptr;      // ctx + 0x168, captured when we schedule (R502 uses it)

// The provider's own gate, transcribed: the scheduler only runs when the
// limiter byte is clear and the enable byte is set.
bool hfg_sched_usable(const void *ctx)
{
    const unsigned char *b = (const unsigned char *)ctx;
    return b[0x340] == 0 && b[0x341] != 0;
}

// arg5 is present arg5 - 0x38, arg6 is frames + index*8 (R499 measured the
// 8-byte step), arg7 is 1 for the loop's presents and 0 for the last one.
// [SRCPERIOD 2026-11-30] THE SOURCE PERIOD WE ALREADY MEASURE, published to whichever pacer is armed.
// OptiScaler's XeFGPacing.h does exactly this -- `if (source > 0) g_periodNs = source;` -- and only falls back
// to its own 15-sample ring median when nobody published one. That ring LAGS; a measured period does not. It is
// declared here because both pacers read it: R502 (deadline rewrite) and R503 (wall-clock). 0 = nothing
// published, so the ring keeps charge in R502 and R503 declines to pace at all rather than invent a period.
std::atomic<long long> g_src_period_ns{0ll};
// [WLCLOCK 2026-11-30] state for XeFGSched=2. One target instant, an interval, and counters; no provider memory
// is touched. Kept next to hfg_try_pace because that is the only caller.
int               g_hfg_wallclock = 0;
long long         g_wc_target = 0, g_wc_qpf = 0, g_wc_last_index = 0;
unsigned long long g_wc_frames = 0ull, g_wc_waits = 0ull;
long long         g_wc_wait_ns = 0;
void hfg_try_pace(void *ctx, void *arg5, void *arg6)
{
    if (g_hfg_sched_on == 0 || arg5 == nullptr) return;
    unsigned char *burst = (unsigned char *)arg5 - 0x38;
    const unsigned long long count = *(unsigned long long *)(burst + 8);
    if (count < 1ull || count > 5ull) { ++g_hfg_sched_bad; return; }
    unsigned char *frames = *(unsigned char **)burst;
    if (frames == nullptr || (unsigned char *)arg6 < frames) { ++g_hfg_sched_bad; return; }
    const unsigned long long off = (unsigned long long)((unsigned char *)arg6 - frames);
    if ((off % 8ull) != 0ull) { ++g_hfg_sched_bad; return; }
    const unsigned long long index = off / 8ull;
    if (index < 1ull || index >= count) { ++g_hfg_sched_bad; return; }

    // [WLCLOCK 2026-11-30] THE NON-INTRUSIVE HALF. Same detection, different remedy: instead of calling the
    // provider's scheduler and rewriting the deadline it computes, wait on the CPU until the instant this frame
    // should go out and let the provider present when it was going to. NOTHING inside the provider is written on
    // this path, which is the whole point - R500+R502 are two patches into someone else's hot loop.
    // The rules are OptiScaler's (XeFGPacing.h), adopted unchanged:
    //   1. no pacing at or below 2x - a 2x burst needs no internal schedule,
    //   2. target steps by period/(count+1), reanchored on index 1,
    //   3. hard clamp to "now + one period": lateness is bounded and never accumulates,
    //   4. Sleep(0) while more than 200 us remain, YieldProcessor below that.
    // The period is our own measurement (g_src_period_ns); if none is published we do NOT invent one - we simply
    // do not pace, because a made-up period is worse than the provider's own timing.
    if (g_hfg_wallclock != 0)
    {
        const long long mult = (long long)count + 1;
        if (mult <= 2) return;
        const long long period = g_src_period_ns.load(std::memory_order_relaxed);
        if (period < 1000000ll) return;
        if (g_wc_qpf == 0)
        {
            LARGE_INTEGER f{};
            if (!QueryPerformanceFrequency(&f) || f.QuadPart <= 0) return;
            g_wc_qpf = f.QuadPart;
        }
        const long long interval = period / mult;
        if (interval <= 0) return;
        const long long step = (interval * g_wc_qpf) / 1000000000ll;
        const long long latest_off = (period * g_wc_qpf) / 1000000000ll;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const long long before = now.QuadPart;
        if (index <= 1ull || index <= g_wc_last_index) g_wc_target = now.QuadPart + step;
        else g_wc_target += step;
        g_wc_last_index = index;
        const long long latest = now.QuadPart + latest_off;
        if (g_wc_target > latest) g_wc_target = latest;
        ++g_wc_frames;
        if (g_wc_target > before)
        {
            const long long yield_below = (200000ll * g_wc_qpf) / 1000000000ll;
            for (;;)
            {
                QueryPerformanceCounter(&now);
                const long long left = g_wc_target - now.QuadPart;
                if (left <= 0) break;
                if (left > yield_below) Sleep(0); else YieldProcessor();
            }
            ++g_wc_waits;
            g_wc_wait_ns += ((now.QuadPart - before) * 1000000000ll) / g_wc_qpf;
        }
        if ((g_wc_frames % 600ull) == 1ull)
        {
            char l[260];
            snprintf(l, sizeof l, "[MGPU][R503] wall-clock pacing n=%llu: waited on %llu of them, total wait %lld ns, "
                     "period=%lld ns (measured), multiplier=%lld, target clamped=%s. Nothing inside the provider "
                     "is written on this path.", g_wc_frames, g_wc_waits, g_wc_wait_ns, period, mult,
                     (g_wc_target >= latest) ? "yes" : "no");
            diag::info(l);
        }
        return;
    }

    if (g_hfg_sched == nullptr) return;
    if (!hfg_sched_usable(ctx)) return;      // the provider would refuse: not an error

    unsigned char timing[0x20] = {};
    // The provider snapshots its own ring before scheduling; the block is 16
    // bytes {sample count, median} and the call writes, never reads it back.
    g_hfg_ring_snap((unsigned char *)ctx + 0x168, timing);
    g_hfg_ring = (unsigned char *)ctx + 0x168;   // R502's deadline detour reads +0x1B8
    const unsigned char gate = burst[0xC0] & 1;
    const bool ok = g_hfg_sched(ctx, burst, gate, timing, (unsigned)index);
    ++g_hfg_sched_calls;
    if (!ok) ++g_hfg_sched_refused;
    if (g_hfg_sched_log < 6)
    {
        ++g_hfg_sched_log;
        char l[200];
        snprintf(l, sizeof l, "[MGPU][R500] scheduled frame %llu of %llu -> %s", index, count,
                 ok ? "ok" : "REFUSED");
        diag::info(l);
    }
}

long long hfg_present_paced(void *ctx, unsigned a2, unsigned a3, unsigned long long a4, void *arg5, void *arg6,
                            unsigned long long arg7)
{
    if (g_hfg_sched_on != 0 && g_hfg_base != nullptr && (unsigned char)arg7 == 1)
    {
        const unsigned long long rva = (unsigned long long)((unsigned char *)_ReturnAddress() - g_hfg_base);
        if (rva == 0x2202EDull)   // the burst loop, and only it
        {
            __try { hfg_try_pace(ctx, arg5, arg6); }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                g_hfg_sched_on = 0;
                diag::error("[MGPU][R500] fault while scheduling a burst frame - per-frame pacing OFF for "
                            "this session, the provider presents as it always did");
            }
        }
    }
    return g_hfg_native_present(ctx, a2, a3, a4, arg5, arg6, arg7);
}
// ------------------------------------------------------------------
// R502 (slice 5, step 3): give the scheduler a deadline it can believe.
//
// R501's A/B settled who loses frames: with the per-frame scheduling OFF the
// provider delivered 4 frames in 3117 of 3117 presents (3:0 4+:3117); with it ON
// a third of the bursts delivered 3. So the provider never drops - our calls did,
// because the deadline it computed for those frames was wrong.
//
// Why it is wrong (0x224B30, the single place a prediction time is produced):
//     deadline = base + min(index * median / (count+1), f * index / (count+1))
//                - recv
// `base` is only refreshed when index == 1; for every other index it is whatever
// that stack slot held. And the min() clamps the step down to `f`, a float smaller
// than a real frame, so the whole burst is compressed. Both are repaired here at
// the one choke point, which the provider calls once per scheduled frame.
//
// The rule, in one sentence: anchor the burst on its index-1 frame (the only one
// whose base is real), then step every later frame by the interval the burst
// actually wants - so the stale base and the clamp stop mattering.
typedef void *(*hfg_ts_fn)(void *, long long *, void *, void *, unsigned, unsigned);

hfg_ts_fn g_hfg_ts = nullptr;
long long g_hfg_next_deadline = 0;
long long g_hfg_step = 0;
unsigned g_hfg_last_index = 0;
unsigned g_hfg_last_count = 0;
long long g_hfg_ts_calls = 0;
long long g_hfg_ts_rebased = 0;
int g_hfg_ts_log = 0;
int g_hfg_ts_on = 0;

void *hfg_ts_detour(void *a1, long long *out, void *lookup, void *timing, unsigned index, unsigned count_plus_1)
{
    void *result = g_hfg_ts(a1, out, lookup, timing, index, count_plus_1);
    if (g_hfg_ts_on == 0 || out == nullptr || timing == nullptr) return result;
    if (index == 0u || index > 5u || count_plus_1 < 2u) return result;

    // [SRCPERIOD 2026-11-30] measured first, the provider's ring second - the same priority OptiScaler's
    // XeFGPacing.h uses. A published period under 1 ms is treated as absent: it cannot be a real frame time on
    // this title, and using it would compress the burst badly.
    const long long src_period = g_src_period_ns.load(std::memory_order_relaxed);
    const bool src_used = (src_period >= 1000000ll);
    const long long median = src_used ? src_period
                                     : *(const long long *)((const unsigned char *)timing + 8);
    long long unit = median / (long long)count_plus_1;
    if (unit <= 0) return result;
    ++g_hfg_ts_calls;

    // A fresh burst starts at index 1. Anything else that does not look like a
    // continuation (a jump back, a changed multiplier) re-anchors instead of
    // stepping from a stale schedule.
    const bool fresh = (index == 1u) || (index <= g_hfg_last_index) || (count_plus_1 != g_hfg_last_count);
    if (fresh)
    {
        // How much the provider's min() removed, recomputed the way it does it.
        long long native_unit = unit;
        if (g_hfg_ring != nullptr)
        {
            float f = *(const float *)(g_hfg_ring + 0x1B8);
            if (!(f >= 0.125f) || f > 500.0f) f = 500.0f;
            const long long f_ns = (long long)((double)f * 1000000.0);
            const long long clamped = f_ns / (long long)count_plus_1;
            if (clamped < native_unit) native_unit = clamped;
        }
        g_hfg_next_deadline = *out + (long long)index * (unit - native_unit);
        g_hfg_step = unit;
        ++g_hfg_ts_rebased;
    }
    else
    {
        g_hfg_next_deadline += g_hfg_step;
    }
    g_hfg_last_index = index;
    g_hfg_last_count = count_plus_1;
    *out = g_hfg_next_deadline;
    if (g_hfg_ts_log < 4)
    {
        ++g_hfg_ts_log;
        char l[220];
        snprintf(l, sizeof l, "[MGPU][R502] deadline frame %u/%u -> %lld ns (step %lld ns, %s, period=%s)", index,
                 count_plus_1, g_hfg_next_deadline, g_hfg_step, fresh ? "anchored" : "stepped",
                 src_used ? "measured" : "ring");
        diag::info(l);
    }
    return result;
}

// Installs the scheduling detour. Returns false (and leaves the provider
// untouched) when the thunk is not the expected shape.
bool hfg_enable_sched(HMODULE mod, int on)
{
    if (on == 0 || mod == nullptr) return false;
    // [WLCLOCK 2026-11-30] mode 2 = wall-clock: hook the present thunk (we must know when each generated frame
    // leaves) but do NOT touch the deadline thunk and do NOT call the provider's scheduler. That arm exists
    // precisely to leave the provider's own timing alone.
    g_hfg_wallclock = (on == 2) ? 1 : 0;
    if (g_hfg_sched != nullptr) { g_hfg_sched_on = 1; return true; }
    unsigned char *base = (unsigned char *)mod;
    void *native = nullptr;
    if (!hfg_hook_thunk(base, 0x25C0u, 0x21F730u, nullptr, (void *)&hfg_present_paced, &native))
        return false;
    g_hfg_base = base;
    g_hfg_native_present = (hfg_present_fn)native;
    g_hfg_sched = (hfg_sched_fn)(base + 0x21EE30u);
    g_hfg_ring_snap = (hfg_ring_fn)(base + 0x224CF0u);
    g_hfg_sched_on = 1;
    g_hfg_sched_log = 0;
    g_hfg_sched_calls = 0;
    g_hfg_sched_refused = 0;
    g_hfg_sched_bad = 0;

    // R502: the deadline half. Same thunk table, same 16-byte shape; its expected
    // bytes are the provider's own E9 rel32 plus int3 padding.
    {
        static const unsigned char ts_exp[16] = { 0xE9, 0xFB, 0x16, 0x22, 0x00, 0xCC, 0xCC, 0xCC,
                                                  0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC };
        void *ts_native = nullptr;
        g_hfg_ts = (hfg_ts_fn)(base + 0x224B30u);
        if (g_hfg_wallclock == 0 && hfg_hook_thunk(base, 0x3430u, 0x224B30u, ts_exp, (void *)&hfg_ts_detour, &ts_native))
        {
            g_hfg_ts = (hfg_ts_fn)ts_native;
            g_hfg_ts_on = 1;
            diag::info("[MGPU][R502] deadline detour ON: each burst is anchored on its index-1 frame and "
                       "stepped by the interval it asks for (thunk 0x3430)");
        }
        else if (g_hfg_wallclock == 0)
        {
            // Scheduling without a corrected deadline is what threw frames away
            // in R501, so refuse the whole arm rather than run it half.
            g_hfg_ts_on = 0;
            g_hfg_sched_on = 0;
            diag::warn("[MGPU][R502] deadline thunk not hookable - per-frame scheduling stays OFF rather "
                       "than running without the deadline correction");
        }
    }
    if (g_hfg_sched_on == 0) return false;
    if (g_hfg_wallclock != 0)
        diag::info("[MGPU][R503] WALL-CLOCK PACING ON (XeFGSched=2): each generated frame of a burst is held on "
                   "the CPU until its target instant; the provider's own scheduler and its deadline are NOT "
                   "patched. OptiScaler's rules: none at <=2x, step = period/(count+1), clamped to now+one period.");
    else
        diag::info("[MGPU][R500] per-frame burst scheduling ON: every generated frame of a burst is handed to "
                   "the provider's own scheduler (thunk 0x25C0, scheduler 0x21EE30)");
    return true;
}

void drop_functions()
{
    efg_get_version = nullptr; efg_create_ctx = nullptr; efg_props = nullptr;
    efg_build = nullptr; efg_pipe_status = nullptr; efg_destroy = nullptr;
    efg_init_sc = nullptr; efg_get_sc_ptr = nullptr; efg_set_enabled = nullptr;
    efg_last_status = nullptr;
    efg_tag_res = nullptr; efg_tag_const = nullptr;
    efg_set_pid = nullptr;
    efg_set_num = nullptr;
    efg_scene_thresh = nullptr;
    efg_set_latency = nullptr; efg_set_log = nullptr; efg_debug = nullptr;
    xell_get_version = nullptr; xell_create_ctx = nullptr;
    xell_destroy_ctx = nullptr; xell_sleep_mode = nullptr;
    xell_add_marker = nullptr; xell_sleep_now = nullptr;
}

void teardown()
{
    g_active.store(false, std::memory_order_relaxed);
    g_passed.store(false, std::memory_order_relaxed);
    // Intel: xefgSwapChainDestroy needs every chain reference dropped first
    // (POINTER_STILL_IN_USE = -19 otherwise). While the handover is live the
    // present chain IS such a reference and it outlives stream_release by
    // design, so the destroy waits for handover_disarm().
    if (g_ctx != nullptr && efg_destroy != nullptr && !g_ho_live.load(std::memory_order_relaxed))
    {
        // [GUIDE 2026-12-01] The return code is CHECKED now. L1145-1147: a failing destroy usually means a proxy
        // reference is still outstanding, and the safest course is a restart - so it must not be silent.
        const xefg_swapchain_result_t dr = efg_destroy(g_ctx);
        g_ctx = nullptr;
        if ((int)dr < 0)
        {
            char lz[300];
            snprintf(lz, sizeof lz, "[MGPU][XFG] xefgSwapChainDestroy returned %d while tearing down. The guide "
                     "(L1145-1147) reads a failure here as an outstanding proxy reference and recommends a restart; "
                     "nothing here can retry it, so this line is the record.", (int)dr);
            diag::warn(lz);
        }
    }
    else if (g_ctx != nullptr)
    {
        g_ho_ctx_pending = true;
        return;   // the libraries must stay loaded: the context lives inside them
    }
    // Intel: the XeLL context goes AFTER the FG context.
    if (g_xell != nullptr && xell_destroy_ctx != nullptr) (void)xell_destroy_ctx(g_xell);
    g_xell = nullptr;
    if (g_fg_lib != nullptr) { FreeLibrary(g_fg_lib); g_fg_lib = nullptr; }
    if (g_xell_lib != nullptr) { FreeLibrary(g_xell_lib); g_xell_lib = nullptr; }
    drop_functions();
}
}   // namespace

bool arm(ID3D12Device *dev, unsigned width, unsigned height)
{
    char l[600];
    bool on = false; unsigned frames = 1, inverted = 0; int raw = -1; bool ho = false;
    read_keys(on, frames, inverted, raw, ho);
    g_ho_key.store(ho, std::memory_order_relaxed);
    if (!on)
    {
        if (raw != -1)
        {
            snprintf(l, sizeof l, "[MGPU][XFG] XeSS frame generation OFF (XeFG=%d; 1 turns it on). "
                     "The stream presents one frame per game frame, as before.", raw);
            diag::info(l);
        }
        return false;
    }
    if (dev == nullptr) return false;

    g_frames_req = frames;
    g_inverted   = inverted;
    g_w = width; g_h = height;
    g_active.store(true, std::memory_order_relaxed);

    // A CONTEXT CAN OUTLIVE A STREAM: while the proxy chain is alive the destroy
    // is deferred, so a reload or a re-arm must reuse the context rather than
    // create a second one and orphan the first (whose chain could then never be
    // destroyed). The gate's answer has not changed and the libraries are loaded.
    if (g_ctx != nullptr)
    {
        g_passed.store(true, std::memory_order_relaxed);
        say("[MGPU][XFG] the gate's context is still alive from the previous arm (its destroy is "
            "waiting for the proxy chain) - reusing it, not running the gate again.");
        return true;
    }

    say("[MGPU][XFG] GATE 1/5 keys: XeFG=1, XeFGFrames=%u (=%ux output), XeFGInverted=%u (%s), "
        "chain %ux%u, XeFGHandover=%d, XeFGGen=%d. Loading the Intel libraries from <add-on>\\mgpu.",
        frames, frames + 1u, inverted, g_inverted_src, width, height, ho ? 1 : 0, g_gen_want ? 1 : 0);

    // ---- 1. the two libraries ----
    g_fg_lib = load_one(L"libxess_fg.dll");
    if (g_fg_lib == nullptr)
    {
        char e[40]; snprintf(e, sizeof e, "0x%08lX", GetLastError());
        snprintf(l, sizeof l, "[MGPU][XFG] OFF for this arm: mgpu\\libxess_fg.dll is missing or would "
                 "not load (GetLastError %s). Put it beside the add-on. The stream runs without "
                 "frame generation.", e);
        diag::error(l);
        teardown();
        return false;
    }
    // XeLL: optional for the gate, REQUIRED for the handover (-15 otherwise).
    g_xell_lib = load_one(L"libxell.dll");

    efg_get_version   = (pfn_efg_get_version)  GetProcAddress(g_fg_lib, "xefgSwapChainGetVersion");
    efg_create_ctx    = (pfn_efg_create_ctx)   GetProcAddress(g_fg_lib, "xefgSwapChainD3D12CreateContext");
    efg_props         = (pfn_efg_props)        GetProcAddress(g_fg_lib, "xefgSwapChainD3D12GetProperties");
    efg_build         = (pfn_efg_build)        GetProcAddress(g_fg_lib, "xefgSwapChainD3D12BuildPipelines");
    efg_pipe_status   = (pfn_efg_pipe_status)  GetProcAddress(g_fg_lib, "xefgSwapChainGetPipelineBuildStatus");
    efg_destroy       = (pfn_efg_destroy)      GetProcAddress(g_fg_lib, "xefgSwapChainDestroy");
    efg_init_sc       = (pfn_efg_init_sc)      GetProcAddress(g_fg_lib, "xefgSwapChainD3D12InitFromSwapChain");
    efg_get_sc_ptr    = (pfn_efg_get_sc_ptr)   GetProcAddress(g_fg_lib, "xefgSwapChainD3D12GetSwapChainPtr");
    efg_set_enabled   = (pfn_efg_set_enabled)  GetProcAddress(g_fg_lib, "xefgSwapChainSetEnabled");
    efg_last_status   = (pfn_efg_last_status)  GetProcAddress(g_fg_lib, "xefgSwapChainGetLastPresentStatus");
    efg_tag_res       = (pfn_efg_tag_res)      GetProcAddress(g_fg_lib, "xefgSwapChainD3D12TagFrameResource");
    efg_tag_const     = (pfn_efg_tag_const)    GetProcAddress(g_fg_lib, "xefgSwapChainTagFrameConstants");
    efg_set_pid       = (pfn_efg_set_pid)      GetProcAddress(g_fg_lib, "xefgSwapChainSetPresentId");
    efg_set_num       = (pfn_efg_set_num)      GetProcAddress(g_fg_lib, "xefgSwapChainSetNumInterpolatedFrames");
    efg_scene_thresh  = (pfn_efg_scene_thresh) GetProcAddress(g_fg_lib, "xefgSwapChainSetSceneChangeThreshold");
    efg_set_latency   = (pfn_efg_set_latency)  GetProcAddress(g_fg_lib, "xefgSwapChainSetLatencyReduction");
    efg_set_log       = (pfn_efg_set_log)      GetProcAddress(g_fg_lib, "xefgSwapChainSetLoggingCallback");
    // [GUIDE 2026-12-01] xefgSwapChainD3D12SetDescriptorHeap is no longer resolved: see the tombstone at the
    // handover site. It can only work with the EXTERNAL_DESCRIPTOR_HEAP init flag (L343-347), which we do not set.
    efg_debug         = (pfn_efg_debug)        GetProcAddress(g_fg_lib, "xefgSwapChainEnableDebugFeature");
    if (g_xell_lib != nullptr)
    {
        xell_get_version = (pfn_xell_get_version) GetProcAddress(g_xell_lib, "xellGetVersion");
        xell_create_ctx  = (pfn_xell_create_ctx)  GetProcAddress(g_xell_lib, "xellD3D12CreateContext");
        xell_destroy_ctx = (pfn_xell_destroy_ctx) GetProcAddress(g_xell_lib, "xellDestroyContext");
        xell_sleep_mode  = (pfn_xell_sleep_mode)  GetProcAddress(g_xell_lib, "xellSetSleepMode");
        // [XELL 2026-11-30] optional on purpose: an older libxell may not export them, and a missing export must
        // leave the markers off rather than take the arm down.
        xell_add_marker  = (pfn_xell_add_marker)  GetProcAddress(g_xell_lib, "xellAddMarkerData");
        xell_sleep_now   = (pfn_xell_sleep)       GetProcAddress(g_xell_lib, "xellSleep");
    }
    if (efg_get_version == nullptr || efg_create_ctx == nullptr || efg_props == nullptr ||
        efg_build == nullptr || efg_pipe_status == nullptr || efg_destroy == nullptr)
    {
        diag::error("[MGPU][XFG] OFF for this arm: libxess_fg.dll is present but does not export the "
                    "swapchain API this build expects - the SDK version is wrong.");
        teardown();
        return false;
    }

    // [AUTO 2026-11-29 12:5x] THE LIBRARY VERSION, BECAUSE ONE OF THE REFERENCE'S STEPS DEPENDS ON IT.
    // OptiScaler inverts the depth texture with a compute shader when libxess_fg is below 1.2.2 and the
    // title's depth is reversed (intel/xess#50); at 1.2.2+ the init flag is enough. Until this number is
    // in the log, "do we need that step" is unanswerable.
    if (efg_get_version != nullptr)
    {
        xefg_swapchain_version_t v{};
        const xefg_swapchain_result_t vr = efg_get_version(&v);
        if (efg_ok(vr, "GetVersion"))
            say("[MGPU][XFG] libxess_fg %u.%u.%u (the reference's depth-invert shader is needed only below 1.2.2).",
                (unsigned)v.major, (unsigned)v.minor, (unsigned)v.patch);
        else
            say("[MGPU][XFG] libxess_fg version call returned %d - version unknown.", (int)vr);
    }

    xefg_swapchain_version_t fv = {};
    (void)efg_get_version(&fv);
    char xl[80]; xl[0] = '\0';
    if (xell_get_version != nullptr)
    {
        xell_version_t xv = {};
        if (xell_get_version(&xv) == XELL_RESULT_SUCCESS)
            snprintf(xl, sizeof xl, ", XeLL %u.%u.%u", xv.major, xv.minor, xv.patch);
    }
    say("[MGPU][XFG] GATE 2/5 libraries loaded: XeSS-FG swapchain %u.%u.%u%s.",
        fv.major, fv.minor, fv.patch, xl);

    // ---- 1b. [C] the multi-frame unlock, before anything asks what the provider can do ----
    // GATE 4 queries properties AFTER this, so the reported maximum is the patched one.
    if (g_unlock_arm > 0) g_unlock_ok = unlock_provider(g_fg_lib, g_unlock_arm, g_unlock_n);
    // ---- 1c. [PORT R500/R502] the provider's own burst scheduler ----
    // Same call shape as 0.5.1's display slice (xefg_display.inc:1209): install the present
    // thunk and the deadline thunk together, or install nothing. XeFGSched absent = 0.
    if (g_sched_on != 0)
    {
        if (!hfg_enable_sched(g_fg_lib, g_sched_on))
            diag::warn("[MGPU][R502] XeFGSched=1 requested but the scheduler/deadline hook was NOT "
                       "installed - bursts are delivered the way the provider ships them.");
    }
    else
        diag::info("[MGPU][R499] XeFGSched=0 - no burst pacing this session.");
    say("[MGPU][XFG] arm keys: XeFGFrames=%u (=%ux), XeFGUnlock=%d (%d site(s)), XeFGMaxInterp=%d, "
        "XeFGRealOnly=DELETED (the skip block is gone; every present is tagged).",
        frames, frames + 1u, g_unlock_arm, g_unlock_ok, g_unlock_n);

    // ---- 2. the context, on GPU 1's device ----
    const xefg_swapchain_result_t rc = efg_create_ctx(dev, &g_ctx);
    if (!efg_ok(rc, "CreateContext") || g_ctx == nullptr)
    {
        snprintf(l, sizeof l, "[MGPU][XFG] OFF for this arm: xefgSwapChainD3D12CreateContext on the "
                 "second card returned %d. GPU 1 rejected the device or the driver. The stream runs "
                 "without frame generation.", (int)rc);
        diag::error(l);
        teardown();
        return false;
    }
    say("[MGPU][XFG] GATE 3/5 context created on GPU 1's device - XeSS-FG accepts this adapter.");
    if (efg_set_log != nullptr)
    {
        const xefg_swapchain_result_t lgr =
            efg_set_log(g_ctx, (xefg_swapchain_logging_level_t)g_fg_liblog, efg_log_trampoline, nullptr);
        say("[MGPU][XFG] logging callback registered (result=%d), level=%d (0 DEBUG, 1 INFO, 2 WARNING, "
            "3 ERROR; XeFGLibLog sets it, absent = 2).", (int)lgr, g_fg_liblog);
        if (g_fg_liblog <= 1)
            say("[MGPU][XFG] the library speaks at DEBUG/INFO this arm: its own per-call reasoning arrives as "
                "[MGPU][XFG][LIB] lines, budget 600. A session with none of them is a finding, not a silence.");
    }
    else
        diag::warn("[MGPU][XFG] libxess_fg.dll does not export xefgSwapChainSetLoggingCallback - the "
                   "library's own rejection reasons will stay unheard.");

    // ---- 2a-bis. [GUIDE 2026-12-01] THE SCENE-CHANGE THRESHOLD, CALLED INSTEAD OF GUESSED ----
    //
    // The guide documents this knob (S:434-446: range 0..1, higher = more sensitive, default 0.7) and leaves
    // resetHistory to the application for cuts and teleports (L890-891). What this module used to do instead was
    // watch the library's LOG TEXT for "Scene change" and spend one forced reset per notice - measured across
    // every arm today, that notice never arrived once (`scene changes taken from the library=0`), so the whole
    // mechanism was a dependency on somebody else's wording with zero effect. The threshold is set to the
    // documented default, so this call changes no behaviour; it exists so the knob is in our hands and in the log.
    if (efg_scene_thresh != nullptr)
    {
        // [KEYS 2026-12-01] The guide's own knob, now a key instead of a literal: the default is
        // still the documented 0.7, so a run without the key is byte-identical to the one before
        // it. It becomes configurable for the reason a reviewer asks: a threshold picked on one
        // title should be a number the next title can move, not a constant somebody rebuilds to
        // test.
        const xefg_swapchain_result_t sr = efg_scene_thresh(g_ctx, g_scene_thresh);
        say("[MGPU][XFG] GATE 3c/5 xefgSwapChainSetSceneChangeThreshold(%.2f = XeFGSceneThreshold, default "
            "0.70) returned %d (0 = SUCCESS). Gap-reset floor %.0f ms (XeFGGapResetMs, 0 = off), 3x the "
            "bounded mean above it. This is the guide's own control for cuts/teleports; the log-text "
            "watcher that used to stand in for it is deleted.",
            (double)g_scene_thresh, (int)sr, (double)g_gap_floor_ms);
    }
    else
        diag::warn("[MGPU][XFG] libxess_fg.dll does not export xefgSwapChainSetSceneChangeThreshold - the library's "
                   "own 0.7 default applies and resetHistory stays entirely the caller's business.");

    // ---- 2b. XeLL, which is not optional ----
    // Intel: "XeSS-FG proxy swap chain will fail to initialize without XeLL
    // context" / "frame generation will be disabled if XeLL is not initialized
    // and enabled". Measured 2026-10-28: the wrap answered -15 without it.
    if (xell_create_ctx != nullptr)
    {
        const xell_result_t xr = xell_create_ctx(dev, &g_xell);
        say("[MGPU][XFG] GATE 3b/5 XeLL: xellD3D12CreateContext returned %d (0 = SUCCESS).", (int)xr);
        if (xr == XELL_RESULT_SUCCESS && g_xell != nullptr)
        {
            if (efg_set_latency != nullptr)
            {
                const xefg_swapchain_result_t lr = efg_set_latency(g_ctx, g_xell);
                say("[MGPU][XFG] GATE 3b/5 xefgSwapChainSetLatencyReduction returned %d (0 = SUCCESS). "
                    "This is the link whose absence made InitFromSwapChain answer -15.", (int)lr);
            }
            else
                diag::warn("[MGPU][XFG] libxess_fg.dll does not export xefgSwapChainSetLatencyReduction, "
                           "so the proxy cannot be initialized on this SDK: the handover would decline "
                           "with -15.");
            if (xell_sleep_mode != nullptr)
            {
                xell_sleep_params_t sp = {};
                sp.bLowLatencyMode = 1;
                const xell_result_t sr = xell_sleep_mode(g_xell, &sp);
                say("[MGPU][XFG] GATE 3b/5 xellSetSleepMode(lowLatency=1) returned %d (0 = SUCCESS).",
                    (int)sr);
            }
            // [XELL 2026-11-30] what the marker channel looks like this arm, before a single frame is presented.
            // A missing export is reported once here rather than silently degrading the latency leg.
            if (xell_add_marker == nullptr || xell_sleep_now == nullptr)
                diag::warn("[MGPU][XFG] XeLL markers OFF for this arm: libxell.dll does not export "
                           "xellAddMarkerData/xellSleep, so the six required markers cannot be supplied. "
                           "XeSS-FG will keep logging xellAddMarkerFailed.");
            else if (g_xell_markers == 0)
                diag::warn("[MGPU][XFG] XeLL markers OFF by XeLLMarkers=0. The six required markers are not "
                           "supplied and xellAddMarkerFailed will keep firing - this is a deliberate arm.");
            else
            {
                say("[MGPU][XFG] XeLL markers ON: SIMULATION/RENDERSUBMIT/PRESENT START+END are supplied per "
                    "presented frame (the order Magpie's XeFG presenter uses). xellSleep is %s (XeLLSleep).",
                    (g_xell_sleep_on != 0) ? "ALSO ARMED - a wait now sits in the present loop" : "off");
                // [GUIDE 2026-12-01] WHAT THESE MARKERS ACTUALLY BRACKET - said once, out loud. The guide is
                // written for a title that owns its render thread (L1016-1018: the application submits the
                // interpolation work during ITS Present). We are a bridge: SIMULATION and RENDERSUBMIT fire on OUR
                // present thread around the tag and the proxy's Present, not around the game's simulation and
                // render. The channel is therefore truthful about the LAST leg (submit -> present -> present-end)
                // and silent about the first two. Supplying the six markers is required (X:74-79) and their absence
                // was measured (2,228 xellAddMarkerFailed in 95 s); supplying them is not the same as claiming the
                // whole timeline is ours, and this line is where that difference is written down instead of assumed.
                say("[MGPU][XFG][XELL] scope of the markers: they bracket the BRIDGE's present (tag -> submit -> "
                    "Present -> present-end) on this thread. The game's SIMULATION and RENDERSUBMIT phases are NOT "
                    "instrumented - no marker here is a claim about the title's frame timeline. Read XeLL's latency "
                    "numbers as 'submit-to-present on the bridge', not as input-to-photon.");
            }
        }
        else
            diag::error("[MGPU][XFG] XELL CONTEXT FAILED. The XeSS-FG proxy swap chain cannot initialize "
                        "without one, so the handover is unavailable on this device. Everything else "
                        "(NR, transport, present) is unaffected.");
    }
    else
        diag::warn("[MGPU][XFG] mgpu\\libxell.dll is absent: the gate can still pass, but the handover "
                   "cannot initialize (Intel answers -15).");

    // ---- 3. the properties ----
    xefg_swapchain_d3d12_init_params_t ip = {};
    ip.pApplicationSwapChain = nullptr;   // the gate hands nothing over
    ip.initFlags = (inverted != 0u) ? (uint32_t)XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH
                                    : (uint32_t)XEFG_SWAPCHAIN_INIT_FLAG_NONE;
    ip.maxInterpolatedFrames = frames;
    ip.creationNodeMask = 1;
    ip.visibleNodeMask  = 1;
    ip.pTempBufferHeap  = nullptr;        // internal allocation at this gate
    ip.pTempTextureHeap = nullptr;
    ip.pPipelineLibrary = nullptr;
    ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE;

    xefg_swapchain_properties_t pr = {};
    const xefg_swapchain_result_t rp =
        efg_props(g_ctx, &ip, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, &pr);
    const bool props_ok = efg_ok(rp, "GetProperties");
    if (props_ok)
    {
        g_max_interp = pr.maxSupportedInterpolations;
        g_desc_count = pr.requiredDescriptorCount;
        g_buf_heap   = pr.tempBufferHeapSize;
        g_tex_heap   = pr.tempTextureHeapSize;
        g_const_size = pr.constantBufferSize;
    }
    say("[MGPU][XFG] GATE 4/5 properties: result=%d, maxInterpolations=%llu, descriptors=%llu, "
        "tempBufferHeap=%llu B, tempTextureHeap=%llu B, constantBuffer=%llu B (asked for %u "
        "interpolated frame(s) = %ux).",
        (int)rp, g_max_interp, g_desc_count, g_buf_heap, g_tex_heap, g_const_size, frames, frames + 1u);
    // ---- [ROBUST 2026-12-01] THE CHECK THE UNLOCK NEVER HAD: DID THE CEILING ACTUALLY MOVE? ----
    //
    // Every earlier arm stopped one line above this one, at "5 ok, 0 failed", and that count proves
    // only that five memcpy calls landed on the bytes the table expected. It does not prove they are
    // the bytes that decide anything. The library is asked here - by the only authority that exists,
    // its own GetProperties - whether the ceiling it will size the proxy against is the number the
    // table baked in. If it is not, the patches are put back and the arm says so; what must never
    // happen again is a run whose log reads 4x while the picture is 2x.
    //
    // Mode 2 is the deliberate exception and it is stated in the line: U5 patches what GetProperties
    // REPORTS, so verification passes while the generation limit is untouched.
    if (props_ok && g_unlock_arm >= 2 && g_unlock_ok > 0 && (unsigned long long)g_unlock_n != g_max_interp)
    {
        snprintf(l, sizeof l, "[MGPU][XFG][UNLOCK] VERIFY FAILED: %d site(s) were patched, but GetProperties still "
                 "reports maxSupportedInterpolations=%llu while the table asked for %d. Two readings fit this and "
                 "only one is harmless: the sites that decide the ceiling were not among the ones that took, or they "
                 "took in an instruction that is not the ceiling. Every patched site is being restored to its "
                 "shipping bytes and this arm runs at the library's own ceiling.",
                 g_unlock_ok, g_max_interp, g_unlock_n);
        diag::error(l);
        unlock_revert("ceiling did not move to the requested value");
        g_max_interp = 0;   // no longer known: handover_arm's cap falls back to the shipped 1
    }
    else if (props_ok && g_unlock_arm >= 2 && g_unlock_ok > 0)
        say("[MGPU][XFG][UNLOCK] VERIFY OK: the baked ceiling %d is what GetProperties reports (%llu) - the number "
            "the proxy sizes itself against is the number the table wrote.", g_unlock_n, g_max_interp);

    if (props_ok && g_max_interp != 0 && frames > g_max_interp)
        say("[MGPU][XFG] NOTE: this device supports at most %llu interpolated frames per game frame; "
            "XeFGFrames=%u is above it and will be clamped when the path goes live (3x/4x need the "
            "XeFGUnlock patch: XeFGUnlock=1 verifies the five sites, =3 applies them).",
            g_max_interp, frames);

    // ---- 4. build the pipelines, non-blocking, then poll ----
    // Intel's contract: GetPipelineBuildStatus may only be called between
    // BuildPipelines and init; after a BLOCKING build it answers
    // WRONG_CALL_ORDER (-21). So build non-blocking and poll: SUCCESS = compiled,
    // -9 (OPERATION_IN_PROGRESS) = keep waiting, anything else = failed.
    const uint32_t build_flags = ip.initFlags;
    const xefg_swapchain_result_t rb = efg_build(g_ctx, nullptr, 0, build_flags);
    if (!efg_ok(rb, "BuildPipelines"))
    {
        snprintf(l, sizeof l, "[MGPU][XFG] OFF for this arm: xefgSwapChainD3D12BuildPipelines returned "
                 "%d. The kernels would not compile on GPU 1. The stream runs without frame generation.",
                 (int)rb);
        diag::error(l);
        teardown();
        return false;
    }
    xefg_swapchain_result_t pb = efg_pipe_status(g_ctx);
    for (unsigned polls = 0; polls < 60u && pb == XEFG_SWAPCHAIN_RESULT_ERROR_OPERATION_IN_PROGRESS; ++polls)
    {
        Sleep(250);
        pb = efg_pipe_status(g_ctx);
    }
    const bool pipe_ok = efg_ok(pb, "GetPipelineBuildStatus");
    g_passed.store(pipe_ok, std::memory_order_relaxed);
    say("[MGPU][XFG] GATE 5/5 pipelines: build returned %d, polled status=%d (%s). %s",
        (int)rb, (int)pb,
        pipe_ok ? "SUCCESS"
            : (pb == XEFG_SWAPCHAIN_RESULT_ERROR_OPERATION_IN_PROGRESS) ? "still building after 15 s"
            : "neither SUCCESS nor in-progress",
        pipe_ok
            ? "GATE PASSED - XeSS-FG is usable on the second card; the swapchain handover is the next step."
            : "reported, not fatal - the stream runs without frame generation until the next step lands.");
    return g_passed.load(std::memory_order_relaxed);
}

bool active() { return g_active.load(std::memory_order_relaxed); }
bool passed() { return g_passed.load(std::memory_order_relaxed); }

void status(bool &on, unsigned &frames, unsigned &inverted,
            unsigned long long &max_interp, unsigned long long &desc_count,
            unsigned long long &buf_heap, unsigned long long &tex_heap)
{
    on = g_active.load(std::memory_order_relaxed);
    frames = g_frames_req; inverted = g_inverted;
    max_interp = g_max_interp; desc_count = g_desc_count;
    buf_heap = g_buf_heap; tex_heap = g_tex_heap;
}

void release() { teardown(); }

bool handover_enabled()
{
    // g_xell is part of the condition, not a detail: the proxy cannot initialize
    // without a XeLL context, and attempting it anyway is how a failed init turns
    // into an Intel-side crash on a thread we do not own.
    return g_ho_key.load(std::memory_order_relaxed) &&
           g_passed.load(std::memory_order_relaxed) &&
           g_xell != nullptr &&
           efg_init_sc != nullptr && efg_get_sc_ptr != nullptr &&
           g_ctx != nullptr;
}

bool handover_live() { return g_ho_live.load(std::memory_order_relaxed); }
bool handover_lost() { return g_ho_lost; }

bool want_generation() { return g_gen_want; }

// [HOT 2026-11-29] live switch, applied on the display thread before the next tag.
void ui_set_frames(unsigned n)
{
    if (n < 1u) n = 1u;
    if (n > 5u) n = 5u;
    g_live_want.store(n, std::memory_order_release);
    g_live_dirty.store(true, std::memory_order_release);
}
void ui_set_enabled(bool on)
{
    g_live_want_on.store(on, std::memory_order_release);
    g_live_dirty.store(true, std::memory_order_release);
}
unsigned ui_frames() { return g_live_frames.load(std::memory_order_relaxed); }
bool ui_enabled() { return g_live_on.load(std::memory_order_relaxed); }
unsigned ui_ceiling() { return (unsigned)g_unlock_n; }   // [HOT-XFG] the ceiling actually cooked in

// [GUIDE 2026-12-01] TURN GENERATION OFF WHEN THE STREAM IS OVER - L656-659, learned the hard way.
//
// The guide says disabling is not just "stop interpolating": "Each call to disable will mark input history for
// cleanup next time frame generation is enabled", and it recommends disabling while a menu is up or the game is
// paused. The proxy swap chain stays alive until the context is destroyed (L1190-1192) and keeps copying back
// buffers in passthrough (L661 has the cost), so leaving generation enabled after our stream has ended means the
// provider keeps interpolating from inputs nobody is refreshing any more - exactly the carried-guide case this
// project has already measured as a wrong picture. Nothing here retries or guesses: the call is made once, on the
// thread that owns the end of the stream, and its return code is logged.
void stop_generation(const char *why)
{
    if (!g_ho_live.load(std::memory_order_relaxed) || g_ctx == nullptr || efg_set_enabled == nullptr) return;
    const xefg_swapchain_result_t rr = efg_set_enabled(g_ctx, 0u);
    const int r = (int)rr;
    g_live_on.store(false, std::memory_order_relaxed);
    g_live_want_on.store(false, std::memory_order_relaxed);
    // [GUIDE 2026-12-01] AND NO MORE TAGS. `want_generation()` is what gates the whole tag block in the present
    // path, so clearing it here is what stops a present that arrives after the stream has ended from being tagged
    // with guides whose textures the teardown is about to release. Generation is disabled, so a tag would have no
    // consumer anyway - this makes the code say the same thing the log does.
    g_gen_want = false;
    char l[320];
    snprintf(l, sizeof l, "[MGPU][XFG][HO] generation DISABLED (%s): xefgSwapChainSetEnabled(0) returned %d (0 = "
             "SUCCESS). The proxy stays in passthrough and the input history is marked for cleanup, which is what "
             "the guide's disable path is for (L656-659) - before this existed, the provider kept interpolating "
             "from guides nobody refreshed after the stream ended.", why ? why : "stream end", r);
    if (efg_ok(rr, "SetEnabled(0)")) diag::info(l); else diag::warn(l);
}

void apply_live()
{
    if (!g_live_dirty.exchange(false, std::memory_order_acq_rel)) return;
    if (g_ctx == nullptr) return;
    char l[260];
    const bool on = g_live_want_on.load(std::memory_order_acquire);
    const unsigned want = g_live_want.load(std::memory_order_acquire);
    const bool was_on = g_live_on.load(std::memory_order_relaxed);
    const unsigned was_n = g_live_frames.load(std::memory_order_relaxed);
    // [HOT] SHAPE COPIED FROM THIS BUILD'S DLSS-G ROW (fg_gpu1.cpp ui_set_mult -> record()):
    // the panel only sets a request; the switch lands at the next pair boundary and one line
    // says what changed. fg_gpu1's "[R341] live multiplier: FGMulti 2x -> 4x" is the same shape.
    if (efg_set_enabled != nullptr && on != was_on)
    {
        const int r = (int)efg_set_enabled(g_ctx, on ? 1u : 0u);
        snprintf(l, sizeof l, "[MGPU][XFG][HO] live: generation %s -> %s, SetEnabled(%u) returned %d "
                 "(0 = SUCCESS); the feature stays armed and the chain is unchanged.",
                 was_on ? "on" : "off (passthrough)", on ? "on" : "off (passthrough)", on ? 1u : 0u, r);
        diag::info(l);
        g_live_on.store(on, std::memory_order_relaxed);
    }
    if (on && efg_set_num != nullptr && want != was_n)
    {
        const int r = (int)efg_set_num(g_ctx, want);
        snprintf(l, sizeof l, "[MGPU][XFG][HO] live multiplier: XeXf %ux -> %ux, SetNumInterpolatedFrames(%u) "
                 "returned %d (0 = SUCCESS). Nothing to grow or release: the provider sized its heaps at "
                 "init for the ceiling this chain allocated.", was_n + 1u, want + 1u, want, r);
        diag::info(l);
        g_live_frames.store(want, std::memory_order_relaxed);
    }
}

// ---- S3: the tag. Shape taken from the 0.5.1 DISPLAY SLICE, not from tag_frame ----
//
// WHY THE SHAPE CHANGED (2026-11-29, B0->B1):
//   The sequence this function used to carry was lifted from the reference tree's
//   tag_frame(), and that function has NO CALL SITE anywhere in that tree's
//   history (git grep: only its definition; git log -S: the commit that added it
//   never called it from gpu1_context.cpp). 0.5.1 deleted the branch that would
//   have called it and left a post-mortem saying so ("wrong twice over and never
//   ran"). The provider path that IS measured is the display layer's
//   (xefg_display.inc: hfg_tag_body), and OptiScaler's XeFG_Dx12 agrees with it,
//   so the order and the members below are theirs:
//       constants -> DEPTH -> MOTION_VECTOR -> BACKBUFFER region
//   No HUDLESS_COLOR: with uiMode = UI_MODE_NONE the library interpolates the
//   BACK BUFFER ("Interpolate back buffer, without any UI composition",
//   xefg_swapchain.h:284) and the measured path never tags a hudless colour.
//   The BACKBUFFER tag carries only a REGION, and its extent is the back buffer's
//   own - the previous build passed the DEPTH extent here (2562x1441 for a
//   3840x2160 chain) and tagged it as a HUDLESS resource.
//
// WHAT ELSE STAYS. The ids are a private counter (Intel requires consecutive ids;
// our seal number is not consecutive by design because backpressure skips
// frames), depth and vectors carry their own states and extents, and a frame with
// neither is skipped rather than tagged - a tag that carries no guides still
// spends an id and the answer is just "Missing resource", i.e. a 1x frame AND a
// broken sequence.
unsigned long long tagged() { return g_ho_tags; }
unsigned long long skipped_stale() { return g_ho_stale; }
bool real_only() { return false; }   // [GUIDE 2026-12-01] XeFGRealOnly is deleted; kept as a constant so callers need no edit
// True when the consume path has recorded a depth AND a vector note since the last tagged
// present. With native frame generation on, the game's own interpolated frames carry neither
// (measured: depth 100%, vectors 48.4%), so this is the real-vs-generated discriminator.
bool guides_fresh() { return (g_ho_depth_seq != g_ho_seen_depth) && (g_ho_mvec_seq != g_ho_seen_mvec); }
void note_guide_depth() { ++g_ho_depth_seq; }
void note_guide_mvec()  { ++g_ho_mvec_seq; }

// [SRCUP 2026-11-30] THE SOURCE PERIOD, MEASURED WHERE NOTHING OF OURS CAN DELAY IT.
//
// The number published as const.frameRenderTime is the frame duration the provider lays its burst out over.
// Until this line existed it came from gpu1_context.cpp's tag-to-tag interval, measured in OUR present loop,
// so it contained whatever that loop waited for. Arm A measured the damage precisely: with our own CPU pacer
// armed (XeFGSched=2, 2026-11-30 06:11) the published value was 35.5-36.7 ms for a 25.0 ms source - we told
// the provider the source ran at 27.6 fps while PresentMon saw it at 40.0. Removing the pacer healed the
// number, but the measurement still sits downstream of the loop, one future wait away from the same trap.
//
// This one is stamped on the GAME's render thread (stream_on_finish_effects), which our present loop cannot
// slow down, so it is the source's own cadence by construction. Both values ride the same [HO] feed line, so
// the difference between them is measured every run instead of being assumed.
//
// Same smoothing as the tag interval (EMA, alpha 0.1) so the two are directly comparable: a 9/1 blend.
std::atomic<long long>          g_src_up_ns{ 0ll };       // EMA of the gap between game frames
std::atomic<long long>          g_src_up_last_ns{ 0ll };  // the last raw gap, for the log
std::atomic<unsigned long long> g_src_up_frames{ 0ull };
// [SRCMED 2026-11-30] THE SOURCE PERIOD IS A BOUNDED MEDIAN NOW, NOT AN EMA.
//
// Why: an EMA with alpha 0.1 keeps 10% of every spike for ~22 frames (~0.55 s at 40 fps), and
// `frameRenderTime` is the ONLY timing input this project hands the provider. Measured 2026-11-30 13:02:
// the source period itself jumps 25.0 -> 29.6 -> 30.8 ms and back. Under an EMA the published value then
// sits 4-16% HIGH for about half a second after the source has already recovered - which is exactly the
// shape of the intermittent "jumps forward" the operator reports.
//
// Both references bound their window instead: AMD FSR3 frame pacing uses a moving average of the past
// SEVEN frames; Magpie uses a nine-sample median (XeSSFGTiming.h:47-53) with "the shortest of the first two"
// as its bootstrap. A median is strictly better against a single spike, so this follows Magpie, including
// the reset rule: a gap of 500 ms or more starts a NEW sequence and is not blended into the old one.
static const int kUpSamples = 9;
long long g_up_ring[kUpSamples] = {};
int       g_up_pos = 0, g_up_count = 0;
void note_source_frame()
{
    LARGE_INTEGER fq{}, now{};
    if (!QueryPerformanceFrequency(&fq) || fq.QuadPart <= 0) return;
    QueryPerformanceCounter(&now);
    static LARGE_INTEGER prev{};
    if (prev.QuadPart != 0)
    {
        const long long ns = (long long)((now.QuadPart - prev.QuadPart) * 1000000000ll / fq.QuadPart);
        // 0.1 .. 500 ms. Outside that it is a load, a stall or a clock jump, not a frame interval; the same
        // window the tag measurement uses, so one hitch cannot become the number handed to the provider.
        if (ns >= 500000000ll) { g_up_pos = 0; g_up_count = 0; }   // >= 500 ms: a new sequence, never blended
        else if (ns > 100000ll)
        {
            g_src_up_last_ns.store(ns, std::memory_order_relaxed);
            g_up_ring[g_up_pos] = ns;
            g_up_pos = (g_up_pos + 1) % kUpSamples;
            if (g_up_count < kUpSamples) ++g_up_count;
            // [SRCMEAN 2026-11-30] MEAN, NOT MEDIAN - the median was the wrong statistic here, and the
            // measurement says why. The source interval distribution is BIMODAL: p10 = 19.0 ms, p50 = 25.4,
            // p90 = 31.8 (measured off the game chain in the 13:14 capture). A 9-sample MEDIAN lands in
            // whichever mode the window happens to sit in, so the published period swings between about 20
            // and about 31 ms - and that value is the only timing input the provider gets.
            // A RATE wants a MEAN. AMD says the same in one line: FSR3 frame pacing uses "the moving average
            // of the past seven frames ... to calculate a stable frame time". The window stays bounded, so a
            // spike still decays within the window instead of the ~22 frames an unbounded EMA needed - which
            // was the one real defect the median was brought in to fix, and being bounded is all it had to do.
            long long sum = 0;
            for (int i = 0; i < g_up_count; ++i) sum += g_up_ring[i];
            g_src_up_ns.store(sum / (long long)g_up_count, std::memory_order_relaxed);
        }
    }
    prev = now;
    g_src_up_frames.fetch_add(1ull, std::memory_order_relaxed);
}
unsigned long long source_frames_seen() { return g_src_up_frames.load(std::memory_order_relaxed); }
// [PHASE 2026-11-30] WHERE OUR PRESENT PATH ACTUALLY SPENDS ITS TIME.
//
// Why this exists. Four arms have now turned every documented knob - pacing (A), published period source (D),
// tag validity (C), return-value convention (E), resize ordering (F), present depth (G), and the source-period
// estimator (H). The first two of those produced the big wins; the rest moved nothing. Meanwhile the residual
// micro-stutter was attributed: measured over three sessions, only ~36% of the long on-screen intervals
// coincide with a slow game frame, so roughly two thirds happen inside OUR chain - and until now the only
// number we had for our own present path was PresentMon's aggregate `CPUBusy` (0.2-0.9 ms). An aggregate
// cannot name a phase, and a phase is what a fix needs.
//
// What this measures, and what it costs. QPC around each provider call on the presenting thread
// (xefgSwapChainTagFrameConstants, xefgSwapChainD3D12TagFrameResource, xefgSwapChainSetPresentId), summed and
// maxed over the same 600-tag window as the feed line, then reset. Ten QPC pairs per tagged frame is about
// 0.3 us - two orders of magnitude below the 0.2-1 ms this arm is chasing, and stated here so nobody later
// mistakes this instrument for a free one.
//
// HOW TO READ IT: `max` is the number that can cost a frame; `avg` says whether the cost is systematic or
// occasional. A phase whose max is milliseconds while its avg is tens of microseconds is an intermittent
// blocker, and that is a different fix from one that is uniformly slow.
long long g_ph_qpf = 0;
struct phase_acc { long long sum = 0, mx = 0; unsigned long long n = 0; };
phase_acc g_ph_const, g_ph_res, g_ph_pid;
// [PHASE-SAMPLE 2026-12-01] ONE TAG IN TEN. Ten QPC pairs per tagged frame is ~0.3 us - small, but it sits on the
// only present path this project has, and a cost that is small per frame is still a cost that was never asked for.
// Sampling every 10th tag (and saying so on the line) keeps 6 samples per 600-tag window per phase, which is
// enough for an avg/max read while cutting the measuring cost by 10x. `g_ph_sample` is set once at the top of
// tag_frame so the three sites below cannot disagree about which frame is being measured.
bool g_ph_sample = false;
unsigned long long g_ph_tags = 0ull;
static long long phase_now()
{
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    if (g_ph_qpf == 0) { LARGE_INTEGER q{}; if (QueryPerformanceFrequency(&q)) g_ph_qpf = q.QuadPart; }
    return t.QuadPart;
}
static void ph_add(phase_acc &a, long long dq)
{
    if (dq < 0) return;
    a.sum += dq;
    if (dq > a.mx) a.mx = dq;
    ++a.n;
}
static void ph_line(unsigned long long frame)
{
    const double us = (g_ph_qpf > 0) ? (1000000.0 / (double)g_ph_qpf) : 0.0;
    const double c_avg = g_ph_const.n ? (double)g_ph_const.sum / (double)g_ph_const.n * us : 0.0;
    const double r_avg = g_ph_res.n ? (double)g_ph_res.sum / (double)g_ph_res.n * us : 0.0;
    const double p_avg = g_ph_pid.n ? (double)g_ph_pid.sum / (double)g_ph_pid.n * us : 0.0;
    char l[460];
    snprintf(l, sizeof l, "[MGPU][XFG][PHASE] present cost, window ending f=%llu: tag_const avg=%.0f max=%.0f us | "
             "tag_res avg=%.0f max=%.0f us (n=%llu) | set_present_id avg=%.0f max=%.0f us. "
             "avg = systematic, max = the one that can cost a frame. Sampled 1 tag in 10; n= is the sample count.",
             frame, c_avg, (double)g_ph_const.mx * us,
             r_avg, (double)g_ph_res.mx * us, g_ph_res.n,
             p_avg, (double)g_ph_pid.mx * us);
    diag::info(l);
    g_ph_const = {};
    g_ph_res = {};
    g_ph_pid = {};
}

// [SRCUP2 2026-11-30] THE SLOT-REUSE GUARD FOR RV_UNTIL_NEXT_PRESENT.
//
// Depth and vectors are now tagged UNTIL_NEXT_PRESENT, which promises the provider that the CONTENTS survive
// until the next Present. Depth is the witness: the consume ring hands out tex_depth[ii] and tex_mvec_r[ii] on
// the same slot, so one counter covers both.
//
// What this proves, and what it does NOT: it measures OUR side of the promise - how many frames pass before the
// same texture is handed over again. It cannot see when the provider reads. A distance of 1 is exactly the
// boundary the promise names; 0 means the same texture was rewritten two frames running, which breaks it.
//
// XeFGSlotFault=1 forces the first three observations to a distance of 0, so the alert is SEEN to fire. A guard
// that has never been watched speaking is indistinguishable from a guard that returns true.
struct slot_watch_t { const void *res; unsigned long long frame; };
slot_watch_t       g_slot_watch[8];
unsigned long long g_slot_seen = 0ull, g_slot_min = 0ull, g_slot_min_clean = 0ull;
unsigned long long g_slot_d1 = 0ull, g_slot_d2 = 0ull, g_slot_d3 = 0ull;
// [GUIDE 2026-12-01] The incomingState actually handed over for the two guide resources, recorded at the tag site
// so the periodic `tags=` line reports the value that was used, not a recommendation. (L763 requires a VALID state;
// L767-768 recommends NON_PIXEL_SHADER_RESOURCE = 0x40 for UNTIL_NEXT_PRESENT, and we hand over whatever the unpack
// left the texture in - printing the number is what makes that a fact instead of an assumption.)
std::atomic<unsigned> g_xfg_last_depth_state{0u};
std::atomic<unsigned> g_xfg_last_mvec_state{0u};

bool               g_slot_warned = false;
void note_guide_texture(const void *res, unsigned long long frame)
{
    if (res == nullptr) return;
    int free_i = -1;
    for (int i = 0; i < 8; ++i)
    {
        if (g_slot_watch[i].res == res)
        {
            unsigned long long d = (frame > g_slot_watch[i].frame) ? (frame - g_slot_watch[i].frame) : 0ull;
            // [GUIDE 2026-12-01] The XeFGSlotFault injection that used to force the first three distances to 0 is
            // GONE. It was our own gauge self-test, it shipped ON in mgpu.ini, and it printed a "SLOT REUSE
            // VIOLATION" that was not one (A1/A1b: bucket `1: 3`, all three from the injection; A2 with the key
            // off: `1: 0`). A gauge that manufactures the condition it reports is not a gauge.
            if (g_slot_min == 0ull || d < g_slot_min) g_slot_min = d;
            if (g_slot_min_clean == 0ull || d < g_slot_min_clean) g_slot_min_clean = d;
            if (d <= 1ull) ++g_slot_d1; else if (d == 2ull) ++g_slot_d2; else ++g_slot_d3;
            ++g_slot_seen;
            g_slot_watch[i].frame = frame;
            if (d <= 1ull && !g_slot_warned)
            {
                g_slot_warned = true;
                char lg[400];
                snprintf(lg, sizeof lg, "[MGPU][XFG][HO] SLOT REUSE VIOLATION: the same guide texture was handed over "
                         "again after %llu frame(s) (frame %llu). RV_UNTIL_NEXT_PRESENT promises the contents live "
                         "until the NEXT present, so anything below 1 breaks the promise to the provider. "
                         "XeFGSlotFault=1 causes exactly this line on purpose.",
                         d, frame);
                diag::warn(lg);
            }
            if ((g_slot_seen % 600ull) == 1ull)
            {
                char ls[460];
                snprintf(ls, sizeof ls, "[MGPU][XFG][HO] slot reuse: n=%llu distance=%llu min=%llu min_clean=%llu | "
                         "1: %llu, 2: %llu, 3+: %llu. The promise RV_UNTIL_NEXT_PRESENT names is 'contents alive "
                         "until the next present' = distance >= 1; 2+ is margin, 1 is exactly the boundary, 0 is a "
                         "violation. min_clean excludes XeFGSlotFault injections. Depth is the witness; vectors "
                         "share the slot.",
                         g_slot_seen, d, g_slot_min, g_slot_min_clean, g_slot_d1, g_slot_d2, g_slot_d3);
                diag::info(ls);
            }
            return;
        }
        if (g_slot_watch[i].res == nullptr && free_i < 0) free_i = i;
    }
    if (free_i >= 0) { g_slot_watch[free_i].res = res; g_slot_watch[free_i].frame = frame; }
}


// [GUIDE 2026-12-01] read_turnstile_cfg() AND XeFGCarryMul ARE DELETED - measured, not assumed.
// The multiplier could only ever touch frames whose guides did not move, and on this title those are exactly the
// frames whose motion vectors are all ZERO: [R486] reports zero=100.0% |x| mean=0.0000 at f=301 and f=602, and
// the first real vectors arrive at f=903 (fresh=1). Scaling zero by 0.5 or by 1.0 is the same picture - which is
// why the operator, running XeFGCarryMul=1.0, saw no difference. The carried counter stays in the tags= line:
// it is the measurement that proved this, and it costs nothing.

// [FEED 2026-11-29] XeFGFeed, read at the arm and re-read every 600 tags (an ini edit is an arm,
// not a rebuild). Bits: 1 jitter, 2 the game's mvecScale, 4 the game's matrices, 8 frameRenderTime.
void read_feed_cfg(bool verbose)
{
    wchar_t ip[MAX_PATH]; char pth[MAX_PATH] = { 0 }; char raw[24] = { 0 };
    int open_err = -1; long nbytes = 0;
    auto take_raw = [](char *dst, size_t n, const char *src)
    {
        size_t i = 0;
        for (; i + 1u < n && src[i] != 0 && src[i] != '\r' && src[i] != '\n' && src[i] != ' '; ++i)
            dst[i] = src[i];
        dst[i] = '\0';
    };
    const unsigned was = g_feed_mask.load(std::memory_order_relaxed);
    unsigned m = was;
    if (ini_path(ip, MAX_PATH))
    {
        WideCharToMultiByte(CP_ACP, 0, ip, -1, pth, (int)sizeof pth, nullptr, nullptr);
        FILE *f = nullptr;
        open_err = _wfopen_s(&f, ip, L"rb");
        if (open_err == 0 && f != nullptr)
        {
            std::vector<char> buf(config::MAX_BYTES + 2u, '\0');
            const size_t got = fread(buf.data(), 1, config::MAX_BYTES + 1u, f);
            fclose(f);
            nbytes = (long)got;
            if (got <= config::MAX_BYTES)
            {
                buf[got] = '\0';
                const char *v = config::find(buf.data(), got, "XeFGFeed");
                m = 0u;
                if (v != nullptr)
                {
                    take_raw(raw, sizeof raw, v);
                    // [AUTO 2026-11-29 12:3x] "auto" = every field the title states, per field, with the
                    // same per-field fallbacks the numbered bits already use. One word instead of bit arithmetic.
                    if (_strnicmp(raw, "auto", 4) == 0) m = 31u;
                    else
                    {
                        const int iv = atoi(v);
                        if (iv >= 0 && iv <= 31) m = (unsigned)iv;
                        else snprintf(raw, sizeof raw, "%s(out-of-range)", raw);
                    }
                }
            }
        }
    }
    g_feed_mask.store(m, std::memory_order_relaxed);
    if (verbose || m != was)
    {
        char bits[80] = { 0 };
        snprintf(bits, sizeof bits, "%s%s%s%s%s",
                 (m & 1u) ? "jitter " : "", (m & 2u) ? "mvecScale " : "",
                 (m & 4u) ? "proj " : "", (m & 8u) ? "frameTime " : "",
                 (m & 16u) ? "view" : "");
        char l[400];
        snprintf(l, sizeof l, "[MGPU][XFG][HO] ini probe%s: path=%s open_err=%d bytes=%ld | XeFGFeed=%s -> %u [%s] "
                 "(bits 1 jitter, 2 the title's mvecScale, 4 derived proj, 8 frameRenderTime, 16 the title's view; "
                 "0 = before; 'auto' = all of them).",
                 (m != was) ? " (CHANGED)" : "", pth, open_err, nbytes, raw, m, (m == 0u) ? "none" : bits);
        diag::info(l);
    }
}

unsigned feed_mask() { return g_feed_mask.load(std::memory_order_relaxed); }
bool inverted_depth() { return g_inverted != 0u; }

// [R440 2026-11-30] THE ~1 Hz PROVIDER CALL ON THE PRESENT THREAD, MADE SWITCHABLE.
//
// Why this exists as a key rather than as a comment. present_frame calls
// xefgSwapChainGetLastPresentStatus once every 30 presents (about 0.8 s at this title's rate)
// to keep the HUD's generation figure fresh, and that call is the ONLY thing in the whole
// present path that enters libxess_fg at a rate near the 1 Hz the operator reports. Whether it
// costs a frame cannot be answered by reading the code - it is inside the provider, and the
// provider is presenting on its own thread at the same time. So one key removes exactly that
// call and nothing else: XeFGStatusProbe=0. Absent = 1 (the shipped behaviour).
std::atomic<int> g_status_probe{ -1 };
bool status_probe_on()
{
    const int v = g_status_probe.load(std::memory_order_relaxed);
    if (v >= 0) return v != 0;
    bool on = true;
    wchar_t path[MAX_PATH];
    if (ini_path(path, MAX_PATH))
    {
        FILE *f = nullptr;
        if (_wfopen_s(&f, path, L"rb") == 0 && f != nullptr)
        {
            std::vector<char> buf(config::MAX_BYTES + 2u, '\0');
            const size_t got = fread(buf.data(), 1, config::MAX_BYTES + 1u, f);
            fclose(f);
            if (got <= config::MAX_BYTES)
            {
                buf[got] = '\0';
                const char *k = config::find(buf.data(), got, "XeFGStatusProbe");
                if (k != nullptr && atoi(k) == 0) on = false;
            }
        }
    }
    g_status_probe.store(on ? 1 : 0, std::memory_order_relaxed);
    return on;
}
// [GUIDE 2026-12-01] set_hudless()/hudless_wanted() are deleted together with the HUD-less tag they served.

bool tag_frame(ID3D12GraphicsCommandList *cl, unsigned long long frame,
               ID3D12Resource *color, D3D12_RESOURCE_STATES color_state,
               unsigned color_w, unsigned color_h,
               ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state,
               unsigned depth_w, unsigned depth_h,
               ID3D12Resource *mvec, D3D12_RESOURCE_STATES mvec_state,
               unsigned mvec_w, unsigned mvec_h,
               const float view[16], const float proj[16],
               const feed &fd,
               bool reset_history)
{
    if (!g_ho_live.load(std::memory_order_relaxed) || cl == nullptr) return false;
    apply_live();   // [HOT] the panel's on/off and multiplier land here, on the display thread
    char l[300];
    if (mvec == nullptr || depth == nullptr)
    {
        static unsigned long long skipped = 0;
        if ((++skipped % 600ull) == 1ull)
        {
            snprintf(l, sizeof l, "[MGPU][XFG][HO] tag skipped on incomplete input x%llu "
                     "(mvec=%s depth=%s): 1x passthrough, sequence not spent.",
                     skipped, mvec ? "ok" : "NULL", depth ? "ok" : "NULL");
            diag::info(l);
        }
        return false;
    }
    // [S4 2026-11-29, revised 06:4x] THE TURNSTILE IS OFF BY DEFAULT, AND WHY.
    //
    // The first version refused to tag a present whose guides had not been refreshed and
    // left that present in the chain. Measured the same hour (PBZ, native frame generation
    // ON): the provider answered genResult = -12 (MISMATCH_INPUT_RESOURCES, "input resources
    // does not meet requirements based on UI Mode") from the first refusal onward, and
    // framesPresented stayed 1 for the rest of the run. Its contract is per PRESENT, not per
    // tagged frame: once generation is enabled, every present has to carry the same inputs.
    // Refusing to tag is therefore not a per-frame "do not interpolate" mechanism.
    //
    // What the turnstile still does is MEASURE: a present whose depth or vector note did not
    // move since the previous one is a carried-guide frame. On such a frame the motion is
    // the previous frame's. [GUIDE 2026-12-01] The multiplier that used to scale exactly those frames (XeFGCarryMul)
    // for exactly those presents. XeFGSkip=1 restores the refusing behaviour for an A/B.
    const bool fresh = (g_ho_depth_seq != g_ho_seen_depth) && (g_ho_mvec_seq != g_ho_seen_mvec);
    // [PHASE-SAMPLE 2026-12-01] one tag in ten is measured; see the note beside g_ph_sample.
    ++g_ph_tags;
    g_ph_sample = ((g_ph_tags % 10ull) == 1ull);
    static unsigned long long cfg_tick = 0ull;
    if (!g_ho_skip_init) { g_ho_skip_init = true; read_feed_cfg(true); }
    else if ((++cfg_tick % 600ull) == 0ull) { read_feed_cfg(false); }
    // [GUIDE 2026-12-01] THE XeFGSkip REFUSAL IS DELETED. It was our own "do not spend a present id when the guides
    // did not move" gate, and the measurement that killed it is in the comment above: once generation is enabled the
    // provider's contract is per PRESENT, so a refused present makes every later one answer -12 and the picture
    // stays 1x for the rest of the run. A mechanism that turns a one-frame condition into a permanently wrong arm
    // is not a safeguard. `fresh` and the carried counter stay: they are what XeFGRealOnly reads, and they are
    // measurement, not a gate.
    // [GUIDE 2026-12-01] L798/L853, AS AN ASSERTION INSTEAD OF A HOPE.
    //
    // "motion vectors and depth have the same resourceSize" is a hard requirement of the tag contract, and the
    // library's own sentence for breaking it is the one this project already met once in 2026-10 ("motion vector
    // and depth resource resolutions must match"). Until now the two extents were handed over unchecked, and the
    // only thing that ever exercised the mismatch was our own deleted fault injection. A frame that would violate
    // it is now refused by name: the present goes out 1x, the sequence is not spent, and the line says both sizes.
    if (depth_w != mvec_w || depth_h != mvec_h)
    {
        static unsigned long long bad_extent = 0ull;
        if ((++bad_extent % 600ull) == 1ull)
        {
            snprintf(l, sizeof l, "[MGPU][XFG][HO] tag REFUSED: depth is %ux%u and motion vectors are %ux%u - the "
                     "guide requires the same resourceSize for both (L798, L853), and a mismatched pair is what "
                     "makes the library answer INCORRECT_INPUT_RESOURCES. This present goes out 1x and no present "
                     "id is spent. x%llu.", depth_w, depth_h, mvec_w, mvec_h, bad_extent);
            diag::warn(l);
        }
        return false;
    }
    if (fresh) { g_ho_seen_depth = g_ho_depth_seq; g_ho_seen_mvec = g_ho_mvec_seq; }
    else ++g_ho_carried;   // this present rides on the previous frame's guides
    const uint32_t id = ++g_ho_seq;
    bool ok = true;
    // [SRCUP 2026-11-30] THE VALIDITY IS AN ARGUMENT, NOT A CONSTANT BURIED IN THE LAMBDA.
    // It used to be hard-wired to ONLY_NOW here while the HUDLESS tag line printed "validity
    // UNTIL_NEXT_PRESENT" - a label that did not come from the site that chose the value, which is the exact
    // failure this project already wrote down as P6. The choice is load-bearing, not cosmetic: the guide
    // (L703-706) says ONLY_NOW makes XeSS-FG record a copy, UNTIL_NEXT_PRESENT lets it defer or avoid one.
    // Whoever flips it must be able to see which one is in force, so every printed name below is derived
    // from this parameter and from nothing else.
    auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource *res,
                   D3D12_RESOURCE_STATES st, unsigned w, unsigned h,
                   xefg_swapchain_resource_validity_t val)
    {
        if (res == nullptr) return;   // optional input absent: the library decides
        xefg_swapchain_d3d12_resource_data_t rd = {};
        rd.type = type;
        rd.validity = val;
        rd.resourceBase = { 0, 0 };
        rd.resourceSize = { w, h };
        rd.pResource = res;
        rd.incomingState = st;
        const long long pq0 = g_ph_sample ? phase_now() : 0;
        const xefg_swapchain_result_t r = efg_tag_res(
            g_ctx, (val == XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT) ? nullptr : cl, id, &rd);
        if (g_ph_sample) ph_add(g_ph_res, phase_now() - pq0);
        if (!efg_ok(r, "TagFrameResource"))
        {
            ok = false;
            if (g_ho_tag_fails < 5u)
            {
                snprintf(l, sizeof l, "[MGPU][XFG][HO] tag type=%d f=%llu returned %d.",
                         (int)type, frame, (int)r);
                diag::warn(l);
            }
            ++g_ho_tag_fails;
        }
    };
    // The interpolation region is the whole back buffer, so its extent comes from
    // the RESOURCE, not from a caller constant. The caller used to hand in the
    // depth extent here; that is the bug this line also records (once per run, so
    // the reading is visible even when the two agree).
    {
        unsigned cw = color_w, ch = color_h;
        if (color != nullptr)
        {
            const D3D12_RESOURCE_DESC cd = color->GetDesc();
            cw = (unsigned)cd.Width;
            ch = (unsigned)cd.Height;
        }
        if (cw != 0u && ch != 0u)
        {
            static bool said = false;
            if (!said)
            {
                said = true;
                snprintf(l, sizeof l, "[MGPU][XFG][HO] BACKBUFFER REGION %ux%u (caller said %ux%u, "
                         "resource %s) - uiMode NONE: the back buffer is the interpolated region, and no UI or "
                         "HUD-less texture is tagged (that needs UI composition, which this build does not enable).",
                         cw, ch, color_w, color_h, (color != nullptr) ? "present" : "absent");
                diag::info(l);
            }
            color_w = cw;
            color_h = ch;
        }
    }
    (void)color_state;   // only the region is read for BACKBUFFER; state is not used
    {
        // XeFGMvScaleMul: the reference tree's one tuning key (default 1.0 = exactly
        // the behaviour every earlier run had). Read once; NaN-safe by range.
        static float mv_mul = -1.0f;
        if (mv_mul < 0.0f)
        {
            mv_mul = 1.0f;
            wchar_t ip[MAX_PATH];
            if (ini_path(ip, MAX_PATH))
            {
                FILE *f = nullptr;
                if (_wfopen_s(&f, ip, L"rb") == 0 && f != nullptr)
                {
                    std::vector<char> buf(config::MAX_BYTES + 2u, '\0');
                    const size_t got = fread(buf.data(), 1, config::MAX_BYTES + 1u, f);
                    fclose(f);
                    if (got <= config::MAX_BYTES)
                    {
                        buf[got] = '\0';
                        const char *v = config::find(buf.data(), got, "XeFGMvScaleMul");
                        if (v != nullptr)
                        {
                            const float fv = (float)atof(v);
                            if (fv >= 0.1f && fv <= 4.0f) mv_mul = fv;
                        }
                    }
                }
            }
            snprintf(l, sizeof l, "[MGPU][XFG][HO] motionVectorScale multiplier=%g "
                     "(XeFGMvScaleMul; 1 = 2/render-extent, the reference default).", mv_mul);
            diag::info(l);
        }
        xefg_swapchain_frame_constant_data_t cd = {};
        // [FEED 2026-11-29] four values the build used to assume. Bit off, or the game did not
        // state it for THIS frame, and the previous constant is fed unchanged - the arm with
        // XeFGFeed absent is bit-identical to before.
        const unsigned fm = g_feed_mask.load(std::memory_order_relaxed);
        const bool f_jit = (fm & 1u) && fd.jitter != nullptr;
        const bool f_mvs = (fm & 2u) && fd.mvscale != nullptr;
        const bool f_proj = (fm & 4u) && fd.proj != nullptr;
        const bool f_view = (fm & 16u) && fd.view != nullptr;
        const bool f_tim = (fm & 8u) && fd.frame_ms > 0.0f;
        memcpy(cd.viewMatrix, f_view ? fd.view : view, sizeof cd.viewMatrix);
        memcpy(cd.projectionMatrix, f_proj ? fd.proj : proj, sizeof cd.projectionMatrix);
        if (f_jit) { cd.jitterOffsetX = fd.jitter[0]; cd.jitterOffsetY = fd.jitter[1]; }
        // [CONTRACT 2026-11-29, CORRECTED 11:56] BIT 2 IS A TRANSPORT, NOT A CONVERSION.
        // The provider takes motion vectors in PIXEL SPACE unless the swap chain was created with
        // XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY - and this one is not (initFlags carries
        // INVERTED_DEPTH only, xess_fg.cpp init). Intel's guide says it in three places: L809
        // "screen-space motion in pixels from the current frame to the previous frame", L672 "can be
        // in normalized device coordinates (NDC) or pixel space" (the flag is the opt-in), and the
        // sample at L915 "motion vectors are in pixels and don't need to be scaled" -> scale = 1.
        // So the title's own mvecScale IS the factor from what it wrote to pixels, and it is fed as
        // stated. The old 2/extent (pixels -> NDC) made every vector 1/1280 of its size on this
        // title (2/2562), i.e. no motion compensation at all - the cross-fade that looks like jelly.
        //   1 = declared 1.0  -> already pixels: fed as 1
        //   2 = declared the resource's own extent -> normalized input: fed as that extent
        //   3 = another positive value -> drawn as stated
        //   4 = unusable (not finite, not positive) -> NOT fed; legacy stays and the line says so
        // [AUTO 2026-11-29 12:5x] THE FALLBACK IS THE API DEFAULT, NOT A MAGIC CONSTANT: the provider grid
        // is pixel space (no USE_NDC_VELOCITY), so 1 = "the vectors are already pixels" - what Intel's own
        // sample sets. The old 2/extent was the NDC assumption A4 disproved.
        const float legacy_sx = 1.0f * mv_mul;
        const float legacy_sy = 1.0f * mv_mul;
        unsigned mvs_case = 0u;
        float sx = legacy_sx, sy = legacy_sy;
        if ((fm & 2u) != 0u)
        {
            const bool fin = (fd.mvscale != nullptr) &&
                             (fd.mvscale[0] == fd.mvscale[0]) && (fd.mvscale[1] == fd.mvscale[1]) &&
                             (fd.mvscale[0] > 0.0f) && (fd.mvscale[1] > 0.0f) &&
                             (fd.mvscale[0] < 1.0e6f) && (fd.mvscale[1] < 1.0e6f);
            if (!fin) mvs_case = 4u;
            else
            {
                const float d1x = fabsf(fd.mvscale[0] - 1.0f), d1y = fabsf(fd.mvscale[1] - 1.0f);
                const float dnx = fabsf(fd.mvscale[0] - (float)mvec_w) / (float)((mvec_w != 0u) ? mvec_w : 1u);
                const float dny = fabsf(fd.mvscale[1] - (float)mvec_h) / (float)((mvec_h != 0u) ? mvec_h : 1u);
                mvs_case = ((d1x <= 1.0e-4f) && (d1y <= 1.0e-4f)) ? 1u
                         : ((dnx <= 1.0e-3f) && (dny <= 1.0e-3f)) ? 2u : 3u;
                sx = fd.mvscale[0] * mv_mul;
                sy = fd.mvscale[1] * mv_mul;
            }
        }
        cd.motionVectorScaleX = sx;
        cd.motionVectorScaleY = sy;
        // [CONTRACT] "never silently use a constant": when bit 2 is on and the declaration is not
        // one of the two expected forms, that is said out loud, once, by name.
        if (((fm & 2u) != 0u) && (mvs_case == 3u || mvs_case == 4u))
        {
            static bool said3 = false, said4 = false;
            if (mvs_case == 3u && !said3)
            {
                said3 = true;
                char lw[300];
                snprintf(lw, sizeof lw, "[MGPU][XFG][HO] CONTRACT ODDITY: the title declares mvecScale %g, %g, which is "
                         "neither 1 (pixels) nor the vector resource's %ux%u (normalized). It is fed as stated "
                         "(%g, %g) because the conversion is general - verify the picture before trusting it.",
                         (double)fd.mvscale[0], (double)fd.mvscale[1], mvec_w, mvec_h, (double)sx, (double)sy);
                diag::warn(lw);
            }
            if (mvs_case == 4u && !said4)
            {
                // NOT ON THE FIRST FRAMES. The calibrator publishes its table a moment after the
                // first evaluate, so "no table yet" is the normal startup state, not a contract
                // fault. Warn only once the table HAS been seen and is unusable, or once 1200
                // tags have gone by without ever seeing one.
                if (!fd.have_table) ++g_feed_notable;
                if (fd.have_table || g_feed_notable > 1200ull)
                {
                    said4 = true;
                    diag::warn("[MGPU][XFG][HO] CONTRACT UNUSABLE: XeFGFeed bit 2 is on but the title states no usable "
                               "mvecScale (not finite, or not positive). The PIXEL DEFAULT (1) is kept - this run "
                               "does NOT test the declared scale. Check [R101] for whether the table was published.");
                }
            }
        }
        // [SRCUP 2026-11-30] WHICH PERIOD GOES OUT, resolved ONCE here and handed to both consumers (the
        // provider's constant block and g_src_period_ns) so the two cannot disagree. [GUIDE 2026-12-01] the
        // upstream-period switch is DELETED: frameRenderTime is the tag interval, which every measured arm used. If the gauge has no
        // sample yet (first frames, or the game thread never called in) it falls back to the tag interval
        // rather than inventing a period - the log's up(0) is the tell that the gauge was silent.
        const long long up_ns  = g_src_up_ns.load(std::memory_order_relaxed);
        const bool      use_up = false;   // [GUIDE 2026-12-01] the upstream-period switch is deleted: always the tag interval
        const long long pub_ns = use_up ? up_ns : (long long)((double)fd.frame_ms * 1000000.0);
        if (f_tim) cd.frameRenderTime = use_up ? (float)((double)up_ns / 1000000.0) : fd.frame_ms;
        // [SRCPERIOD 2026-11-30] publish the same interval to whichever pacer is armed. One measurement, two
        // consumers: the provider's constant block AND its own scheduler. Publishing here means the pacer sees
        // the interval of the frame actually being tagged, not a median of the last fifteen.
        if (pub_ns > 0)
            g_src_period_ns.store(pub_ns, std::memory_order_relaxed);
        // [GUIDE 2026-12-01] The library-log scene-change consume that stood here is deleted together with the
        // parser that fed it (it never produced a single notice on this rig). `reset_history` now comes only from
        // the caller (gpu1_context: the provider's own reset flag) - the guide's own arrangement (L890-891).
        // [RESET 2026-11-30] the reason travels WITH the frame that carries it: consumed here, never carried over.
        // "none" is a real answer (the arm's initial reset would otherwise be blamed on a gap), and the counter
        // lets a run be summarised without re-reading every line.
        // [R3-1 2026-12-01] GUIDE L890-891 IS AN OBLIGATION ON THE APPLICATION: "The application should set
        // resetHistory during scene cuts and camera teleports." Until this line, this project set it on the
        // first three frames of the stream and never again (gpu1_context.cpp:28435 passes (f < 3)), so every
        // cut, teleport and load after startup reached the provider unflagged. The gap heuristic that used to
        // cover this was deleted on 2026-12-01 on the evidence "it never fired in steady state" - true, and
        // beside the point: steady state was never the case it existed for.
        //
        // THE TRIGGER IS THE ONE EVENT THAT MEANS "THE WORLD JUMPED" AND THAT WE CANNOT FAKE: a source-frame
        // gap far outside the measured cadence. `g_src_up_last_ns` is stamped on the GAME's render thread
        // (note_source_frame), so the present loop cannot manufacture it by being slow - if it were stamped
        // here, our own 24 ms present would be indistinguishable from a teleport.
        //
        // THE THRESHOLD IS THE DELETED RULE'S OWN NUMBERS (3x the bounded mean, 100 ms floor), kept because
        // they were chosen against the same measured distribution: the old arm's steady-state maximum was
        // 56 ms, so this stays silent in normal play and speaks on a load or a teleport. The mean is the same
        // 9-sample bounded mean the provider gets, so the two cannot drift apart.
        if (!reset_history && g_gap_floor_ms != 0u)   // [KEYS] 0 = the gap trigger is off
        {
            const long long kGapFloorNs = (long long)g_gap_floor_ms * 1000000ll;
            const long long up_raw = g_src_up_last_ns.load(std::memory_order_relaxed);
            const long long up_avg = g_src_up_ns.load(std::memory_order_relaxed);
            long long thr = (up_avg > 0) ? up_avg * 3 : kGapFloorNs;
            if (thr < kGapFloorNs) thr = kGapFloorNs;
            if (up_raw >= thr)
            {
                reset_history = true;
                g_reset_reason.store((unsigned)RESET_GAP, std::memory_order_release);
                const unsigned long long g = g_gap_resets.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
                // Said immediately the first five times and then every sixtieth, so a run whose load phase
                // resets on every frame still has a bounded log and a complete count.
                if (g <= 5ull || (g % 60ull) == 0ull)
                {
                    char lg[300];
                    snprintf(lg, sizeof lg, "[MGPU][XFG][HO] GAP RESET #%llu: source gap %.1f ms >= threshold "
                             "%.1f ms (mean %.1f ms) - resetHistory set for f=%llu (guide L890-891: cuts and "
                             "teleports).", g, (double)up_raw / 1000000.0, (double)thr / 1000000.0,
                             (double)up_avg / 1000000.0, frame);
                    diag::info(lg);
                }
            }
        }
        unsigned rreason = g_reset_reason.exchange((unsigned)RESET_NONE, std::memory_order_acq_rel);
        if (reset_history && rreason == (unsigned)RESET_NONE) rreason = (unsigned)RESET_ARM;
        if (!reset_history) rreason = (unsigned)RESET_NONE;
        if (reset_history && rreason < (unsigned)RESET_COUNT)
            g_reset_n[rreason].fetch_add(1ull, std::memory_order_relaxed);
        cd.resetHistory = reset_history ? 1u : 0u;
        // [CONTRACT] double compensation: a title that says MvecJittered=1 has already baked the
        // jitter into its vectors, so feeding jitterOffset on top compensates twice. The fix is an
        // arm-time one (the JITTERED_MV init flag), so this can only say so, loudly, once.
        static bool dbl_said = false;
        if (f_jit && fd.mv_jittered && !dbl_said)
        {
            dbl_said = true;
            diag::warn("[MGPU][XFG][HO] CONTRACT CONFLICT: the title declares MvecJittered=1 (its vectors already "
                       "carry the jitter) while XeFGFeed asks for the stated jitter - that compensates twice. Drop "
                       "bit 1 (XeFGFeed without 1) on this title; JITTERED_MV is an arm-time init flag.");
        }
        if ((++g_feed_lines % 600ull) == 1ull)
        {
            char lf[768];
            // [SRC 2026-11-30] THE LABELS COME FROM WHAT WAS ACTUALLY HANDED OVER, NOT FROM THE MASK.
            // The 05:07 arm printed `proj=stated-t` while the matrix was frozen, and this line would have printed
            // `proj=derived` while identity was being fed - a label that does not come from the site that chose the
            // value is an assertion the code cannot back. fd.proj/fd.view are only set when the value is applied.
            const char *proj_src = fd.proj ? (fd.proj_stated ? "stated-t" : "derived")
                                 : (fd.cam_stale ? "identity(stale)" : (fd.cam_absent ? "identity(no-camera)" : "identity(mask)"));
            const char *view_src = fd.view ? "game"
                                 : (fd.cam_stale ? "identity(stale)" : (fd.cam_absent ? "identity(no-camera)" : "identity(mask)"));
            const char *cam_src  = fd.cam_stale ? "stale" : (fd.cam_absent ? "absent" : "live");
            snprintf(lf, sizeof lf, "[MGPU][XFG][HO] feed f=%llu mask=%u: jitter=%s(%g, %g) mvecScale=%s(%g, %g) "
                     "frameTime=%s(%g ms) period=%s up(%g) upraw(%g) tag(%g) upn(%llu) view=%s proj=%s | cam=%s reset=%s gap=%llu | fallback would be jitter(0, 0), "
                     "mvecScale(%g, %g), 0 ms, identity matrices.",
                     frame, fm, f_jit ? (fd.jit_from_matrix ? "matrix" : "game") : "zero", (double)cd.jitterOffsetX, (double)cd.jitterOffsetY,
                     f_mvs ? "rule" : "legacy", (double)cd.motionVectorScaleX, (double)cd.motionVectorScaleY,
                     f_tim ? "measured" : "zero", (double)cd.frameRenderTime,
                     use_up ? "upstream" : "tag",
                     (double)((double)up_ns / 1000000.0),
                     (double)((double)g_src_up_last_ns.load(std::memory_order_relaxed) / 1000000.0),
                     (double)fd.frame_ms, source_frames_seen(),
                     view_src, proj_src, cam_src,
                     (cd.resetHistory != 0u) ? reset_name_impl(rreason) : "none",
                     g_gap_resets.load(std::memory_order_relaxed),
                     (double)legacy_sx, (double)legacy_sy);
            diag::info(lf);
            ph_line(frame);
            if (f_proj || f_view)
            {
                // A matrix that is fed without a digest of its numbers cannot be argued about later, so
                // one line carries the two values a wrong convention always shows up in: the projection's
                // [0][0]/[1][1] (aspect and fov) and the view's bottom row (the translation).
                char lm[400];
                // [CAM 2026-11-29] row3 alone cannot tell a real view from the identity on this title:
                // the game states the camera POSITION as ~0 in every sample (UE5 camera-relative), so the
                // translation is ~0 either way. row0 carries the rotation, which is what the view IS here.
                snprintf(lm, sizeof lm, "[MGPU][XFG][HO] matrices f=%llu: proj[0][0]=%g proj[1][1]=%g proj[2][2]=%g "
                         "proj[3][2]=%g | view row0 = %g %g %g %g | view row3 = %g %g %g %g.",
                         frame, (double)cd.projectionMatrix[0], (double)cd.projectionMatrix[5],
                         (double)cd.projectionMatrix[10], (double)cd.projectionMatrix[14],
                         (double)cd.viewMatrix[0], (double)cd.viewMatrix[1],
                         (double)cd.viewMatrix[2], (double)cd.viewMatrix[3],
                         (double)cd.viewMatrix[12], (double)cd.viewMatrix[13],
                         (double)cd.viewMatrix[14], (double)cd.viewMatrix[15]);
                diag::info(lm);
            }
            static const char *const kcase[] = { "bit off", "declares pixels (1.0)", "declares the resource extent",
                                                 "declares another positive value", "declaration unusable" };
            char lc[900];
            snprintf(lc, sizeof lc, "[MGPU][XFG][HO] contract: declares[%s mvecScale %s] -> provider[motionVectorScale "
                     "(case %u: %s) %g, %g | jitter %s | JITTERED_MV=0 HIGH_RES_MV=0 INVERTED_DEPTH=%u]. EACH CHOICE: "
                     "mvecScale is TRANSPORTED as stated (the provider grid is PIXEL space; USE_NDC_VELOCITY is not "
                     "set), never converted; MvecJittered=%d so feeding the "
                     "stated jitter is %s; MVLowRes=%d so the vectors are at the render extent and HIGH_RES_MV stays 0; "
                     "DepthInverted=%d is the TITLE's statement and is NOT passed through - the depth we hand over has "
                     "crossed the funnel and transport, and [R244] measures its polarity at the other end.",
                     fd.have_table ? "table" : "NO TABLE", fd.mvscale ? "stated" : "not stated",
                     mvs_case, kcase[(mvs_case <= 4u) ? mvs_case : 0u], (double)cd.motionVectorScaleX, (double)cd.motionVectorScaleY,
                     f_jit ? "stated (fed)" : "not fed", g_inverted,
                     fd.mv_jittered ? 1 : 0, fd.mv_jittered ? "NOT safe on this title" : "safe",
                     fd.mv_low_res ? 1 : 0, fd.depth_inverted ? 1 : 0);
            diag::info(lc);
        }
        const long long pc0 = g_ph_sample ? phase_now() : 0;
        const xefg_swapchain_result_t r = efg_tag_const(g_ctx, id, &cd);
        if (g_ph_sample) ph_add(g_ph_const, phase_now() - pc0);
        if (!efg_ok(r, "TagFrameConstants"))
        {
            ok = false;
            if (g_ho_tag_fails < 5u)
            {
                snprintf(l, sizeof l, "[MGPU][XFG][HO] tag constants f=%llu returned %d.",
                         frame, (int)r);
                diag::warn(l);
            }
            ++g_ho_tag_fails;
        }
    }
    // [GUIDE 2026-12-01] The XeFGFault half-size injection that stood here is deleted (tombstone above the
    // globals). Depth is tagged at its real extent, and what the arm relies on instead is the guide's own
    // requirement that depth and motion vectors carry the same resourceSize (L798, L853).
    g_xfg_last_depth_state.store((unsigned)depth_state, std::memory_order_relaxed);
    tag(XEFG_SWAPCHAIN_RES_DEPTH,     depth, depth_state, depth_w, depth_h,
        XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT);
    // [SRCUP2 2026-11-30] UNTIL_NEXT_PRESENT FOR DEPTH AND VECTORS, ONLY_NOW FOR HUD-LESS, AND THE SPLIT IS THE POINT.
    //
    // Guide L703-706: ONLY_NOW makes XeSS-FG "record a copy operation"; UNTIL_NEXT_PRESENT lets it "defer or avoid
    // making a copy". Two resources at 15,124,488 B each ([R78]) per frame is what the copies cost when we claim
    // the weaker mode. Guide L749 also shows the command list is nullptr on the UNTIL_NEXT_PRESENT path, while
    // L723 passes a real one for ONLY_NOW - so the argument is derived from the mode above, not written twice.
    //
    // WHY NOT HUD-LESS TOO: UNTIL_NEXT_PRESENT is a promise that the CONTENTS survive until the next Present. The
    // ring textures are ours - six slots, so one frame's copy is not rewritten for six frames - and we can keep
    // that promise. The HUD-less colour is the TITLE's texture; it is rewritten by the game's own frame, which we
    // do not schedule, so promising its lifetime would be asserting something we do not control. It stays ONLY_NOW.
    //
    // THE GUARD: note_guide_texture() counts how many frames pass before the same texture is handed over again.
    // A distance of 1 is the boundary the promise names; 0 would be a violation, and the guard says so by name.
    g_xfg_last_mvec_state.store((unsigned)mvec_state, std::memory_order_relaxed);
    tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, mvec,  mvec_state,  mvec_w,  mvec_h,
        XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT);
    // [GUIDE 2026-12-01] THE HUD-LESS TAG IS DELETED. The guide offers a HUD-less colour as an optional input
    // (S:105) but only together with UI composition ENABLED (S:490-512); this build never calls
    // SetUiCompositionState, so uiMode NONE means "interpolate the back buffer, no composition" (S:285) and the
    // optional input had nothing to feed. Every run on this rig printed `HUDLESS ABSENT` and tagged nothing.
    // It also carried the one dangerous pairing in this file: ONLY_NOW needs a command list that is still open
    // (D:244-246), and the list handed over here had been Closed and Executed two hundred lines earlier.
    // If composition is ever wanted it comes back the guide's way, in this order: SetUiCompositionState(ENABLED),
    // a uiMode that names the method, then this tag - not as a stray optional under a disabled switch.
    {
        // The region, on the documented dummy list: for RES_BACKBUFFER only the
        // size and the offset are read, so pResource is null and the list is never
        // entered. This is the tag the previous shape was missing altogether.
        xefg_swapchain_d3d12_resource_data_t rd = {};
        rd.type = XEFG_SWAPCHAIN_RES_BACKBUFFER;
        rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        rd.resourceBase = { 0, 0 };
        rd.resourceSize = { color_w, color_h };
        rd.pResource = nullptr;
        rd.incomingState = D3D12_RESOURCE_STATE_PRESENT;
        // [GUIDE 2026-12-01] nullptr, not a fake pointer. This used to pass (ID3D12CommandList *)1 as a "dummy"
        // on the reasoning that the library never enters the list for a BACKBUFFER region tag. The header says the
        // list is optional and only required when the resource is NOT valid until the next present (D:244-246);
        // this one IS, so the honest argument is null. A sentinel that would crash if the library ever touched it
        // is a bet, and the guide does not ask for that bet.
        const xefg_swapchain_result_t r = efg_tag_res(g_ctx, nullptr, id, &rd);
        if (!efg_ok(r, "TagBackBufferRegion"))
        {
            ok = false;
            if (g_ho_tag_fails < 5u)
            {
                snprintf(l, sizeof l, "[MGPU][XFG][HO] tag BACKBUFFER %ux%u f=%llu returned %d.",
                         color_w, color_h, frame, (int)r);
                diag::warn(l);
            }
            ++g_ho_tag_fails;
        }
    }
    if (ok)
    {
        g_ho_last_tag_id = id;   // set_present_id names THIS tag's id
        ++g_ho_tags;
        // Intel's own contract: the id the tags were recorded under is what the
        // next Present must carry. The reference tree set it from the caller after
        // the tag returned; doing it here keeps the two inseparable.
        if (efg_set_pid != nullptr)
        {
            const long long pp0 = g_ph_sample ? phase_now() : 0;
            const xefg_swapchain_result_t pr = efg_set_pid(g_ctx, id);
            if (g_ph_sample) ph_add(g_ph_pid, phase_now() - pp0);
            if (!efg_ok(pr, "SetPresentId"))
            {
                ok = false;
                if (g_ho_tag_fails < 5u)
                {
                    snprintf(l, sizeof l, "[MGPU][XFG][HO] set present id %u returned %d.", id, (int)pr);
                    diag::warn(l);
                }
                ++g_ho_tag_fails;
            }
        }
        if ((g_ho_tags % 600ull) == 1ull)
        {
            snprintf(l, sizeof l, "[MGPU][XFG][HO] tags=%llu fails=%llu (last f=%llu, 2x=%u 1x=%u) "
                     "mvec_missing=%llu carried=%llu skipStale=%llu | tag states: depth=0x%X mvec=0x%X "
                     "(the values handed over, not the ones the guide recommends: L767-768 asks for "
                     "NON_PIXEL_SHADER_RESOURCE=0x40 with UNTIL_NEXT_PRESENT).",
                     g_ho_tags, g_ho_tag_fails, frame, g_ho_2x, g_ho_1x,
                     (unsigned long long)g_ho_nov, g_ho_carried, g_ho_stale,
                     (unsigned)g_xfg_last_depth_state, (unsigned)g_xfg_last_mvec_state);
            diag::info(l);
        }
    }
    return ok;
}

// ==========================================================================================================
// [XELL 2026-11-30] THE SIX "REQUIRED" MARKERS, WHICH WE HAD NEVER SUPPLIED.
//
// THE EVIDENCE. The ETW provider recorded `xellAddMarkerFailed` 2,228 times over 95 s = 2.00 per present, every
// one XELL_RESULT_ERROR_INVALID_ARGUMENT (-4), never a success. xell.h:74-79 tags SIMULATION / RENDERSUBMIT /
// PRESENT (START and END) as "required"; this file only ever resolved CreateContext, GetVersion, SetSleepMode and
// DestroyContext. The guide is blunt: "XeSS-FG requires a working XeLL integration on all GPUs."
//
// THE ORDER. Taken from Magpie's XeFG presenter, which is the only shipped reference in this workspace that does
// it (10_upstream/magpie-saog0721/src/Magpie.Core/XeSSFGPresenter.cpp:845-1079):
//     xellSleep -> INPUT_SAMPLE -> SIMULATION_START -> SIMULATION_END -> RENDERSUBMIT_START
//     -> RENDERSUBMIT_END -> PRESENT_START -> PRESENT_END
//
// THE DISCIPLINE. Every call is SEH-guarded (a third-party entry point taking a wrong argument must not take the
// present thread down), every failure is counted, and the first failure OF EACH MARKER is named once. The id is
// this module's own monotonic counter: XeLL only needs it to agree between the sleep and the markers of one frame,
// and nothing in the guide ties it to the provider's present id.
static std::atomic<unsigned>          g_xell_frame{0u};
static std::atomic<unsigned long long> g_xell_ok{0ull}, g_xell_bad{0ull};
static std::atomic<bool>              g_xell_said[8];   // 0..6 = the markers, 7 = the one-shot xellSleep note

static const char *xell_marker_name(int m)
{
    switch (m)
    {
    case XELL_SIMULATION_START:    return "SIMULATION_START";
    case XELL_SIMULATION_END:      return "SIMULATION_END";
    case XELL_RENDERSUBMIT_START:  return "RENDERSUBMIT_START";
    case XELL_RENDERSUBMIT_END:    return "RENDERSUBMIT_END";
    case XELL_PRESENT_START:       return "PRESENT_START";
    case XELL_PRESENT_END:         return "PRESENT_END";
    case XELL_INPUT_SAMPLE:        return "INPUT_SAMPLE";
    default:                       return "?";
    }
}

static void xell_marker(int m)
{
    if (g_xell_markers == 0 || g_xell == nullptr || xell_add_marker == nullptr) return;
    if (m < 0 || m >= XELL_MARKER_COUNT) return;
    const uint32_t id = g_xell_frame.load(std::memory_order_relaxed);
    xell_result_t r = XELL_RESULT_ERROR_UNKNOWN;
    __try { r = xell_add_marker(g_xell, id, (xell_latency_marker_type_t)m); }
    __except (EXCEPTION_EXECUTE_HANDLER) { r = XELL_RESULT_ERROR_UNKNOWN; }
    if (r == XELL_RESULT_SUCCESS)
    {
        g_xell_ok.fetch_add(1ull, std::memory_order_relaxed);
        return;
    }
    g_xell_bad.fetch_add(1ull, std::memory_order_relaxed);
    if (!g_xell_said[m].exchange(true, std::memory_order_relaxed))
    {
        char l[240];
        snprintf(l, sizeof l, "[MGPU][XFG][XELL] marker %s (id %d) on frame %u answered %d. Said once per marker; "
                 "the count is in the XELL summary line.", xell_marker_name(m), m, (unsigned)id, (int)r);
        diag::warn(l);
    }
}

void xell_frame_begin()
{
    if (g_xell_markers == 0 || g_xell == nullptr) return;
    const uint32_t id = g_xell_frame.fetch_add(1u, std::memory_order_relaxed) + 1u;
    // [XELL 2026-11-30] SLEEP IS NOT PART OF THE MARKER FIX, AND IT IS THE ONLY CALL HERE THAT CAN BLOCK.
    // The 2,228 failures were marker calls; xellSleep is a latency WAIT, and putting a wait into the present
    // loop on the strength of a marker count would be exactly the kind of inference this project forbids.
    // So it lives behind its own key, off by default: markers first, sleep only when someone arms it.
    if (g_xell_sleep_on != 0 && xell_sleep_now != nullptr)
    {
        xell_result_t r = XELL_RESULT_ERROR_UNKNOWN;
        __try { r = xell_sleep_now(g_xell, id); }
        __except (EXCEPTION_EXECUTE_HANDLER) { r = XELL_RESULT_ERROR_UNKNOWN; }
        if (r != XELL_RESULT_SUCCESS && !g_xell_said[7].exchange(true, std::memory_order_relaxed))
        {
            char l[240];
            snprintf(l, sizeof l, "[MGPU][XFG][XELL] xellSleep(id %u) answered %d. Said once. XeLLSleep=1 is "
                     "what put a wait in the present loop; XeLLSleep=0 (the default) never calls it.",
                     (unsigned)id, (int)r);
            diag::warn(l);
        }
    }
    xell_marker(XELL_INPUT_SAMPLE);
    xell_marker(XELL_SIMULATION_START);
}
void xell_simulation_end_submit_begin()
{
    xell_marker(XELL_SIMULATION_END);
    xell_marker(XELL_RENDERSUBMIT_START);
}
void xell_submit_end_present_begin()
{
    xell_marker(XELL_RENDERSUBMIT_END);
    xell_marker(XELL_PRESENT_START);
}
void xell_present_end()
{
    xell_marker(XELL_PRESENT_END);
}
void xell_summary()
{
    if (g_xell_markers == 0) return;
    char l[260];
    snprintf(l, sizeof l, "[MGPU][XFG][XELL] marker summary: frames=%u ok=%llu failed=%llu. Before 2026-11-30 this "
             "channel did not exist and xellAddMarkerFailed ran at 2.00 per present.",
             (unsigned)g_xell_frame.load(std::memory_order_relaxed),
             (unsigned long long)g_xell_ok.load(std::memory_order_relaxed),
             (unsigned long long)g_xell_bad.load(std::memory_order_relaxed));
    diag::info(l);
}

// [RESET 2026-11-30] the public face of the reason counter. The storage and the naming live above in the
// anonymous namespace; these are the two symbols gpu1_context and the hpp agree on.
void note_reset_reason(unsigned reason) { reset_note_impl(reason); }
const char *reset_reason_name(unsigned reason) { return reset_name_impl(reason); }
unsigned long long reset_reason_count(unsigned reason) { return reset_count_impl(reason); }
bool present_status(unsigned *frames_presented, int *gen_result, unsigned *gen_enabled)
{
    if (frames_presented != nullptr) *frames_presented = 0u;
    if (gen_result != nullptr) *gen_result = 0;
    if (gen_enabled != nullptr) *gen_enabled = 0u;
    if (!g_ho_live.load(std::memory_order_relaxed) || g_ctx == nullptr || efg_last_status == nullptr)
        return false;
    xefg_swapchain_present_status_t ps = {};
    const xefg_swapchain_result_t r = efg_last_status(g_ctx, &ps);
    if (!efg_ok(r, "GetLastPresentStatus")) return false;
    if (frames_presented != nullptr) *frames_presented = ps.framesPresented;
    if (gen_result != nullptr) *gen_result = (int)ps.frameGenResult;
    if (gen_enabled != nullptr) *gen_enabled = ps.isFrameGenEnabled;
    return true;
}

bool handover_arm(ID3D12CommandQueue *present_queue, IDXGISwapChain *app_chain,
                  unsigned width, unsigned height, DXGI_FORMAT backbuffer_format,
                  IDXGISwapChain3 **out_chain3, bool enable_generation)
{
    char l[400];
    if (out_chain3 != nullptr) *out_chain3 = nullptr;
    if (!handover_enabled() || present_queue == nullptr || app_chain == nullptr || out_chain3 == nullptr)
        return false;   // the caller's app_chain reference is NOT consumed
    xefg_swapchain_d3d12_init_params_t ip = {};
    ip.pApplicationSwapChain = app_chain;   // consumed by Intel on success
    ip.initFlags = (g_inverted != 0u) ? (uint32_t)XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH
                                     : (uint32_t)XEFG_SWAPCHAIN_INIT_FLAG_NONE;
    // [HOT 2026-11-29] INIT AT THE CEILING, THEN SET THE COUNT IN USE.
    // SetNumInterpolatedFrames can only go up to what init asked for (the SDK sizes its heaps by
    // that number), so init asks for the ceiling the provider reports and the count in use is
    // applied right after. Without the unlock the ceiling is 1 and every live request is clamped,
    // which the line below says.
    {
        unsigned want = (g_frames_req > 0u) ? g_frames_req : 1u;
        const unsigned cap = (g_max_interp != 0ull) ? (unsigned)g_max_interp : 1u;
        if (want > cap)
        {
            char w[220];
            snprintf(w, sizeof w, "[MGPU][XFG][HO] XeFGFrames=%u clamped to %u interpolated frame(s) - the "
                     "provider reported max %u (unlock sites in effect: %d).", want, cap, cap, g_unlock_ok);
            diag::info(w);
            want = cap;
        }
        ip.maxInterpolatedFrames = cap;
        g_live_want.store(want, std::memory_order_relaxed);
        g_live_frames.store(want, std::memory_order_relaxed);
        g_live_want_on.store(g_gen_want, std::memory_order_relaxed);
        g_live_on.store(g_gen_want, std::memory_order_relaxed);
    }
    ip.creationNodeMask = 1;
    ip.visibleNodeMask  = 1;
    ip.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE;
    const xefg_swapchain_result_t r = efg_init_sc(g_ctx, present_queue, &ip);
    if (!efg_ok(r, "InitFromSwapChain"))
    {
        const char *hint =
            ((int)r == -15) ? " (-15 = LATENCY_REDUCTION_UNSUPPORTED: no XeLL context was connected to "
                              "the FG context, or this device offers no latency reduction)"
          : ((int)r == -19) ? " (-19 = POINTER_STILL_IN_USE: something still holds the application "
                              "chain; a backbuffer reference, or another owner)"
          : ((int)r == -18) ? " (-18 = DXGI_INVALID_CALL: the chain was in a state the proxy will not "
                              "take - mid-resize, or exclusive fullscreen)"
          : ((int)r == -21) ? " (-21 = WRONG_CALL_ORDER: a composition chain, or the pipelines were "
                              "not built before init)"
          : "";
        snprintf(l, sizeof l, "[MGPU][XFG][HO] handover FAILED: InitFromSwapChain returned %d%s. "
                 "Intel's guide says to validate the chain's reference count after a failed "
                 "initialization, so the chain is treated as still ours: the bridge keeps it and "
                 "presents 1x. Nothing retries this run (one attempt per chain).", (int)r, hint);
        diag::error(l);
        // [GUIDE 2026-12-01] L1143-1144: "initialization failed - destroy the context to start from a clean
        // slate." We used to keep the failed context alive and let a later re-arm reuse it (arm() short-circuits
        // on a non-null g_ctx), so the next attempt inherited whatever the failed init left behind.
        if (efg_destroy != nullptr)
        {
            const xefg_swapchain_result_t dr = efg_destroy(g_ctx);
            g_ctx = nullptr;
            if ((int)dr < 0)
                diag::warn("[MGPU][XFG][HO] destroy after the failed init returned a negative result; the context "
                           "pointer is dropped anyway (the guide's clean-slate rule).");
        }
        return false;
    }
    // Intel owns app_chain now. The proxy to present through comes back from
    // [DBG 2026-11-29 15:0x] the SDK's own debug feature, if the ini asked for one. TAG_INTERPOLATED_FRAMES
    // (1) draws corner quads on generated frames - the only way to attribute an artefact to interpolation
    // rather than to the game. Applied once, right after the chain is live, and logged with its return code.
    if (g_fg_debug >= 0 && efg_debug != nullptr)
    {
        const xefg_swapchain_result_t dr = efg_debug(g_ctx, (xefg_swapchain_debug_feature_t)g_fg_debug, 1u, nullptr);
        snprintf(l, sizeof l, "[MGPU][XFG][HO] DEBUG FEATURE %d enabled -> %d (0 = SUCCESS). 0 = present only "
                 "interpolated, 1 = tag interpolated frames in the corners, 2 = black instead of a skipped one.",
                 g_fg_debug, (int)dr);
        if (efg_ok(dr, "SetDebugFeature")) diag::info(l); else diag::warn(l);
    }
    else if (g_fg_debug >= 0)
    {
        diag::warn("[MGPU][XFG][HO] XeFGDebug is set but libxess_fg does not export xefgSwapChainEnableDebugFeature.");
    }
    // GetSwapChainPtr: the module keeps one reference (released at disarm) and
    // hands the caller a second.
    IDXGISwapChain *proxy = nullptr;
    const xefg_swapchain_result_t r2 = efg_get_sc_ptr(g_ctx, __uuidof(IDXGISwapChain),
                                                      reinterpret_cast<void **>(&proxy));
    if (!efg_ok(r2, "GetSwapChainPtr") || proxy == nullptr)
    {
        snprintf(l, sizeof l, "[MGPU][XFG][HO] handover OFF: GetSwapChainPtr returned %d. The proxy "
                 "consumed the app chain but no chain could be handed back; the bridge has no chain "
                 "to present on until the next arm.", (int)r2);
        diag::error(l);
        return false;
    }
    IDXGISwapChain3 *p3 = nullptr;
    const HRESULT q = proxy->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void **>(&p3));
    if (FAILED(q) || p3 == nullptr)
    {
        snprintf(l, sizeof l, "[MGPU][XFG][HO] handover OFF: the proxy is not IDXGISwapChain3 "
                 "(hr=0x%08X) - the bridge needs GetCurrentBackBufferIndex.", (unsigned)q);
        diag::error(l);
        proxy->Release();
        g_ho_lost = true;   // Intel owns the app chain now: nothing to present on
        return false;
    }
    g_ho_chain = proxy;   // module reference
    *out_chain3 = p3;     // caller reference
    g_ho_live.store(true, std::memory_order_relaxed);
    g_ho_lost = false;

    // FRAME GENERATION IS OFF UNTIL IT IS TOLD OTHERWISE: Intel's guide says it
    // is disabled by default and enabled by xefgSwapChainSetEnabled. The
    // 2026-10-28 22:28 run proved it the expensive way - proxy live, every tag
    // accepted, every present came back framesPresented=1, because nobody asked.
    if (enable_generation && efg_set_enabled != nullptr)
    {
        const xefg_swapchain_result_t er = efg_set_enabled(g_ctx, 1u);
        snprintf(l, sizeof l, "[MGPU][XFG][HO] xefgSwapChainSetEnabled(1) returned %d (0 = SUCCESS). "
                 "From here the proxy presents an interpolated frame between the application's.",
                 (int)er);
        if (efg_ok(er, "SetEnabled")) diag::info(l); else diag::warn(l);
    }
    else if (!enable_generation)
        diag::info("[MGPU][XFG][HO] 2b-1 arm: handover only - xefgSwapChainSetEnabled is NOT called, "
                   "the proxy stays in passthrough (1x), the picture must match the plain chain "
                   "exactly. This is the gate before tags and generation.");
    else
        diag::warn("[MGPU][XFG][HO] libxess_fg.dll does not export xefgSwapChainSetEnabled - the proxy "
                   "stays in passthrough (1x): XeSS-FG is disabled by default.");

    // [HOT 2026-11-29] the count in use, now that the chain exists. Init asked for the ceiling;
    // this is the setting (the panel can raise it later without a re-arm, up to that ceiling).
    if (efg_set_num != nullptr && enable_generation)
    {
        const unsigned want = g_live_frames.load(std::memory_order_relaxed);
        const int nr = (int)efg_set_num(g_ctx, want);
        snprintf(l, sizeof l, "[MGPU][XFG][HO] init count in use: SetNumInterpolatedFrames(%u) returned %d "
                 "(0 = SUCCESS) -> %ux; the ceiling this chain allocates is %u.", want, nr, want + 1u,
                 (unsigned)ip.maxInterpolatedFrames);
        if (nr == 0) diag::info(l); else diag::warn(l);
    }

    // ---- [GUIDE 2026-12-01] THE R442 DESCRIPTOR-HEAP ATTEMPT IS DELETED ----
    //
    // It read: "This API needs to be called before presenting a frame" (D:258-272) and so it was called - but
    // WITHOUT the initialization flag the guide pairs it with. L343-347 and L924-925 are one sentence between
    // them: the external heap is used when the app "set XEFG_SWAPCHAIN_INIT_FLAG_EXTERNAL_DESCRIPTOR_HEAP during
    // initialization AND passed the heap by calling xefgSwapChainD3D12SetDescriptorHeap". Our initFlags only ever
    // held INVERTED_DEPTH, so the call could not take, and the run logged `-10 ERROR_UNSUPPORTED` - which we then
    // wrote down as "the library declines external heaps in this configuration". That conclusion was ours, not
    // the library's: nothing tested the flag. Logged measurements with the flag set are the way back, and until
    // then the honest state is the shipped one (the library manages its own storage), with no code pretending
    // otherwise. The `else` arm that logged "no such export" goes with it.

    snprintf(l, sizeof l, "[MGPU][XFG][HO] HANDOVER LIVE: the present chain is now XeSS-FG's proxy "
             "(%ux%u fmt %d, %u interpolated frame(s) requested).", width, height,
             (int)backbuffer_format, ip.maxInterpolatedFrames);
    diag::info(l);
    return true;
}

void handover_disarm()
{
    if (!g_ho_live.load(std::memory_order_relaxed) && g_ho_chain == nullptr && !g_ho_ctx_pending)
        return;
    // Order matters twice: the proxy reference goes first (Intel answers -19
    // while anything holds its chain), the context destroy only after that.
    if (g_ho_chain != nullptr) { g_ho_chain->Release(); g_ho_chain = nullptr; }
    // R442: the heap goes AFTER the context is destroyed below would be wrong order - the library may
    // still reference it until Destroy returns, so it is released at the end of this function.
    g_ho_live.store(false, std::memory_order_relaxed);
    if (g_ho_ctx_pending)
    {
        g_ho_ctx_pending = false;
        if (g_ctx != nullptr && efg_destroy != nullptr) { (void)efg_destroy(g_ctx); g_ctx = nullptr; }
        if (g_xell != nullptr && xell_destroy_ctx != nullptr) (void)xell_destroy_ctx(g_xell);
        g_xell = nullptr;
        if (g_fg_lib != nullptr) { FreeLibrary(g_fg_lib); g_fg_lib = nullptr; }
        if (g_xell_lib != nullptr) { FreeLibrary(g_xell_lib); g_xell_lib = nullptr; }
        drop_functions();
        diag::info("[MGPU][XFG][HO] handover disarmed: proxy released, context destroyed, libraries "
                   "unloaded.");
    }
    // R442: released only now, after the context that may still reference it has been destroyed.
    // [GUIDE 2026-12-01] the heap release that stood here is gone with the R442 attempt.
}
}   // namespace mgpu::xess_fg
