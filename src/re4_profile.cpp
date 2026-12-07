// MGPU Bridge - the RE4 profile (M1/M2, 2026-12-05). PURE DATA; see re4_profile.hpp for sources.
#include "re4_profile.hpp"

namespace mgpu
{
namespace re4
{
namespace
{
using namespace mgpu::fsr2core;

// RE4's FSR2 2.1 chain, Quality. From RE4DLSS docs/shaders and docs/FINDINGS.md.
const pass_entry kPasses[] = {
    { 0x1e379886u, role::reactive,   "reactive-mask" },
    { 0x5469503eu, role::velocity,   "velocity-convert" },
    { 0xd2efdab0u, role::depth,      "depth-convert" },
    { 0xaa8d773eu, role::luma,       "luminance-pyramid" },
    { 0x26f116bau, role::prepare,    "prepare-input" },
    { 0x7bfbae60u, role::reconstruct, "reconstruct-dilate" },
    { 0x99b4b3b1u, role::depth_clip, "depth-clip" },
    { 0x370d5579u, role::lock,       "lock" },
    { 0x226d3330u, role::accumulate, "accumulate" },
    { 0x1cfde08au, role::rcas,       "rcas" },
};

// The five textures the reference gathers (upscaler.cpp:1614-1621), each read at the pass that produces it.
// The pass ids come from the table above; order matters only in that entry 0 is the frame's first gather and
// clears the chain (reactive-mask runs first in this chain, as it always has here).
const chain_slot kChain[] = {
    { 0x1e379886u, role::reactive,   0u, true  },   // reactive mask   u0
    { 0x5469503eu, role::velocity,   0u, true  },   // velocity        u0
    { 0xd2efdab0u, role::depth,      0u, true  },   // depth           u0
    { 0xaa8d773eu, role::luma,       0u, false },   // colour          t0
    { 0x226d3330u, role::accumulate, 0u, true  },   // output          u0
};

const profile kProfile = {
    "re4",
    kPasses,
    static_cast<uint32_t>(sizeof(kPasses) / sizeof(kPasses[0])),
    kChain,
    static_cast<uint32_t>(sizeof(kChain) / sizeof(kChain[0])),
    { 144u, 0u, 2u, 7u, 10u, 28u, 29u },   // cbFSR2, FSR 2.1
    3u,                                    // the contract's provider label: the pass-hash route
    // depth_inverted, mv_low_res, mv_jittered.
    //
    // M5 (2026-12-05): mv_jittered is 0, not 1. RE4's velocity-convert (cs5469503e) writes
    // (velocity.xy - fProjSpaceJitter) * (0.5, -0.5): the jitter is already SUBTRACTED, so the
    // vectors are jitter-CANCELLED. The bridge's field means "the vectors already CARRY the jitter"
    // (calibrator.cpp: "game already baked it in"), which is the opposite. Declaring 1 made XeFG
    // warn CONTRACT CONFLICT (double compensation) while its own JITTERED_MV init flag was already
    // 0 - the declaration was the only thing wrong. One field, one arm.
    1u, 1u, 0u,
    { 0x4c66de88u, { 528u, 0u, 16u, 28u, 92u, 98u } },   // camera: rayTracingUpscale, SceneInfo
};
}   // namespace

const profile &get() { return kProfile; }
}   // namespace re4
}   // namespace mgpu
