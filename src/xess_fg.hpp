// MGPU Bridge - XeSS-FG on the second card, SWAPCHAIN HANDOVER path only.
//
// Ported from the 0.5.1 reference tree (10_upstream/nc-051, branch
// pr/non-native-framegen) where this sequence was measured on PBZ: 2x live,
// 5999/6000 pairs. The tap ("fake factory", the DF-21..DF-59 line) is NOT in
// this port: it is a separate, larger piece and only pays off at 3x/4x.
//
// WHAT IT NEEDS, in order:
//   1. <add-on dir>\mgpu\libxess_fg.dll and <add-on dir>\mgpu\libxell.dll
//      (the XeLL context is not optional: without it InitFromSwapChain answers
//       -15 LATENCY_REDUCTION_UNSUPPORTED - measured 2026-10-28)
//   2. XeFG=1 in mgpu.ini. Everything else defaults to OFF and the build behaves
//      exactly as it did before this file existed.
//   3. A REAL window swap chain (FLIP_DISCARD, no composition): XeFG refuses a
//      DirectComposition chain. -> DcompOverlay=0 is the required topology.
//
// THE CONTRACT THAT MATTERS: handover_arm() takes OWNERSHIP of the chain passed
// to it. Intel consumes and destroys it; the caller must never touch it again
// and gets its own chain back through out_chain3. On failure the chain is NOT
// consumed and stays the caller's.
#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

namespace mgpu::xess_fg
{
// Loads the libraries, creates the context on `dev` (GPU 1), and runs the five
// gate steps. Cheap and idempotent: a second call reuses a live context.
// Returns false (and logs why) when XeFG is off, a library is missing, the
// device is rejected, or a kernel will not build - the stream then runs without
// frame generation, exactly as before.
bool arm(ID3D12Device *dev, unsigned width, unsigned height);

bool active();   // the gate is running or has passed
bool passed();   // all five steps said yes

void status(bool &on, unsigned &frames, unsigned &inverted,
            unsigned long long &max_interp, unsigned long long &desc_count,
            unsigned long long &buf_heap, unsigned long long &tex_heap);

// From stream_release, when GPU 1 no longer uses anything. Defers the context
// destroy while a handover is live: Intel refuses to destroy a context while a
// chain it owns still exists.
void release();

// ---- the handover ----
bool handover_enabled();   // XeFGHandover=1 AND the gate passed AND XeLL is up

// See the ownership note above. `enable_generation=false` is the 2b-1 arm: take
// the chain over, prove the proxy shows the same picture, leave interpolation
// off. That is the arm to run first.
bool handover_arm(ID3D12CommandQueue *present_queue, IDXGISwapChain *app_chain,
                  unsigned width, unsigned height, DXGI_FORMAT backbuffer_format,
                  IDXGISwapChain3 **out_chain3, bool enable_generation);

bool handover_live();
bool handover_lost();      // proxy consumed the chain and handed nothing back

// S3 control + instrument.
// want_generation(): XeFGGen=1 was read (generation asked for at arm).
// present_status(): after a Present on the proxy, what the provider says it just
// did - framesPresented is THE pass criterion for S3 (2 = one interpolated frame).
// Returns false when nothing is live. Sampled, never every frame.
bool want_generation();
bool present_status(unsigned *frames_presented, int *gen_result, unsigned *gen_enabled);

// [XELL 2026-11-30] THE SIX "REQUIRED" LATENCY MARKERS.
// Before this existed the module supplied none of them and the provider logged `xellAddMarkerFailed`
// 2,228 times in 95 s = 2.00 per present, every one XELL_RESULT_ERROR_INVALID_ARGUMENT. The call order is
// Magpie's XeFG presenter's (XeSSFGPresenter.cpp:845-1079):
//   frame_begin -> simulation_end_submit_begin -> submit_end_present_begin -> present_end
// i.e. sleep, INPUT_SAMPLE, SIMULATION_START | SIMULATION_END, RENDERSUBMIT_START |
//      RENDERSUBMIT_END, PRESENT_START | PRESENT_END.
// Each is a no-op unless XeLLMarkers is on and a XeLL context exists. XeLLMarkers=0 restores the pre-fix
// behaviour without a rebuild. The id is this module's own monotonic counter (XeLL only needs it to agree
// between the sleep and the markers of one frame).
void xell_frame_begin();
void xell_simulation_end_submit_begin();
void xell_submit_end_present_begin();
void xell_present_end();
void xell_summary();   // ok/failed counts + how many scene changes were taken from the library

// [RESET 2026-11-30] WHY history was reset, named instead of inferred. Magpie carries a seven-value
// reason enum between its capture layer and its presenter; ours is the subset this bridge can actually
// OBSERVE - a value with no producing code path would be an assertion the code does not own. Call the
// setter immediately before tag_frame(); the tag consumes it for that one frame and counts it.
enum ResetReason : unsigned { RESET_NONE = 0u, RESET_ARM, RESET_GAP, RESET_SCENE_LIB, RESET_PROVIDER, RESET_COUNT };
void note_reset_reason(unsigned reason);
const char *reset_reason_name(unsigned reason);
unsigned long long reset_reason_count(unsigned reason);

// The S3 tag, copied from the 0.5.1 reference tree's tag_frame() (2x live, 5999/6000):
// the colour IS the backbuffer the present list has just copied the neural frame
// into; depth and vectors carry their OWN states and extents. Returns false when
// nothing is live or a tag was refused - the frame then presents 1x, untouched.
// [FEED 2026-11-29] What the provider is TOLD, per frame. Until now three of these were assumed:
// jitter 0, motionVectorScale = 2/extent, frameRenderTime 0. A Streamline title states all three
// itself (sl::Constants), and the reference third-party XeFG integration feeds the stated jitter
// and the stated vector scale. Every field here is one bit of XeFGFeed:
//   1 = the game's jitter       2 = motionVectorScale DERIVED FROM THE DECLARATION (see below)
//   8 = a measured frameRenderTime (the interval between two tagged frames)
//
// BIT 2 IS A RULE, NOT A COPY. The XeFG contract wants screen-space PIXELS at the vector
// resource's resolution, and mvecScale states how to turn what the title wrote into pixels
// (1 = it already wrote pixels; the resource's width/height = it wrote normalized values).
// Pixels -> NDC is 2/extent, so the provider scale is  mvecScale * 2/extent. A title that
// declares 1.0 therefore gets EXACTLY the legacy constant - the declaration confirms it
// instead of replacing it, and the [HO] contract line says which case applied.
// A declaration that is not finite and positive is not fed: the legacy constant stays, the
// line says "declaration unusable", and that is a WARN, never a silent fallback.
//   4 = the camera PROJECTION matrix, derived from the declared near/far/vfov/aspect
//  16 = the camera VIEW matrix, built from the declared basis + position
//   8 = a measured frameRenderTime (the interval between two tagged frames)
// A null pointer or a zero bit means "feed exactly what the build fed before" - XeFGFeed absent
// reproduces the previous behaviour bit for bit, which is the arm that must stay available.
//
// 4 AND 16 ARE SEPARATE BITS ON PURPOSE. Two different bets: the projection is a formula over four
// scalars; the view depends on twelve floats AND on the basis convention being the one the reference
// integration assumes. Testing them together would make one failure look like the other.
// THE GUIDE'S ONLY REQUIREMENT on either matrix is "row-major order without applied jitter" - it
// describes no use for them, and it says the camera-induced component is the APPLICATION's business.
// Both are built here from the title's own statement, never guessed; a title that does not state the
// inputs feeds neither, the identity stays, and the [HO] contract line says which way it went.
struct feed
{
    const float *jitter = nullptr;    // 2, [-0.5, 0.5], the game's own
    const float *mvscale = nullptr;   // 2, the game's own mvecScale, in whatever units it states
    const float *proj = nullptr;      // 16, row-major, WITHOUT jitter (the guide's only requirement)
    bool proj_stated = false;         // 1 = the title's own view->clip (transported); 0 = derived from lens
    bool jit_from_matrix = false;     // the jitter came out of the projection, not from the declaration
    // [SRC 2026-11-30] why the matrices are identity when they are - set at the site that decides it.
    bool cam_stale = false, cam_absent = false;
    // [F3 2026-12-08] cam_absent above is the VIEW basis's answer. A provider that states near/far/fov and no
    // matrix has no basis (so cam_absent is true) and still gives the projection everything it needs - the
    // FidelityFX upscale call is exactly that, and on an AMD render card it is the only camera there is.
    // Log-only: no consumer branches on it.
    bool cam_lens = false;
    const float *view = nullptr;      // 16, row-major, WITHOUT jitter
    float frame_ms = 0.0f;            // 0 = not measured
    unsigned mask = 0u;               // the XeFGFeed bits in effect (for the log line)
    // [CONTRACT 2026-11-29] THE GAME'S DECLARED CONTRACT, so that a provider constant can be
    // DERIVED and proved instead of typed. These are not more data: they decide which formula
    // turns a declaration into a constant. False = the title did not state it.
    bool have_table = false;
    bool mv_low_res = false;          // CreateFlags bit 1: vectors live at the render resolution
    bool mv_jittered = false;         // CreateFlags bit 2: the vectors ALREADY carry the jitter
    bool depth_inverted = false;      // CreateFlags bit 3: the title's own depth polarity
    bool is_hdr = false;              // CreateFlags bit 0
};
unsigned feed_mask();                 // XeFGFeed as read from the ini (0 = previous behaviour)
bool inverted_depth();                // XeFGInverted resolved at the arm: the depth polarity the chain was built with
// [R440 2026-11-30] XeFGStatusProbe=0 removes the ~1 Hz xefgSwapChainGetLastPresentStatus call that
// present_frame makes to keep the HUD's generation figure fresh. It is the only provider call in the
// present path at a rate near the operator's reported stutter. Absent = 1: the shipped behaviour.
bool status_probe_on();
// [GUIDE 2026-12-01] set_hudless()/hudless_wanted() are DELETED, together with the HUD-less tag they fed.
// The guide offers that texture as an optional input (S:105) but only with UI composition ENABLED (S:490-512),
// and this build never enables composition - every run printed `HUDLESS ABSENT` and tagged nothing.

bool tag_frame(ID3D12GraphicsCommandList *cl, unsigned long long frame,
               ID3D12Resource *color, D3D12_RESOURCE_STATES color_state,
               unsigned color_w, unsigned color_h,
               ID3D12Resource *depth, D3D12_RESOURCE_STATES depth_state,
               unsigned depth_w, unsigned depth_h,
               ID3D12Resource *mvec, D3D12_RESOURCE_STATES mvec_state,
               unsigned mvec_w, unsigned mvec_h,
               const float view[16], const float proj[16],
               const feed &fd,
               bool reset_history);
unsigned long long tagged();   // how many tags went through (0 = never called)

// [S4 2026-11-29] the guide turnstile. The consume path reports every time it records
// a fresh depth / vector for the present list; tag_frame refuses to spend a present id
// when neither moved since the previous present, so a frame that would have been
// interpolated with an older frame's motion shows 1x instead. XeFGSkip=0 disables it.
void note_guide_depth();
void note_guide_mvec();
unsigned long long skipped_stale();   // presents refused by the turnstile

// [SRCUP 2026-11-30] THE UPSTREAM TICK. Called from the GAME's render thread, at the point where a frame is
// SEALED - once per game frame by construction, not by hope. The feed line prints this count next to the tag
// count, so "is the gauge 1:1 with the source" is an integer anyone can read rather than an assumption.
void note_source_frame();
unsigned long long source_frames_seen();   // how many upstream ticks have been stamped

// [SRCUP2 2026-11-30] THE SLOT-REUSE GUARD. Depth and vectors are tagged RV_UNTIL_NEXT_PRESENT, which promises
// the provider their contents survive until the next Present. This counts the frames between two hand-overs of
// the same texture (ours, so we can keep the promise); it cannot see the provider's read, and says so.
void note_guide_texture(const void *res, unsigned long long frame);

bool guides_fresh();

// [HOT 2026-11-29] the live switch, the XeSS twin of the DLSS-G row: on/off keeps the feature
// armed (SetEnabled), the multiplier is SetNumInterpolatedFrames. Requests are applied by the
// display thread before the next tag; ui_frames()/ui_enabled() are what is actually in use.
void ui_set_frames(unsigned n);      // n = interpolated frames per present (1 = 2x, 3 = 4x)
void ui_set_enabled(bool on);
// [GUIDE 2026-12-01] Called once when the stream ends (guide L656-659): SetEnabled(0) on the spot, so the proxy
// stops interpolating from guides nobody refreshes and the input history is marked for cleanup.
void stop_generation(const char *why);
unsigned ui_frames();
bool ui_enabled();
// [HOT-XFG 2026-12-01] The ceiling that was actually cooked into the provider at arm (5 = 6x). The
// panel needs the EFFECTIVE one, not the ini's: the arm raises a lower ini value to 5 in memory, so
// a row that read the ini would keep telling the player "restart required" for a rate that is live.
unsigned ui_ceiling();
void apply_live();
// [HOT 2026-12-05] P4: read the status of the Present that has just happened and say whether the count
// requested by apply_live() took effect (guide L1043/L1046-1054). Called immediately after Present, next
// to xell_present_end(). No behaviour: a mismatch is a log line only.
void live_check();

// After the chain is gone: drop the proxy reference, then destroy the context.
void handover_disarm();
}
