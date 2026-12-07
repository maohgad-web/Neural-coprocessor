// MGPU Bridge - TAA B (2026-12-06): the DLSS backend behind the TAA->DLSS adapter. See re_dlss.h.
//
// The backend itself is mgpu::dlss (fsr2_dlss.cpp): the same create/evaluate the FSR2 replacement point
// uses, through gpu1::ngx_sr_open (the core entry, so the bridge's own NGX hook sees the evaluate and C
// captures it - that is what makes the consumers follow the DLSS path as on a native DLSS title).
//
// THIS FILE'S THREE JOBS: create the output texture, translate A's identified frame into the backend's
// frame, release. It does NOT read the calibrator table (C owns it while B is on) and does NOT publish
// anything: A's identification arrives through mgpu_re_last_frame().
#include "re_dlss.h"

#include <d3d12.h>

#include <cstdint>
#include <cstdio>

#include "diag.hpp"
#include "fsr2_dlss.hpp"
#include "gpu1_context.hpp"
#include "re_provider.h"

namespace
{
ID3D12Device *g_dev = nullptr;
ID3D12Resource *g_out = nullptr;
unsigned g_w = 0, g_h = 0, g_fmt = 0;
bool g_said_eval = false;
bool g_said_no_frame = false;

void drop_output()
{
    if (g_out != nullptr)
    {
        g_out->Release();
        g_out = nullptr;
    }
    g_w = g_h = g_fmt = 0;
}

const char *fmt_name(unsigned f)
{
    switch (f)
    {
    case 10: return "R16G16B16A16_FLOAT";
    case 24: return "R10G10B10A2_UNORM";
    case 26: return "R11G11B10_FLOAT";
    case 28: return "R8G8B8A8_UNORM";
    default: return "?";
    }
}

// Colour format -> DLSS's IsHDR flag. Format-driven, not title-driven: the three HDR scene formats
// above are linear/HDR, the 8-bit one is LDR. A title that hands a different format still states it
// through this same field, so no per-game branch is needed.
unsigned hdr_from_format(unsigned f)
{
    return (f == 10u || f == 24u || f == 26u) ? 1u : 0u;
}
}   // namespace

extern "C" __declspec(dllexport) int mgpu_re_taa_active()
{
    return mgpu::gpu1::taa_backend_bridge();
}

extern "C" __declspec(dllexport) void *mgpu_re_dlss_init(void *device, unsigned display_w, unsigned display_h,
                                                         unsigned format)
{
    if (device == nullptr || display_w == 0 || display_h == 0) return nullptr;
    if (g_out != nullptr && g_w == display_w && g_h == display_h && g_fmt == format) return g_out;

    drop_output();

    ID3D12Device *dev = reinterpret_cast<ID3D12Device *>(device);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = display_w;
    rd.Height = display_h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = (DXGI_FORMAT)format;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ID3D12Resource *tex = nullptr;
    const HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                    IID_PPV_ARGS(&tex));
    if (FAILED(hr) || tex == nullptr)
    {
        char l[240];
        snprintf(l, sizeof l, "[MGPU][PDL] output texture create FAILED: %ux%u fmt=%u (%s) hr=0x%08X",
                 display_w, display_h, format, fmt_name(format), (unsigned)hr);
        mgpu::diag::error(l);
        return nullptr;
    }

    g_dev = dev;
    g_out = tex;
    g_w = display_w;
    g_h = display_h;
    g_fmt = format;
    char l[260];
    snprintf(l, sizeof l, "[MGPU][PDL] output texture READY: %ux%u fmt=%u (%s), UNORDERED_ACCESS, handle=0x%p",
             display_w, display_h, format, fmt_name(format), (void *)tex);
    mgpu::diag::info(l);
    return g_out;
}

extern "C" __declspec(dllexport) int mgpu_re_dlss_eval(void *cmd_list, void *output)
{
    if (cmd_list == nullptr || output == nullptr || g_dev == nullptr)
    {
        static bool said = false;
        if (!said)
        {
            said = true;
            mgpu::diag::warn("[MGPU][PDL] eval refused: no cmd_list / output / device (init has not run?)");
        }
        return 0;
    }

    mgpu_re_frame f{};
    if (!mgpu_re_last_frame(&f))
    {
        if (!g_said_no_frame)
        {
            g_said_no_frame = true;
            mgpu::diag::warn("[MGPU][PDL] eval refused: A has not identified a frame yet (mgpu_re_provider_publish "
                             "has not run). The adapter leaves the frame to the game.");
        }
        return 0;
    }

    mgpu::dlss::frame fr{};
    fr.device = g_dev;
    fr.list = cmd_list;
    fr.color = f.color;
    fr.depth = f.depth;
    fr.mvec = f.mvec;
    fr.output = (unsigned long long)(uintptr_t)output;
    fr.render_w = f.render_w;
    fr.render_h = f.render_h;
    // The DISPLAY extent is the OUTPUT TEXTURE's, not A's: A's frame states the scene's render/display
    // (2953x1661 here), while B's DLSS upscales that into the adapter's backbuffer-size texture. Using
    // A's display here would ask the feature for 2953 and then hand it a 3840 output (the extent
    // mismatch the backend refuses by design). This is our own texture, so GetDesc is not a game read.
    const D3D12_RESOURCE_DESC od = reinterpret_cast<ID3D12Resource *>(output)->GetDesc();
    fr.display_w = (unsigned)od.Width;
    fr.display_h = (unsigned)od.Height;

    // [4a 2026-12-06] A DLSS FEATURE CANNOT DOWNSCALE. The first present of the session sees the
    // game's startup chain (1280x720 here) while A's scene is already 1476x830; handing NGX that pair
    // is exactly the FAIL_InvalidParameter that produced the black screen. Skip the frame instead and
    // let the engine TAA carry it (the adapter keeps the engine TAA on until the bridge has written).
    // Logged once per distinct pair, not once a frame.
    if (fr.display_w < f.render_w || fr.display_h < f.render_h)
    {
        static unsigned said_dw = 0, said_dh = 0, said_rw = 0, said_rh = 0;
        if (said_dw != fr.display_w || said_dh != fr.display_h || said_rw != f.render_w || said_rh != f.render_h)
        {
            said_dw = fr.display_w; said_dh = fr.display_h; said_rw = f.render_w; said_rh = f.render_h;
            char l[340];
            snprintf(l, sizeof l,
                     "[MGPU][PDL] skip: output %ux%u is smaller than A's render %ux%u - DLSS cannot downscale. "
                     "The engine TAA keeps this frame; the bridge has not written yet.",
                     fr.display_w, fr.display_h, f.render_w, f.render_h);
            mgpu::diag::warn(l);
        }
        return 0;
    }
    fr.jitter_x = f.jitter_x;
    fr.jitter_y = f.jitter_y;
    fr.mv_scale_x = f.mv_scale_x;
    fr.mv_scale_y = f.mv_scale_y;
    fr.reset = f.reset != 0u;
    fr.depth_inverted = f.depth_inverted;
    fr.mv_low_res = f.mv_low_res;
    fr.mv_jittered = f.mv_jittered;
    fr.is_hdr = hdr_from_format(f.color_fmt);
    fr.mask_enable = 0;   // no reactive guide on this route
    fr.preset = 0;        // the title default, which is what the reference run used

    const bool ok = mgpu::dlss::evaluate(fr);
    if (!g_said_eval)
    {
        g_said_eval = true;
        char l[420];
        snprintf(l, sizeof l,
                 "[MGPU][PDL] first eval from A's identified frame: %s | frame=%u R=%ux%u -> D=%ux%u | "
                 "colour=0x%llx fmt=%u depth=0x%llx fmt=%u mvec=0x%llx fmt=%u | jitter=%g,%g mvScale=%g,%g "
                 "reset=%u flags(depthInv=%u mvLowRes=%u mvJittered=%u hdr=%u)",
                 ok ? "DLSS WROTE THE OUTPUT" : "DLSS DID NOT RUN", f.frame,
                 f.render_w, f.render_h, fr.display_w, fr.display_h,
                 (unsigned long long)f.color, f.color_fmt,
                 (unsigned long long)f.depth, f.depth_fmt,
                 (unsigned long long)f.mvec, f.mvec_fmt,
                 (double)f.jitter_x, (double)f.jitter_y, (double)f.mv_scale_x, (double)f.mv_scale_y,
                 f.reset, f.depth_inverted, f.mv_low_res, f.mv_jittered, fr.is_hdr);
        if (ok) mgpu::diag::info(l); else mgpu::diag::warn(l);
    }
    return ok ? 1 : 0;
}

extern "C" __declspec(dllexport) void mgpu_re_dlss_release()
{
    mgpu::dlss::release();
    drop_output();
    g_dev = nullptr;
    g_said_eval = false;
    g_said_no_frame = false;
    mgpu::diag::info("[MGPU][PDL] released (DLSS feature + output texture)");
}
