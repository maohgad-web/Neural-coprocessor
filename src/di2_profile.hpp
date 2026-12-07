// MGPU Bridge - the Dead Island 2 profile (2026-12-06). PURE DATA.
//
// SHAPE. This is the SAME route the reference implementation uses (RE4DLSS upscaler.cpp OnAccumulate) and the
// same one our RE4 port was accepted on: the four resources come from the FSR2 CHAIN, the parameters come from
// cbFSR2, and the only title-specific things are the numbers in this file - which pass fills which chain slot,
// where the cbFSR2 fields sit, and the title's own depth/vector conventions.
//
// WHAT WAS DELIBERATELY THROWN AWAY: an earlier version of this profile used the title's LEGACY FSR2 API
// declaration (FfxFsr2DispatchDescription) as its input source. It replaced frames (4200/4200 evaluate success)
// and it was still wrong twice over: the declared depth is a display-size depth+stencil that the reference chain
// never uses, and the declared create flags claim an inverted depth that the depth's own content contradicts.
// Both mistakes vanish once the inputs come from the chain, because the chain is what FSR2 itself works in.
//
// SOURCES, so a future profile is built the same way:
//   pass id       S1 run's pass dump, three consecutive frames, the only hash whose UAV equals the frame output
//                 (RUN_20261206_DI2_S1_slot_targets_ZH.md);
//   chain slots   the pass dump's t/u registers + the descriptor catalogue's (w,h,fmt) for each of them;
//   cbFSR2        the 32 raw words printed by the S1 run, pre-exposure settled by bit-equality with the title's
//                 own declaration (0x3e00814a at w26, two frames);
//   depth polarity [R244] depth probe 3/3 reading STANDARD on the depth content (the create flag disagrees and is
//                 not used - see the note in the .cpp).
#pragma once

#include "fsr2_core.hpp"

namespace mgpu
{
namespace di2
{
const fsr2core::profile &get();
}
}   // namespace mgpu
