// MGPU Bridge - the RE4 profile (M1/M2, 2026-12-05). PURE DATA.
//
// Everything a title contributes to the FSR2 anchor lives here: pass ids and roles, the chain's t/u
// slots, cbFSR2's word offsets, the title's depth/vector conventions, and the camera pass with its
// SceneInfo word offsets. The core (fsr2_core.cpp) contains none of these numbers.
//
// SOURCES, so a future profile is built the same way:
//   pass ids      GreatDanish1026/RE4DLSS docs/shaders/*.cso, FNV-1a 32 of the bytecode; verified
//                 against the .cso files with 80_logs/study_re4dlss_src/fnv_probe.cpp;
//   cbFSR2        RE4DLSS upscaler.cpp:66-74 (FSR 2.1 layout);
//   chain slots   RE4DLSS upscaler.cpp:1614-1621 (reactive u0, velocity u0, depth u0, luma t0,
//                 accumulate u0);
//   camera        RE4DLSS upscaler.cpp:886-897 + RtMatrices 1056-1111, pass 0x4c66de88
//                 ("rayTracingUpscale"), SceneInfo 528 bytes (common.hpp:58).
#pragma once

#include "fsr2_core.hpp"

namespace mgpu
{
namespace re4
{
const fsr2core::profile &get();
}
}   // namespace mgpu
