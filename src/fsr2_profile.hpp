// MGPU Bridge - which FSR2 profile this session uses (2026-12-06).
//
// WHY THIS IS ITS OWN FILE. `fsr2_core.cpp` may not name a title, and every profile is a title's name. So the
// choice lives here, in one function, and it reads ONE key: FfxProfile. Absent = re4, i.e. every existing run
// of this add-on behaves exactly as before this file existed.
//
// NO AUTO-DETECTION, DELIBERATELY. A profile row is a build fingerprint (FSR2's bytecode hash for a specific
// compiled chain), so guessing which profile a title needs is guessing about a binary. When the guess is wrong
// the failure mode is a wrong dispatch being replaced, which looks like a rendering bug in the game. An explicit
// key makes the wrong-profile case visible as "the pass row did not match" in the log, with the profile named.
#pragma once

#include "fsr2_core.hpp"

namespace mgpu
{
namespace fsr2profile
{
// Reads FfxProfile from mgpu.ini. MUST be called from DllMain, before the game creates its pipelines - the
// title builds its whole FSR2 chain before the swapchain exists and ReShade does not replay init_pipeline.
// Unknown value: keeps re4 and says so once, because a typo must neither disable the route silently nor pick
// another title's data silently.
const fsr2core::profile &pick();
}   // namespace fsr2profile
}   // namespace mgpu
