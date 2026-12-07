// MGPU Bridge - A3 (2026-12-08): the FidelityFX upscale descriptor's sanity checks, as pure functions.
//
// WHY A HEADER. Every other gate in this project had to be proved by playing a game and reading a log; the
// checks themselves are arithmetic over fields that were already read, so they can be proved OFFLINE, one
// check at a time, and then the run only has to prove the wiring and the counts. The alternative - nine
// checks whose only evidence is "the normal run printed nothing" - is exactly what METHOD rule 1 forbids:
// a check that has never been seen to fire is indistinguishable from one that never ran.
//
// WHAT COUNTS AS A FAULT. Only shapes in which handing the frame downstream would transport a fact we cannot
// name: a missing resource, a zero render extent, an upscale extent smaller than the render extent, a stated
// upscale extent that disagrees with the output resource, a jitter outside the +-1 pixel a subpixel offset
// can be, or a motion-vector format this project has never been checked against. A fault means "publish
// nothing this frame", never "fix it": this file may not clamp, swap or reinterpret anything.
//
// NOTHING HERE KNOWS ABOUT A TITLE, a resolution, a log or a backend. The caller adds the words.
#pragma once

#include <cstdint>

namespace mgpu
{
namespace altffx
{

// The fields the checks read, already parsed from the descriptor by the route. `upscale_*` is the RESOLVED
// upscale extent (declared upscaleSize, or the output resource's own extent when the title left it 0);
// `declared_upscale_*` keeps what the title actually said so "not stated" stays distinguishable from "stated
// 0". Nothing is normalised: the values are the bytes the game wrote.
struct desc_fields
{
    unsigned long long color = 0, depth = 0, mvec = 0, output = 0;
    unsigned render_w = 0, render_h = 0;
    unsigned upscale_w = 0, upscale_h = 0;
    unsigned declared_upscale_w = 0, declared_upscale_h = 0;
    unsigned output_w = 0, output_h = 0;
    unsigned mvec_format = 0;
    float jitter_x = 0.0f, jitter_y = 0.0f;
    // [F2 2026-12-08] the CREATE descriptor's own ceiling: maxRenderSize / maxUpscaleSize, as the title stated
    // them when it made the upscale context. 0 = no create was intercepted, so there is nothing to compare (and
    // nothing is refused on a guess). These are maximums: a dispatch BELOW them is legal (dynamic resolution).
    unsigned create_max_w = 0, create_max_h = 0;
    unsigned create_max_uw = 0, create_max_uh = 0;
};

// One id per finding, in the order they are checked. `count` means "sane".
enum desc_check_id
{
    dc_color_null = 0,
    dc_depth_null,
    dc_mvec_null,
    dc_output_null,
    dc_render_zero,
    dc_upscale_below_render,
    dc_render_exceeds_create,     // [F2] a dispatch above the create desc's maxRenderSize
    dc_upscale_exceeds_create,    // [F2] a dispatch above the create desc's maxUpscaleSize
    dc_output_extent_mismatch,
    dc_jitter_out_of_range,
    dc_mvec_format_unknown,
    dc_injected,
    dc_count
};

// The name that goes into the log line. A switch, not an array, so a new id without a name fails to compile
// rather than printing a null or drifting out of step with the enum.
inline const char *check_name(desc_check_id id)
{
    switch (id)
    {
    case dc_color_null:            return "color-null";
    case dc_depth_null:            return "depth-null";
    case dc_mvec_null:             return "mvec-null";
    case dc_output_null:           return "output-null";
    case dc_render_zero:           return "render-zero";
    case dc_upscale_below_render:  return "upscale-below-render";
    case dc_render_exceeds_create: return "render-exceeds-create";
    case dc_upscale_exceeds_create:return "upscale-exceeds-create";
    case dc_output_extent_mismatch:return "output-extent-mismatch";
    case dc_jitter_out_of_range:   return "jitter-out-of-range";
    case dc_mvec_format_unknown:   return "mvec-format-unknown";
    case dc_injected:              return "injected";
    case dc_count:                 break;
    }
    return "unnamed-check";
}

// MOTION-VECTOR FORMATS, IN THE NUMBERING THE DESCRIPTOR ACTUALLY USES.
//
// MEASURED 2026-12-07 23:23 (KCD2, this build): the first real dispatch was refused by the guard with
// check=mvec-format-unknown, and the refusal was correct - because the whitelist had been written in DXGI
// numbers. `FfxApiResourceDescription::format` is NOT a DXGI_FORMAT: AMD's API maps the resource's DXGI format
// through ffxApiGetSurfaceFormatDX12() into its own `FfxApiSurfaceFormat` enum (ffx_api_types.h), whose values
// are unrelated to DXGI's. The same dispatch proved the numbering from two independent sides:
//     descriptor: mvec format = 18  -> FFX_API_SURFACE_FORMAT_R16G16_FLOAT
//     the resource itself: [R78] MVEC ARM region 2560x1416 fmt=34  -> DXGI_FORMAT_R16G16_FLOAT
//     descriptor: colour format = 4 -> FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT
//     descriptor: depth  format = 8 -> FFX_API_SURFACE_FORMAT_R32_UINT   (the 24-bit resource is declared to
//                                       FSR as a 32-bit uint view; the resource itself reads DXGI 44)
// The old DXGI-numbered set was therefore both too narrow (it refused the real R16G16_FLOAT because DXGI calls
// that 34, while AMD calls it 18) and too permissive (AMD's 10 is R8G8B8A8_UNORM, a colour format, which the
// DXGI-numbered set would have accepted as vectors). This is the exact silent-misread class the guard exists for.
//
// Accepted (float formats a velocity field can legitimately be in):
//     4  = R16G16B16A16_FLOAT
//     6  = R32G32_FLOAT
//     18 = R16G16_FLOAT        <- measured on KCD2
// Everything else is refused and named. An integer or colour format in the vector slot is not a field this
// project has ever checked a consumer against, so the honest action is to refuse the contract for that frame.
inline bool mvec_format_known(unsigned fmt)
{
    switch (fmt)
    {
    case 4u: case 6u: case 18u: return true;
    default: return false;
    }
}

// The name of an FfxApiSurfaceFormat value, for the log lines. Only the entries this project has met are named;
// unknown values print as "?" and the number is what the reader acts on.
inline const char *surface_format_name(unsigned fmt)
{
    switch (fmt)
    {
    case 0u:  return "UNKNOWN";
    case 4u:  return "R16G16B16A16_FLOAT";
    case 6u:  return "R32G32_FLOAT";
    case 7u:  return "R8_UINT";
    case 8u:  return "R32_UINT";
    case 10u: return "R8G8B8A8_UNORM";
    case 16u: return "R11G11B10_FLOAT";
    case 17u: return "R10G10B10A2_UNORM";
    case 18u: return "R16G16_FLOAT";
    case 19u: return "R16G16_UINT";
    case 21u: return "R16_FLOAT";
    case 28u: return "R32_FLOAT";
    default:  return "?";
    }
}

// Returns dc_count when the descriptor is sane. `inject` is FfxDescTest=1 and adds a failure of its OWN id:
// it never bends a real check, so the line a real fault produces and the line the injection produces stay
// distinguishable in a log (and an injected run cannot be mistaken for evidence about the real checks).
inline desc_check_id descriptor_fault(const desc_fields &f, bool inject)
{
    if (inject) return dc_injected;
    if (f.color == 0ull) return dc_color_null;
    if (f.depth == 0ull) return dc_depth_null;
    if (f.mvec == 0ull) return dc_mvec_null;
    if (f.output == 0ull) return dc_output_null;
    if (f.render_w == 0u || f.render_h == 0u) return dc_render_zero;
    // An upscale extent is the presentation size; smaller than the render extent is a downscale, and a
    // downscale through an upscaler is not a frame we can name.
    if (f.upscale_w < f.render_w || f.upscale_h < f.render_h) return dc_upscale_below_render;
    // [F2 2026-12-08] THE CEILING THE TITLE ITSELF STATED. maxRenderSize/maxUpscaleSize are what the title
    // promised it would never ask the runtime for more than; a dispatch above either is the shape that writes
    // past a buffer. Until this check existed those two numbers were only PRINTED next to the first contract
    // ("consistent/INCONSISTENT with the create desc") while the UPSCALE CREATE line claimed the guard checked
    // them - the one kind of comment this project forbids. Both are maximums, so only `>` is a fault: a title
    // under its ceiling (dynamic resolution) is legal and must pass.
    if (f.create_max_w != 0u && f.create_max_h != 0u &&
        (f.render_w > f.create_max_w || f.render_h > f.create_max_h)) return dc_render_exceeds_create;
    if (f.create_max_uw != 0u && f.create_max_uh != 0u &&
        (f.upscale_w > f.create_max_uw || f.upscale_h > f.create_max_uh)) return dc_upscale_exceeds_create;
    // upscaleSize is optional ("assumed maxUpscaleSize otherwise"); when the title stated it AND the output
    // resource disagrees, one of the two is wrong and there is no way to tell which from here.
    if (f.declared_upscale_w != 0u && f.declared_upscale_h != 0u && f.output_w != 0u && f.output_h != 0u &&
        (f.output_w != f.declared_upscale_w || f.output_h != f.declared_upscale_h))
        return dc_output_extent_mismatch;
    // A subpixel jitter offset lives in [-1, 1]. Written as a range test so NaN fails it: NaN > 1 and
    // NaN < -1 are both false, so an abs()-style comparison would let a NaN offset through as "valid".
    const double jx = (double)f.jitter_x, jy = (double)f.jitter_y;
    if (!(jx >= -1.0 && jx <= 1.0) || !(jy >= -1.0 && jy <= 1.0)) return dc_jitter_out_of_range;
    if (!mvec_format_known(f.mvec_format)) return dc_mvec_format_unknown;
    return dc_count;
}

}   // namespace altffx
}   // namespace mgpu
