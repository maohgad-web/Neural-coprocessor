// MGPU Bridge - the RE Engine provider's frame contract (2026-12-06).
//
// The A3 module (the REFramework core's Scene/Renderer reflection, headless) fills this struct once
// per rendered frame and calls the bridge's exported `mgpu_re_provider_publish`. The bridge turns it
// into the SAME `calibrator` table the NGX/FFX/FSR2 providers write (src=5), so the existing
// transport / NR / FG consume it without a new path. Handles are ID3D12Resource* in the same
// process; the A3 module and the ReShade add-on are both loaded in the game process.
#pragma once

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mgpu_re_frame
{
    // The four items. Handles are ID3D12Resource* cast to uint64_t (same process).
    uint64_t color;
    uint64_t depth;
    uint64_t mvec;
    uint32_t color_w, color_h, color_fmt;
    uint32_t depth_w, depth_h, depth_fmt;
    uint32_t mvec_w, mvec_h, mvec_fmt;

    // Units/sign and sub-pixel jitter, exactly as the other providers state them.
    float mv_scale_x, mv_scale_y;
    float jitter_x, jitter_y;

    // Extents. render = what the TAA/scene rendered at; display = what the consumer should produce.
    uint32_t render_w, render_h;
    uint32_t display_w, display_h;

    // Flags and reset.
    uint32_t reset;
    uint32_t depth_inverted;
    uint32_t mv_low_res;
    uint32_t mv_jittered;
    uint32_t frame;

    // The game's command list that just rendered the scene (ID3D12GraphicsCommandList*, optional).
    // Used only by the depth declaration (the lane needs the state's command list). May be null.
    void *cmd_list;

    // Camera for the frame-generation feed (the M2 SceneInfo channel): row-major, without jitter,
    // exactly as the XeFG guide states. All-zero view/proj means "not stated" and the bridge leaves
    // the previous camera alone. near/far/vfov/aspect are the lens inputs the reference derives from.
    float view[16];
    float proj[16];
    float near_v, far_v, vfov, aspect;
    float frame_ms;
} mgpu_re_frame;

typedef int (__cdecl *mgpu_re_publish_fn)(const mgpu_re_frame *f);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
// [TAA B 2026-12-06] A's identification handoff to B. The publish stores the frame; the TAA->DLSS
// backend reads it (both run on the game's render/present thread, so no lock is taken or needed).
// This is A's IDENTIFICATION only: it is deliberately separate from the calibrator table, which C
// owns while B is on (one source at a time).
bool mgpu_re_last_frame(mgpu_re_frame *out);
#endif
