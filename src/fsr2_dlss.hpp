// MGPU Bridge - M6c (2026-12-06): the backend behind the FSR2 replacement point.
//
// WHAT THIS IS. fsr2_core.cpp recognises the title's FSR2 accumulate dispatch, reads cbFSR2 and
// publishes the contract. When the ini names a backend (FfxBackend=1), the core hands that frame's
// four chain resources and the cbFSR2 fields to this file instead of letting the game's dispatch
// run. This file runs DLSS Super Resolution (NGX feature 1) ON THE GAME'S OWN DEVICE AND COMMAND
// LIST, writing the display-size output the game expects; the core then puts the game's bindings
// back and returns "skip the dispatch", so the game's RCAS still sharpens the result.
//
// WHY IT IS ITS OWN FILE. The core must stay provider-neutral - it may not name NVIDIA, read a
// feature id or know what a create flag is. Every vendor-specific line lives behind this header,
// and the core only ever passes raw handles and numbers through it.
//
// WHY IT IS NOT A SECOND NGX LOADER. Module resolution, the Init ladder and the snippet choice are
// gpu1::ngx_sr_open(), i.e. the same code that brings up the neural stage (P1.0c/P4.1) and the C2-SR
// upscaler. This file owns the FEATURE and its per-frame parameters, nothing else.
//
// REFERENCE. The replacement point, the size check, the input mapping, the barrier and the restore
// are RE4DLSS upscaler.cpp:1213-1425 (OnAccumulate) and 479-501 (Restore); the FSR2 -> NGX parameter
// mapping is OptiScaler inputs/FfxApi_Dx12.cpp:650-691 (per frame) and :87-130 (create). The one
// number that comes from neither is the preset, and it is left at 0 = the title default, which is
// what the reference run's own log recorded NGX honouring (RE4DLSS.log 22:33:33.839: "Quality mode,
// preset 11").
#pragma once

#include <cstdint>

namespace mgpu
{
namespace dlss
{
// One frame of the FSR2 chain, as the core gathered it. Raw handles, no ReShade types: the core
// translates and this file never includes a renderer header.
struct frame
{
    void *device = nullptr;      // ID3D12Device* of the command list's device (the game's)
    void *list = nullptr;        // ID3D12GraphicsCommandList* being recorded right now
    unsigned long long color = 0, depth = 0, mvec = 0, reactive = 0, output = 0;
    // [SYNTHESIS 2026-12-06] THE REST OF THE REFERENCE'S MAPPING. OptiScaler sets every one of these from the
    // same upscaler dispatch it is intercepting (inputs/FfxApi_Dx12.cpp), so a faithful port carries them too:
    //   exposure      -> NVSDK_NGX_Parameter_ExposureTexture (the 1x1 exposure the title computed on the GPU)
    //   transparency  -> "FSR.transparencyAndComposition"
    //   sharpness     -> NVSDK_NGX_Parameter_Sharpness (the title's own value, not our 0)
    //   upscale_w/h   -> "FSR.upscaleSize.width/height"
    unsigned long long exposure = 0, transparency = 0;
    float sharpness = 0.0f;
    unsigned upscale_w = 0, upscale_h = 0;
    float frame_time_ms = 0.0f;   // -> "FSR.frameTimeDelta"
    uint32_t render_w = 0, render_h = 0, display_w = 0, display_h = 0;
    float jitter_x = 0, jitter_y = 0;   // render pixels, straight from cbFSR2 - no scaling, no sign flip
    // THE DECLARED VECTOR SCALE, when the title states one (the legacy FSR2 API does: motionVectorScale).
    // 0 = not stated, and the backend falls back to the render extent, which is the pass-chain convention.
    // This is NOT a convenience: a title that states a scale other than its render extent (1.0 for
    // pixel-space vectors, half-res buffers) would be mis-projected if we assumed the render extent.
    float mv_scale_x = 0, mv_scale_y = 0;
    float pre_exposure = 0;
    uint32_t frame_index = 0;
    bool reset = false;
    unsigned depth_inverted = 0, mv_low_res = 0, mv_jittered = 0;   // the title's conventions, from the profile
    unsigned is_hdr = 0;
    // The title's FFX_FSR2_ENABLE_AUTO_EXPOSURE -> NGX's AutoExposure create flag (OptiScaler's create mapping,
    // FSR2_Dx12.cpp "CreateDLSSContext"). Zero when the title does not enable it, which is the common case.
    unsigned auto_exposure = 0;
    // FfxDlssMask (default 1): bind the title's reactive/transparency guide as DLSS's bias mask. A key,
    // not a decision, because a WRONG guide is worse than none: it modulates the current frame every frame,
    // which reads as flicker, and no extent check can prove that the slot really holds a mask.
    unsigned mask_enable = 1;
    int preset = 0;              // 0 = the snippet's own default (what the reference run used)
};

// True when the feature wrote `output` on `list`. FALSE MEANS THE CALLER MUST KEEP THE GAME'S OWN
// DISPATCH: the core returns "do not skip", the game's FSR2 accumulate runs as before, and the log
// says why. A failed replacement never leaves the frame unwritten.
bool evaluate(const frame &f);

// Releases the feature (not the session: this process never shuts NGX down) and drops the cached
// sizes. Called from the core's shutdown and on a size change.
void release();
void shutdown();

unsigned long long evals();
unsigned long long fails();
}   // namespace dlss
}   // namespace mgpu
