// MGPU Bridge - FSR2 core (M1, 2026-12-05): the generic pass anchor and contract publisher.
//
// WHAT IS GENERIC HERE, AND WHY IT MATTERS. The FSR2 route is one anchor with three inputs:
//   1. the pass table (which bytecode id plays which role) - TITLE/VERSION DATA, not code;
//   2. the constant-buffer layout (where render/display/jitter/frameIndex sit) - FSR2 version data;
//   3. the chain slots (which t/u register each role's texture is bound at) - TITLE DATA.
// Everything else - the ReShade events, the per-command-list compute state, the b0 acquisition
// (root CBV -> descriptor table -> root constants), the copy-source fallback for default-heap
// buffers, the multi-view rejection, the contract publish - is the same for every FSR2 title and
// lives here. A title profile is a table of data; this file must never name a title, a shader hash,
// a register or a resolution.
//
// The reference for the acquisition order and the multi-view rule is RE4DLSS (upscaler.cpp:
// StageState 164-186, ReadBuffer 307-349, ReadCb0 533-589, ComputeView 510-531, SecondaryView
// 1469-1496). This core is a transcription of those, not an interpretation of them.
#pragma once

#include <cstdint>

namespace mgpu
{
namespace fsr2core
{

// What a recognised FSR2 pass does. `prepare`/`reconstruct`/`depth_clip`/`lock` are named so a
// structural classifier can use them later; this core only consumes the five that carry textures.
enum class role : unsigned char
{
    reactive,
    velocity,
    depth,
    luma,
    prepare,
    reconstruct,
    depth_clip,
    lock,
    accumulate,
    rcas,
    unknown
};

struct pass_entry
{
    uint32_t id;
    role r;
    const char *name;
};

// One chain slot: the texture at compute t<reg> (uav=false) or u<reg> (uav=true), space0.
//
// (pass, role, reg, uav) - the pass id is IN THE TABLE because the reference chain does not always read one
// slot per pass. RE4's does (each of its five chain textures comes from a different pass, which is why the
// older role-only table worked), but a title whose FSR2 has no velocity/depth convert passes reads the raw
// vectors and the raw depth in the SAME dispatch. A role-only table cannot express that: find_pass() returns
// one role per hash, so one of the two textures is silently never gathered. This is the same gather table the
// optimisation audit asked for ("a profile-side gather table that allows several slots per pass"), and it is
// still pure data: the core only asks "does this pass appear in the table, and what does it fill".
struct chain_slot
{
    uint32_t pass_id;
    role r;
    uint32_t reg;
    bool uav;
};

// cbFSR2, as word offsets. FSR 2.1's own layout (RE4DLSS upscaler.cpp:66-74): renderSize 0,
// displaySize 2, frameIndex 7, jitter 10, deviceToViewDepth 16, preExposure 28, tanHalfFov 29,
// 36 words. These are FSR2-version data; a 2.0/3.x profile changes the numbers, not the code.
struct cb_layout
{
    uint32_t bytes;          // 144
    uint16_t render_size;    // int2
    uint16_t display_size;   // int2
    uint16_t frame_index;    // uint
    uint16_t jitter;         // float2, render pixels
    uint16_t pre_exposure;   // float
    uint16_t tan_half_fov;   // float
};

// RE Engine's SceneInfo constant buffer, as word offsets. The camera source the reference reads
// once a frame at one pass (upscaler.cpp:886-897, RtMatrices 1056-1111): viewProjMat at 0,
// transposeViewMat at 16 (three rows of four), transposeViewInvMat at 28 (.w of each row is the
// camera position), screenSize at 92 (528 bytes total), near plane at 98.
struct scene_info_layout
{
    uint32_t bytes;
    uint16_t view_proj;            // row-major world->clip, 16 floats
    uint16_t view_transposed;      // world->view, columns as rows: 3x4 at this word
    uint16_t view_inv_transposed;  // .w of each row = camera position
    uint16_t screen_size;          // float2 + float2 reciprocal
    uint16_t near_plane;           // float
};

struct camera_hook
{
    uint32_t pass_id;              // 0 = no camera source in this profile
    scene_info_layout layout;
};

// A title's FSR2 anchor, as DATA. `src` is the contract's provider label (3 = the pass-hash route); `depth_inverted`/`mv_low_res`/`mv_jittered` are the title's own conventions, never
// derived here.
//
// ONE ROUTE. Every title - ours being RE4 and Dead Island 2 - uses the same path: gather the four resources from
// the FSR2 chain at the passes named in `chain`, read the frame's parameters from cbFSR2 with the layout in `cb`,
// and replace the dispatch whose role is accumulate. What differs between titles is the contents of this struct,
// never the code. (An earlier revision carried a second, "declared" route for titles whose legacy FSR2 API states
// the frame itself. It replaced frames correctly and still produced wrong pictures twice, because the title's
// declared depth and declared depth flags are not what its FSR2 chain actually works in. It is gone: extending
// the one route through data turned out to be enough, and two routes meant two answers to one question.)
struct profile
{
    const char *name;
    const pass_entry *passes;
    uint32_t pass_count;
    const chain_slot *chain;
    uint32_t chain_count;
    cb_layout cb;
    unsigned char src;
    unsigned depth_inverted;
    unsigned mv_low_res;
    unsigned mv_jittered;
    camera_hook camera;
;
};

// Registers the events. MUST be called from DllMain after register_addon and before the game
// creates its pipelines: the title builds its whole FSR2 chain before the swapchain exists, and
// ReShade does not replay init_pipeline. The key (FfxPassProbe) is read here, once.
void register_events(const profile &p);
void shutdown();

// The camera pass runs before FSR2, so the current render size is not known from this frame's
// cbFSR2 yet. The core keeps the last accumulate's size and hands it to the camera validation.
// Exposed for a future structural classifier; profiles do not call it.
void note_render_size(uint32_t w, uint32_t h);

// TRUE WHEN THE PASS-CHAIN ROUTE WILL PUBLISH THIS FRAME'S CONTRACT. The legacy-API hook asks before it
// publishes anything: with a chain profile active there is exactly ONE writer for the contract and for the
// depth/vector lanes (this route), and the API hook's job shrinks to what the chain cannot state - the camera
// lens (near/far/fov) - plus its own logging. Added 2026-12-06, when two publishers produced two different
// depth resources for one frame.
bool chain_will_publish();

}   // namespace fsr2core
}   // namespace mgpu
