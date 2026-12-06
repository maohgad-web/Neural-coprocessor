// MGPU Bridge - the Dead Island 2 profile (2026-12-06). PURE DATA; see di2_profile.hpp for the evidence.
//
// SHAPE: THE SAME ONE RE4 USES. The reference (RE4DLSS upscaler.cpp OnAccumulate) takes its four resources from
// the FSR2 CHAIN (c.color / c.depth / c.motion / the accumulate's output) and its parameters from cbFSR2
// (jitter, preExposure, frameIndex, render/display). Our RE4 port does the same, and this file is that route
// with DI2's numbers. Nothing here reads a title's API declaration: one route, one source per fact.
//
// WHAT IS DIFFERENT FROM RE4, AS DATA: this FSR2 has no velocity-convert and no depth-convert pass, so the raw
// vectors and the depth enter the chain at the SAME dispatch (the reconstruct pass reads both), and the
// render-size depth the chain works in is that pass's R32_FLOAT output. Hence two chain entries with the same
// pass_id - which is why the chain table carries pass ids.
#include "di2_profile.hpp"

namespace mgpu
{
namespace di2
{
namespace
{
using namespace mgpu::fsr2core;

// THE REPLACEMENT POINT. From the S1 run: among the six dispatches FSR2 makes inside one upscale call, this is
// the only one whose UAV equals the frame's output - on three consecutive frames, with the handle rotating. Two
// independent witnesses agree: its dispatch is 480x270 groups = 3840x2160 (display) while the source passes
// dispatch at 320x180 = 2560x1440 (render), and it is the only pass that reads the upscale history (RGBA16F at
// display) together with the vectors, the reconstructed depth and the luminance chain.
//
// A HASH IS A BUILD FINGERPRINT: a patch that recompiles FSR2 changes it. The profile is an explicit choice
// (FfxProfile=di2), never auto-detected; a mismatch shows up as "no pass row matched", not as a wrong replace.
const pass_entry kPasses[] = {
    { 0xfbd2dd5bu, role::accumulate, "out-writer" },
};

// THE CHAIN, IN FRAME ORDER. Entry 0 is the frame's first gather and clears the other fields (see gather_chain),
// so ordering is part of the data: the luminance pass runs first in this chain.
//
//   colour   luminance pyramid t0 : the game's own colour, RGBA16F at 2560x1440 (render size)
//   vectors  reconstruct t0       : the game's raw motion vectors, RG16F at 2560x1440 - the same resource the
//                                   title's own upscale call names, i.e. what FSR2's shaders consume
//   depth    reconstruct u2       : R32_FLOAT at 2560x1440, the depth this chain works in. THE SHAPE MATTERS:
//                                   the title's raw depth is a display-size depth+stencil (3840x2160, DXGI 19),
//                                   while the reference chain hands DLSS a render-size R32_FLOAT. FSR2 builds
//                                   exactly that here, so the port takes it from the chain instead of handing
//                                   DLSS a different shape and hoping.
//   output   out-writer u2        : the resource the title expects its upscaled frame in
const chain_slot kChain[] = {
    { 0x07e74148u, role::luma,       0u, false },
    { 0x240d257du, role::velocity,   0u, false },
    { 0x240d257du, role::depth,      2u, true  },
    { 0xfbd2dd5bu, role::accumulate, 2u, true  },
};

const profile kProfile = {
    "di2",
    kPasses,
    static_cast<uint32_t>(sizeof(kPasses) / sizeof(kPasses[0])),
    kChain,
    static_cast<uint32_t>(sizeof(kChain) / sizeof(kChain[0])),
    // cbFSR2, AS MEASURED ON THIS TITLE (S1 run, 32 words of root constants param=2). It is NOT FSR2 2.2.1's
    // struct layout, so no offset here is copied from another game:
    //   w0/w1 render 2560x1440 | w2/w3 3840x2160 | w7 frameIndex (0,1,2...) | w10/w11 jitter in render px |
    //   w26 preExposure - bit-identical to the title's own declaration on two frames (0x3e00814a).
    // tanHalfFOV is not used by this route; 0 leaves it out of the one line that prints it.
    { 128u, 0u, 2u, 7u, 10u, 26u, 0u },
    3u,                                  // src: the pass-chain provider label (as published from the chain)
    // depth_inverted, mv_low_res, mv_jittered - TITLE DATA, measured, not derived:
    //   depth: the chain's depth content reads STANDARD (far=1.0, near=0.0) - [R244] depth probe 3/3 on the
    //          declared depth (top 10% rows 0.0227 vs bottom 0.0000, 55.6% of samples at 0.0, 0.0% at 1.0).
    //          NOTE: the title's FSR2 create flags claim DEPTH_INVERTED (0x9, bit3). The measurement is the
    //          stronger evidence and the two runs that trusted the flag produced inverted-depth artifacts.
    //   vectors: at the render extent (flags bit1 clear), jitter-cancelled by the game (the bridge's
    //            mv_jittered means the vectors CARRY the jitter; here they do not).
    0u, 1u, 0u,
    { 0u, { 0u, 0u, 0u, 0u, 0u, 0u } },  // no camera pass: this title's lens fields are 0/0 (measured), so no lens
};
}   // namespace

const profile &get() { return kProfile; }
}   // namespace di2
}   // namespace mgpu
