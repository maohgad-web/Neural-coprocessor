// MGPU Bridge - F2 (2026-12-05): the LEGACY FSR2 API anchor (ffxFsr2ContextCreate /
// ffxFsr2ContextDispatch), as its own module. See alt_fsr2_hook.cpp for what it is, why it
// exists, and why its status is "theoretically feasible, not verified on a title".
//
// KEY. FfxFsr2Hook=1. Absent or 0: one read of mgpu.ini at the one-shot, one relaxed load per
// present, nothing else.
#pragma once

namespace mgpu
{
namespace altfsr2
{
void init();          // the one-shot in dllmain: reads FfxFsr2Hook, first attempt
bool wanted();        // FfxFsr2Hook=1 in a build that carries the route (false again after a refusal)
bool live();          // the route is installed and owns the FSR dispatch (S1 one-writer gate)
bool pending();       // wanted and not live yet (one relaxed load): call try_install() once per present
void try_install();   // the legacy FSR2 DLL loads when the game selects FSR2
void tick();          // one present-driven tick: prints the route's counters even when nothing arrives
void uninstall();

// THE FENCE (2026-12-06). True while the game's OWN ffxFsr2ContextDispatch is executing, i.e. while the
// original function (and everything FSR2 records inside it) is on this thread. Any compute dispatch seen
// during that window belongs to FSR2 itself - not to the engine. This is what makes the accumulate
// identifiable WITHOUT a per-title pass table: the call brackets its own passes.
bool inside_api();

// THE DECLARED preExposure (2026-12-06), as the raw float bits of the last FfxFsr2DispatchDescription the
// game handed us (offset 1332, layout_probe's measurement - not an inferred field order). Zero means "no
// declaration seen yet". This exists so a probe can settle a constant-buffer word offset against a value
// the TITLE ITSELF stated in the same frame, instead of against a guess from another game's layout.
unsigned int declared_pre_bits();

// THE FRAME THE TITLE DECLARED (2026-12-06): the four resource handles and both extents, as last stated by the
// game's own ffxFsr2ContextDispatch. This is the ground truth a probe compares a pass's t/u slots against:
// "which dispatch writes the output the API named" is a DECLARATION, not a register guess. Returns false until
// the first declaration arrives, and also false when the API call that is running right now did not declare a
// frame (a yielded/refused call) - a consumer must never act on the previous frame's declaration. Handles are
// the game's D3D12 resource pointers, the same values the API's FfxResource carries, so equality against
// compute_view()'s return value is meaningful.
struct declared_frame
{
    unsigned long long color = 0, depth = 0, mvec = 0, output = 0;
    unsigned long long reactive = 0;           // the title's reactive/transparency guide, 0 = none declared
    // [SYNTHESIS 2026-12-06] the rest of the reference's input set, all stated by the same call:
    unsigned long long exposure = 0;           // the 1x1 exposure the title computed on the GPU
    unsigned long long transparency = 0;       // the transparency & composition mask
    float sharpness = 0.0f;                    // enableSharpening ? sharpness : 0
    // The declared resource states, already mapped to D3D12 by the same d3d_state() the copies use. The guide
    // scheme needs a StateBefore; these are the title's own answer, mapped once where the mapping lives.
    unsigned depth_state_d3d = 0, mvec_state_d3d = 0;
    float frame_time_ms = 0.0f;
    unsigned rw = 0, rh = 0, dw = 0, dh = 0;
    float jitter_x = 0, jitter_y = 0;        // render pixels, exactly as the title stated them
    float mv_scale_x = 0, mv_scale_y = 0;    // pixels; 0 = the title did not state one
    float pre_exposure = 0;
    unsigned reset = 0;
    // The title's four conventions, taken from ITS OWN create flags. have_flags = 0 means the create call was
    // never seen: the four numbers below are then zero and must not be read as measurements.
    unsigned have_flags = 0, depth_inverted = 0, mv_low_res = 0, mv_jittered = 0, is_hdr = 0, auto_exposure = 0;
};
bool declared(declared_frame &out);
}   // namespace altfsr2
}   // namespace mgpu
