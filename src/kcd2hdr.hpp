// MGPU Bridge - KCD2 HDR10 quirk (2026-12-05, operator-approved).
//
// WHY THIS EXISTS
// KCD2 1.5.6's r_HDROutput callback selects r_HDRPipeline=1 (scRGB FP16) when
// HDR is enabled. XeSS-FG supports only HDR10 / R10G10B10A2 (fmt 24), so with
// scRGB the frame-generation handover returns -4 and cannot arm. The game has a
// second, built-in HDR10 pipeline (r_HDRPipeline=2); it is not exposed in the
// player UI, and the callback overwrites r_HDRPipeline=2 written in user.cfg.
//
// This module is the operator-approved one-byte quirk that OptiScaler also uses
// for KCD2 (tests/kcd2_hdr): change the callback's mov edx,1 to mov edx,2 at
// RVA 0x1DEC4C0 + 0x80. It is IN MEMORY ONLY - no file is modified; restarting
// the game restores the original byte.
//
// SAFETY
//   - Off by default: Kcd2Hdr10=1 in mgpu.ini is required.
//   - Only the exact WHGame.dll build is touched: PE timestamp 0x6A350E20,
//     SizeOfImage 0x05B2D000, and the complete 175-byte callback must match.
//   - Any mismatch logs one warning and leaves the game alone; it never hard-fails
//     the arm.
//   - This is a game-specific exception to the project's "do not modify what the
//     game declares" rule, taken because the operator wants frame generation and
//     HDR10 is the only HDR mode XeSS-FG accepts. It is not part of the general
//     transport path.
#pragma once

namespace mgpu::kcd2hdr
{
// Call as early as possible (DllMain and the first init events). Idempotent.
// Reads Kcd2Hdr10 from mgpu.ini; absent or 0 = no-op.
void apply_if_requested();
}
