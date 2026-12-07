// MGPU Bridge - M6c (2026-12-06): the DLSS Super-Resolution backend of the FSR2 replacement point.
//
// READ THIS FIRST, because the shape is the whole argument.
//
// The game's FSR2 chain is left exactly as it is. The five passes before accumulate still run, the
// contract is still published from cbFSR2, the camera is still read, RCAS still runs. The ONE thing
// that changes is the accumulate dispatch: instead of letting it run, the core calls in here, this
// file runs DLSS Super Resolution on the game's own device and command list, and the core then puts
// the game's bindings back and tells ReShade to skip the dispatch.
//
// WHY THE GAME'S DEVICE AND NOT THE NEURAL ONE. The colour, depth and vectors being upscaled live on
// the render card and the output must be the very resource the game's next pass reads. DLSS writing
// it from the other card would mean a copy in the middle of the frame - different feature, different
// argument. This is the same arrangement RE4DLSS has been running on this title (upscaler.cpp:
// 1213-1425), and it is why the module instance this file opens is NOT the neural stage's.
//
// WHAT IS TAKEN FROM WHERE. Size check, input mapping, barrier and restore: RE4DLSS. Per-frame and
// create-time NGX parameters: OptiScaler inputs/FfxApi_Dx12.cpp:650-691 and :87-130, which is a
// field-by-field transcription of an FSR2 dispatch into an NGX parameter block. Preset: left at 0
// because that is what the reference run's own log recorded NGX honouring.
#include <windows.h>

#include <d3d12.h>
#include <dxgi.h>          // [R3 2026-12-08] IDXGIDevice/IDXGIAdapter: which card owns this session

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../ext/ngx/nvsdk_ngx.h"

#include "diag.hpp"
#include "alt_ngx_hook.hpp"   // [ARM 2026-12-06] set_own_as_game: our SR call is a game-style call
#include "fsr2_dlss.hpp"
#include "gpu1_context.hpp"

namespace mgpu
{
namespace dlss
{
namespace
{
// ---- the entry points gpu1::ngx_sr_open() resolved, as plain function pointers ----
//
// ABI-identical to the typedefs in gpu1_context.cpp (which cites the header for each): the core and
// the snippet declare CreateFeature/EvaluateFeature/ReleaseFeature identically, and the Init family
// is resolved from the snippet there, not here.
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_create)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature,
                                                NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_eval)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *,
                                              const NVSDK_NGX_Parameter *, void *);
typedef NVSDK_NGX_Result(NVSDK_CONV *pf_release)(NVSDK_NGX_Handle *);

template <typename T>
T fn_of(FARPROC p)
{
    return reinterpret_cast<T>(p);
}

const char *result_name(NVSDK_NGX_Result r)
{
    switch (r)
    {
        case NVSDK_NGX_Result_Success:                        return "Success";
        case NVSDK_NGX_Result_Fail:                           return "Fail";
        case NVSDK_NGX_Result_FAIL_FeatureNotSupported:       return "FAIL_FeatureNotSupported";
        case NVSDK_NGX_Result_FAIL_PlatformError:             return "FAIL_PlatformError";
        case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists:      return "FAIL_FeatureAlreadyExists";
        case NVSDK_NGX_Result_FAIL_FeatureNotFound:           return "FAIL_FeatureNotFound";
        case NVSDK_NGX_Result_FAIL_InvalidParameter:           return "FAIL_InvalidParameter";
        case NVSDK_NGX_Result_FAIL_ScratchBufferTooSmall:     return "FAIL_ScratchBufferTooSmall";
        case NVSDK_NGX_Result_FAIL_NotInitialized:            return "FAIL_NotInitialized";
        case NVSDK_NGX_Result_FAIL_UnsupportedInputFormat:    return "FAIL_UnsupportedInputFormat";
        case NVSDK_NGX_Result_FAIL_RWFlagMissing:             return "FAIL_RWFlagMissing";
        case NVSDK_NGX_Result_FAIL_MissingInput:              return "FAIL_MissingInput";
        case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: return "FAIL_UnableToInitializeFeature";
        case NVSDK_NGX_Result_FAIL_OutOfDate:                 return "FAIL_OutOfDate";
        case NVSDK_NGX_Result_FAIL_OutOfGPUMemory:            return "FAIL_OutOfGPUMemory";
        case NVSDK_NGX_Result_FAIL_UnsupportedFormat:         return "FAIL_UnsupportedFormat";
        case NVSDK_NGX_Result_FAIL_Denied:                    return "FAIL_Denied";
        case NVSDK_NGX_Result_FAIL_NotImplemented:            return "FAIL_NotImplemented";
        default:                                              return "unknown NGX result";
    }
}

// render-thread only, no locks: every path below runs inside the game's dispatch event.
void *g_handle = nullptr;
uint32_t g_rw = 0, g_rh = 0, g_dw = 0, g_dh = 0;
unsigned g_flags = 0;
int g_quality = -1;
int g_preset = -1;

// The reactive mask may be handed over only when it covers the render extent (OptiScaler :665-672).
// A feature that has just been created has no history, and its first evaluate is the frame the
// history starts from. The reference's own log shows reset on the first "DLSS running" line; this
// makes ours say it too instead of relying on cbFSR2 happening to count zero at that moment.
bool g_force_reset = false;

// Two INDEPENDENT one-time latches, deliberately not one: "cbFSR2's extents are not a frame" and "the output
// resource disagrees with cbFSR2" are different findings with different fixes. While they shared a flag, the
// first to fire silenced the other for the rest of the session - which is how a real size mismatch could go
// unreported because a menu had already printed the harmless one.
// [R3 2026-12-08] the vendor of the adapter that owns `device`, 0 when it cannot be asked. One QueryInterface,
// one GetAdapter, one GetDesc - and only at the first B-route frame (sess_open is a one-shot).
unsigned device_vendor_id(void *device)
{
    auto *dev = static_cast<ID3D12Device *>(device);
    if (dev == nullptr) return 0u;
    IDXGIDevice *dxgi = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgi))) || dxgi == nullptr) return 0u;
    unsigned vid = 0u;
    IDXGIAdapter *ad = nullptr;
    if (SUCCEEDED(dxgi->GetAdapter(&ad)) && ad != nullptr)
    {
        DXGI_ADAPTER_DESC d{};
        if (SUCCEEDED(ad->GetDesc(&d))) vid = (unsigned)d.VendorId;
        ad->Release();
    }
    dxgi->Release();
    return vid;
}

bool g_said_session = false, g_said_create_first = false, g_said_bad_extent = false, g_said_output_mismatch = false;
unsigned long long g_evals = 0, g_fails = 0;
unsigned g_fail_lines = 0;

void fail_line(const char *what, NVSDK_NGX_Result r)
{
    ++g_fails;
    ++g_fail_lines;
    if (g_fail_lines > 20u) return;   // a per-frame failure must not become the log
    char l[420];
    snprintf(l, sizeof l,
             "[MGPU][R381p] DLSS %s returned 0x%08X (%s). The game's FSR2 accumulate runs this frame: "
             "a failed replacement never leaves the frame unwritten. fails=%llu%s",
             what, (unsigned)r, result_name(r), g_fails,
             (g_fail_lines == 20u) ? " (this line is rate-limited from here on)" : "");
    mgpu::diag::warn(l);
}

bool sess_open(void *device)
{
    static bool tried = false;
    static bool ok = false;
    static mgpu::gpu1::ngx_sr_session sess{};
    if (!tried)
    {
        tried = true;
        // [R3 2026-12-08] WHICH CARD OWNS THIS SESSION, SAID OUT LOUD - A DIAGNOSIS, NOT A GATE.
        // This route creates its NGX feature on the GAME's device and records into the GAME's command list (the
        // header above argues why). On a machine whose render card is not NVIDIA that can only work if something
        // provides nvngx on that device - a translation layer - and the failure without one is an opaque
        // Available=0 / FeatureInitResult, which reads like a broken install. So: name the device's vendor before
        // the session line. Nothing is refused, skipped or reordered: FfxBackend still decides, and a machine
        // that ships such a layer keeps working exactly as before.
        const unsigned vid = device_vendor_id(device);
        if (vid != 0u && vid != 0x10DEu)
        {
            char r3[720];
            snprintf(r3, sizeof r3,
                     "[MGPU][R381p] FfxBackend=1 ON A RENDER DEVICE THAT IS NOT NVIDIA (vendor 0x%04X, NVIDIA is "
                     "0x10DE): this route creates its NGX feature on the game's own device and command list, so on "
                     "this machine it can only work if something provides nvngx on that device (a translation "
                     "layer). Diagnosis only - the key still decides, nothing is refused or skipped, and the "
                     "failure path (if any) is the same one it always was.", vid);
            mgpu::diag::warn(r3);
        }
        char why[640] = {};
        ok = mgpu::gpu1::ngx_sr_open(device, sess, why, sizeof why);
        if (!g_said_session)
        {
            g_said_session = true;
            char l[1200];
            snprintf(l, sizeof l,
                     "[MGPU][R381p] DLSS RENDER-CARD SESSION: %s%s%s. This session belongs to the GAME's device "
                     "(the render card); the neural stage's session is a different device and is untouched. "
                     "Module resolution and the Init ladder are gpu1::ngx_sr_open - the same loader the neural "
                     "stage and the C2-SR upscaler use, not a second one.",
                     ok ? "open" : "NOT OPEN", why[0] ? " | " : "", why);
            if (ok) mgpu::diag::info(l); else mgpu::diag::error(l);
        }
    }
    return ok;
}

// The quality mode, from the extents alone. OptiScaler :110-125 derives it exactly like this because
// NGX's PerfQualityValue is a MODE, not a ratio: the ratio is what the feature is created with, and
// the mode only selects which of the six preset slots the title's hint applies to. The reference run
// on this title logged "Quality mode" for 2560x1440 -> 3840x2160 (RE4DLSS.log 22:33:33.839), which is
// this ladder's 1.3 < r <= 1.5 branch - so the ladder reproduces the reference's own choice.
int quality_for(uint32_t rw, uint32_t dw)
{
    if (rw == 0) return (int)NVSDK_NGX_PerfQuality_Value_DLAA;
    const float ratio = (float)dw / (float)rw;
    if (ratio <= 3.0f && ratio > 2.0f) return (int)NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    if (ratio <= 2.0f && ratio > 1.7f) return (int)NVSDK_NGX_PerfQuality_Value_MaxPerf;
    if (ratio <= 1.7f && ratio > 1.5f) return (int)NVSDK_NGX_PerfQuality_Value_Balanced;
    if (ratio <= 1.5f && ratio > 1.3f) return (int)NVSDK_NGX_PerfQuality_Value_MaxQuality;
    if (ratio <= 1.3f && ratio > 1.0f) return (int)NVSDK_NGX_PerfQuality_Value_UltraQuality;
    return (int)NVSDK_NGX_PerfQuality_Value_DLAA;
}

const char *quality_name(int q)
{
    switch (q)
    {
        case NVSDK_NGX_PerfQuality_Value_MaxPerf:          return "Performance";
        case NVSDK_NGX_PerfQuality_Value_Balanced:         return "Balanced";
        case NVSDK_NGX_PerfQuality_Value_MaxQuality:       return "Quality";
        case NVSDK_NGX_PerfQuality_Value_UltraPerformance: return "UltraPerformance";
        case NVSDK_NGX_PerfQuality_Value_UltraQuality:     return "UltraQuality";
        case NVSDK_NGX_PerfQuality_Value_DLAA:             return "DLAA";
        default:                                          return "?";
    }
}

// One-time formats of whatever this frame handed over, so a wrong format is a readable finding
// rather than a picture. GetDesc() is a CPU read of the resource's own description.
void log_frame_formats(const frame &f)
{
    static bool said = false;
    if (said) return;
    said = true;
    const D3D12_RESOURCE_DESC c = reinterpret_cast<ID3D12Resource *>(f.color)->GetDesc();
    const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource *>(f.depth)->GetDesc();
    const D3D12_RESOURCE_DESC m = reinterpret_cast<ID3D12Resource *>(f.mvec)->GetDesc();
    const D3D12_RESOURCE_DESC o = reinterpret_cast<ID3D12Resource *>(f.output)->GetDesc();
    D3D12_RESOURCE_DESC r{};
    const bool has_r = (f.reactive != 0);
    if (has_r) r = reinterpret_cast<ID3D12Resource *>(f.reactive)->GetDesc();
    char l[760];
    // [2026-12-06] EVERY input, all four plus the optional mask, with the extent the title DECLARED next
    // to the extent the resource actually has. The first DI2 run's flicker was diagnosed off exactly this
    // comparison (colour/mvec at render, depth at display), and the line could not show it because it only
    // printed three of the four.
    snprintf(l, sizeof l,
             "[MGPU][R381p] DLSS inputs: colour %llux%llu fmt=%u | depth %llux%llu fmt=%u | mvec %llux%llu fmt=%u | "
             "output %llux%llu fmt=%u | mask %s | declared render %ux%u display %ux%u "
             "(fmt numbers are DXGI_FORMAT, from dxgiformat.h: 10 = R16G16B16A16_FLOAT, 19 = D32_FLOAT_S8X24_UINT, "
             "34 = R16G16_FLOAT, 41 = R32_FLOAT, 26 = R11G11B10_FLOAT)",
             (unsigned long long)c.Width, (unsigned long long)c.Height, (unsigned)c.Format,
             (unsigned long long)d.Width, (unsigned long long)d.Height, (unsigned)d.Format,
             (unsigned long long)m.Width, (unsigned long long)m.Height, (unsigned)m.Format,
             (unsigned long long)o.Width, (unsigned long long)o.Height, (unsigned)o.Format,
             has_r ? "bound" : "not bound", f.render_w, f.render_h, f.display_w, f.display_h);
    mgpu::diag::info(l);
}

bool create(const frame &f)
{
    // The flags are the TITLE's conventions (the profile states them, this file never derives them)
    // plus one lever: IsHDR. The reference's create path is not in the source we hold, and its own
    // log carries no HDR flag line, so this is stated rather than guessed at and left switchable.
    unsigned flags = 0;
    if (f.depth_inverted) flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (f.mv_low_res)     flags |= (unsigned)NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (f.mv_jittered)    flags |= (unsigned)NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    if (f.is_hdr)         flags |= (unsigned)NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    // [SYNTHESIS 2026-12-06] the last create flag the reference maps and we did not:
    //   if (initParams->flags & FFX_FSR2_ENABLE_AUTO_EXPOSURE) initFlags |= ..._Flags_AutoExposure;
    // (OptiScaler FSR2_Dx12.cpp, CreateDLSSContext). Zero on a title that does not enable it, so this is a no-op
    // there and one line here.
    if (f.auto_exposure)  flags |= (unsigned)NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;

    const int quality = quality_for(f.render_w, f.display_w);

    mgpu::gpu1::ngx_sr_session s{};
    {
        char why[640] = {};
        if (!mgpu::gpu1::ngx_sr_open(f.device, s, why, sizeof why)) return false;
    }
    if (s.params == nullptr || s.create_feature == nullptr) return false;

    NVSDK_NGX_Parameter *p = reinterpret_cast<NVSDK_NGX_Parameter *>(s.params);

    // Create-time keys. Width/Height are the RENDER extent and OutWidth/OutHeight the display one -
    // an FSR2 dispatch's renderSize and upscaleSize (OptiScaler :98-103).
    p->Set(NVSDK_NGX_Parameter_Width, (unsigned int)f.render_w);
    p->Set(NVSDK_NGX_Parameter_Height, (unsigned int)f.render_h);
    p->Set(NVSDK_NGX_Parameter_OutWidth, (unsigned int)f.display_w);
    p->Set(NVSDK_NGX_Parameter_OutHeight, (unsigned int)f.display_h);
    // INT, NOT UNSIGNED INT: the two are different vtable slots and the wrong one stores a value the
    // feature never reads back (gpu1_context.cpp:14569 records the same trap).
    p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int)quality);
    p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, (int)flags);
    p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);

    if (f.preset != 0)
    {
        // The raw number, so a preset newer than this header can still be asked for. 0 leaves the
        // title default, which is what the reference run used and what NGX then resolved itself
        // (Quality -> preset K, Perf -> M).
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned int)f.preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, (unsigned int)f.preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, (unsigned int)f.preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, (unsigned int)f.preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, (unsigned int)f.preset);
        p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, (unsigned int)f.preset);
    }

    // CreateFeature records initialisation work into the list it is handed, and that list is the
    // game's own - it executes, in order, right after this call's frame. This is the reference's
    // arrangement (OnAccumulate creates inline on the game's command list, upscaler.cpp:1267), not
    // the bridge's (P1.0b opens, executes and waits on a private list because it owns the queue).
    mgpu::diag::info("[MGPU][R381p] DLSS feature create: entering CreateFeature(SuperSampling id 1) "
                     "on the game's command list; if this is the last line, it died inside NGX.");
    pf_create p_cre = fn_of<pf_create>(s.create_feature);
    NVSDK_NGX_Handle *handle = nullptr;
    // [ARM 2026-12-06] let the bridge's own NGX hook see this call as the game's: that is what registers the
    // feature handle and makes the evaluate-side capture (table, R106 vectors, R376 depth) apply to us.
    mgpu::altngx::set_own_as_game(true);
    const NVSDK_NGX_Result r = p_cre(reinterpret_cast<ID3D12GraphicsCommandList *>(f.list),
                                     (NVSDK_NGX_Feature)NVSDK_NGX_Feature_SuperSampling, p, &handle);
    mgpu::altngx::set_own_as_game(false);
    if (r != NVSDK_NGX_Result_Success || handle == nullptr)
    {
        fail_line("CreateFeature(SuperSampling)", r);
        return false;
    }

    g_handle = handle;
    g_rw = f.render_w; g_rh = f.render_h;
    g_dw = f.display_w; g_dh = f.display_h;
    g_flags = flags;
    g_quality = quality;
    g_preset = f.preset;
    g_force_reset = true;

    char l[1000];
    snprintf(l, sizeof l,
             "[MGPU][R381p] DLSS FEATURE CREATED: R=%ux%u -> D=%ux%u | PerfQualityValue=%d (%s) | preset hint=%d "
             "(0 = title default) | flags=0x%X DepthInverted=%u MVLowRes=%u MVJittered=%u IsHDR=%u | "
             "handle=0x%p | result=0x%08X (%s) | quality mode follows OptiScaler's extent ladder; the reference "
             "run on this title logged \"Quality mode\" for 2560x1440 -> 3840x2160.",
             g_rw, g_rh, g_dw, g_dh, quality, quality_name(quality), f.preset, flags,
             f.depth_inverted, f.mv_low_res, f.mv_jittered, f.is_hdr, (void *)handle,
             (unsigned)r, result_name(r));
    mgpu::diag::info(l);
    g_said_create_first = true;
    return true;
}

// The reactive mask, only when it covers the render extent.
//
// ONE GetDesc PER FRAME, NOT PER DISTINCT HANDLE. The handle-keyed cache that used to live here was wrong in a
// way that is invisible until it matters: D3D12 reuses resource addresses, so a released mask at 3840x2160 and
// a new one at 1920x1080 can arrive with the SAME handle, and the cache would keep answering "covers the render
// extent" for a buffer that no longer does. The core itself documents that handle reuse is real
// (fsr2_core.cpp's destroy handler erases by handle for exactly that reason). One COM GetDesc per frame is the
// same call evaluate() already makes on the output, so the cache bought nothing worth that risk.
unsigned long long mask_for(const frame &f)
{
    if (f.reactive == 0) return 0;
    const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource *>(f.reactive)->GetDesc();
    const unsigned w = (unsigned)d.Width, h = d.Height;
    if (w < f.render_w || h < f.render_h) return 0;
    return f.reactive;
}
}   // namespace

bool evaluate(const frame &f)
{
    if (f.device == nullptr || f.list == nullptr) return false;
    if (f.color == 0 || f.depth == 0 || f.mvec == 0 || f.output == 0)
    {
        if (g_fail_lines < 3u)
        {
            ++g_fail_lines;
            char l[320];
            snprintf(l, sizeof l, "[MGPU][R381p] DLSS not run: the chain is incomplete (color=0x%llx depth=0x%llx "
                     "mvec=0x%llx output=0x%llx); the game's FSR2 keeps this frame.",
                     f.color, f.depth, f.mvec, f.output);
            mgpu::diag::warn(l);
        }
        return false;
    }
    if (f.render_w < 64 || f.render_h < 64 || f.display_w == 0 || f.display_h == 0)
    {
        if (!g_said_bad_extent)
        {
            g_said_bad_extent = true;
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R381p] DLSS not run: cbFSR2's extents are %ux%u -> %ux%u, which is not a "
                     "frame to upscale; the game's FSR2 keeps it.", f.render_w, f.render_h, f.display_w, f.display_h);
            mgpu::diag::warn(l);
        }
        return false;
    }
    if (!sess_open(f.device)) return false;

    // THE OUTPUT IS THE DISPLAY SIZE, AND IT IS CHECKED AGAINST THE RESOURCE - not against cbFSR2
    // alone. A cb/resource disagreement is the shape that would write past the end of the game's
    // buffer, and the reference refuses it (upscaler.cpp:1252-1257).
    const D3D12_RESOURCE_DESC od = reinterpret_cast<ID3D12Resource *>(f.output)->GetDesc();
    if (od.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        (uint32_t)od.Width != f.display_w || (uint32_t)od.Height != f.display_h)
    {
        if (!g_said_output_mismatch)
        {
            g_said_output_mismatch = true;
            char l[400];
            snprintf(l, sizeof l,
                     "[MGPU][R381p] DLSS not run: cbFSR2 says %ux%u -> %ux%u but the output resource is %llux%llu "
                     "fmt=%u. The reference refuses exactly this (upscaler.cpp:1252-1257) and keeps FSR2.",
                     f.render_w, f.render_h, f.display_w, f.display_h,
                     (unsigned long long)od.Width, (unsigned long long)od.Height, (unsigned)od.Format);
            mgpu::diag::warn(l);
        }
        return false;
    }

    log_frame_formats(f);

    const unsigned flags_wanted = (f.depth_inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0u) |
                                  (f.mv_low_res ? (unsigned)NVSDK_NGX_DLSS_Feature_Flags_MVLowRes : 0u) |
                                  (f.mv_jittered ? (unsigned)NVSDK_NGX_DLSS_Feature_Flags_MVJittered : 0u) |
                                  (f.auto_exposure ? (unsigned)NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : 0u) |
                                  (f.is_hdr ? (unsigned)NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0u);
    if (g_handle == nullptr || g_rw != f.render_w || g_rh != f.render_h || g_dw != f.display_w ||
        g_dh != f.display_h || g_flags != flags_wanted)
    {
        // A create is 180 ms to 1.2 s on the reference rig: it happens once per geometry, never per
        // frame, and the feature is released before it is replaced.
        if (g_handle != nullptr)
        {
            // [2026-12-06 第一局实测] CAPTURE THE VALUES THAT DECIDED before release() clears them. The
            // first run's line read "(0x0 -> 0x0)" because it printed the state AFTER the release: a
            // measurement line must print the value that decided, not a later one (the M2c lesson,
            // re-learned here in a different file).
            const uint32_t was_rw = g_rw, was_rh = g_rh, was_dw = g_dw, was_dh = g_dh;
            release();
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R381p] DLSS feature released: the geometry or the flags changed "
                     "(%ux%u -> %ux%u). One create per geometry, never one per frame.",
                     was_rw, was_rh, was_dw, was_dh);
            mgpu::diag::info(l);
        }
        if (!create(f)) return false;
    }

    mgpu::gpu1::ngx_sr_session s{};
    {
        char why[640] = {};
        if (!mgpu::gpu1::ngx_sr_open(f.device, s, why, sizeof why)) return false;
    }
    NVSDK_NGX_Parameter *p = reinterpret_cast<NVSDK_NGX_Parameter *>(s.params);

    const float pre = (f.pre_exposure > 0.0f) ? f.pre_exposure : 1.0f;
    const unsigned long long mask = (f.mask_enable != 0) ? mask_for(f) : 0ull;

    p->Set(NVSDK_NGX_Parameter_Color, reinterpret_cast<ID3D12Resource *>(f.color));
    p->Set(NVSDK_NGX_Parameter_Depth, reinterpret_cast<ID3D12Resource *>(f.depth));
    p->Set(NVSDK_NGX_Parameter_MotionVectors, reinterpret_cast<ID3D12Resource *>(f.mvec));
    p->Set(NVSDK_NGX_Parameter_Output, reinterpret_cast<ID3D12Resource *>(f.output));
    if (mask != 0) p->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                          reinterpret_cast<ID3D12Resource *>(mask));
    // [SYNTHESIS 2026-12-06] THE REFERENCE SETS THESE TOO, from the same dispatch it intercepts:
    //   params->Set(NVSDK_NGX_Parameter_ExposureTexture, dispatchDesc->exposure.resource);
    //   params->Set("FSR.transparencyAndComposition", dispatchDesc->transparencyAndComposition.resource);
    //   params->Set(NVSDK_NGX_Parameter_Sharpness,     dispatchDesc->sharpness);
    // The exposure TEXTURE is the one that matters for an HDR title: the scalar pre-exposure is a fallback the
    // driver documents for presets J/K, while the texture is the value the renderer actually computed this frame.
    // Only the text is ported for the two custom keys: they are OptiScaler's own names, kept verbatim so a reader
    // comparing the two implementations finds the same strings.
    if (f.exposure != 0)
        p->Set(NVSDK_NGX_Parameter_ExposureTexture, reinterpret_cast<ID3D12Resource *>(f.exposure));
    if (f.transparency != 0)
        p->Set("FSR.transparencyAndComposition", reinterpret_cast<ID3D12Resource *>(f.transparency));
    if (f.upscale_w != 0 && f.upscale_h != 0)
    {
        p->Set("FSR.upscaleSize.width", (int)f.upscale_w);
        p->Set("FSR.upscaleSize.height", (int)f.upscale_h);
    }
    if (f.frame_time_ms > 0.0f) p->Set("FSR.frameTimeDelta", f.frame_time_ms);
    // JITTER: render pixels, exactly as cbFSR2 states them. No second scale, no sign flip - the
    // projection the game jittered is the projection these numbers belong to.
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, f.jitter_x);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, f.jitter_y);
    // MOTION VECTORS: UV -> render pixels. The vectors FSR2 consumes are at RENDER extent (the
    // profile states mv_low_res=1, which is DLSS's name for exactly that), so the scale is the render
    // extent - never 1.0 and never the display size.
    //
    // [2026-12-06, the legacy-API route] A title that STATES a scale wins over that convention: the
    // legacy FSR2 dispatch description carries motionVectorScale, and a title may state something other
    // than its render extent. Same parameter, same units; the title just gets to say the number.
    const float mv_x = (f.mv_scale_x > 0.0f) ? f.mv_scale_x : (float)f.render_w;
    const float mv_y = (f.mv_scale_y > 0.0f) ? f.mv_scale_y : (float)f.render_h;
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, mv_x);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, mv_y);
    p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, pre);
    p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    const bool reset = f.reset || g_force_reset;
    p->Set(NVSDK_NGX_Parameter_Reset, (unsigned int)(reset ? 1u : 0u));
    // SHARPNESS: THE TITLE'S OWN VALUE WHEN IT STATES ONE (OptiScaler: param = dispatchDesc->sharpness), and 0
    // otherwise. On the pass-chain route the game's RCAS sharpens after the replacement point, so 0 is what the
    // reference chain expects; on the legacy-API route the dispatch says whether sharpening is enabled and with
    // what strength, and overriding that with 0 was our invention, not the reference's.
    p->Set(NVSDK_NGX_Parameter_Sharpness, (f.sharpness > 0.0f) ? f.sharpness : 0.0f);
    p->Set(NVSDK_NGX_Parameter_Width, (unsigned int)f.render_w);
    p->Set(NVSDK_NGX_Parameter_Height, (unsigned int)f.render_h);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, (unsigned int)f.render_w);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, (unsigned int)f.render_h);

    pf_eval p_eval = fn_of<pf_eval>(s.evaluate_feature);
    // [ARM 2026-12-06] same as create: the hook must treat this evaluate as the game's, so the mature capture
    // publishes the contract from THIS parameter block and copies the vectors/depth at THIS call.
    mgpu::altngx::set_own_as_game(true);
    const NVSDK_NGX_Result r = p_eval(reinterpret_cast<ID3D12GraphicsCommandList *>(f.list),
                                      reinterpret_cast<const NVSDK_NGX_Handle *>(g_handle), p, nullptr);
    mgpu::altngx::set_own_as_game(false);
    ++g_evals;
    if (r != NVSDK_NGX_Result_Success)
    {
        fail_line("EvaluateFeature", r);
        return false;
    }
    g_force_reset = false;   // only a WRITTEN frame starts the history

    const unsigned long long n = g_evals;
    if (n == 1ull || (n % 600ull) == 0ull)
    {
        char l[560];
        snprintf(l, sizeof l,
                 "[MGPU][R381p] DLSS evaluate #%llu: %ux%u -> %ux%u | jitter %.3f,%.3f px | mv scale %.1f,%.1f | "
                 "pre %.3f | reset %u | mask %s | result=0x%08X (%s) | fails=%llu. The output is the game's own "
                 "display-size resource; RCAS reads it next.",
                 n, f.render_w, f.render_h, f.display_w, f.display_h,
                 (double)f.jitter_x, (double)f.jitter_y, (double)mv_x, (double)mv_y,
                 (double)pre, reset ? 1u : 0u, (mask != 0) ? "bound" : "not bound",
                 (unsigned)r, result_name(r), g_fails);
        mgpu::diag::info(l);
    }
    return true;
}

void release()
{
    char why[640] = {};
    mgpu::gpu1::ngx_sr_session s{};
    if (g_handle != nullptr && mgpu::gpu1::ngx_sr_open(nullptr, s, why, sizeof why) && s.release_feature != nullptr)
    {
        pf_release p_rel = fn_of<pf_release>(s.release_feature);
        const NVSDK_NGX_Result r = p_rel(reinterpret_cast<NVSDK_NGX_Handle *>(g_handle));
        if (r != NVSDK_NGX_Result_Success)
        {
            char l[300];
            snprintf(l, sizeof l, "[MGPU][R381p] DLSS ReleaseFeature returned 0x%08X (%s); the handle is dropped "
                     "anyway - a stale handle must never be evaluated.", (unsigned)r, result_name(r));
            mgpu::diag::warn(l);
        }
    }
    g_handle = nullptr;
    g_rw = g_rh = g_dw = g_dh = 0;
    g_flags = 0;
    g_quality = -1;
    g_preset = -1;
}

void shutdown()
{
    release();
}

unsigned long long evals() { return g_evals; }
unsigned long long fails() { return g_fails; }
}   // namespace dlss
}   // namespace mgpu
