// MGPU Bridge - the TAA-line profile (A2, 2026-12-06). PURE DATA; the core (fsr2_core.cpp) only
// consumes the fields. This is the "consumer declaration" lens: the title's TAA resolve is a pixel
// shader draw, and the pass's own SRV slots name colour/depth/velocity; no engine SDK, no REFramework.
#pragma once

#include <cstdint>

namespace mgpu
{
namespace taa
{

// A pixel-shader TAA pass, as data. `pass_id` is the PS bytecode FNV; 0 = no TAA route this run.
// `mv_scale_x/y` multiply the RENDER extent to get the units the consumer wants (RE Engine's
// velocity is clip-space, so +0.5 / -0.5 of render size; a title with pixel-space MVs would use 1/1).
// `provider` is the contract's provider label. The RE Engine provider is 5, a peer of the existing
// ones: 1 NGX, 2 FFX, 3 FSR2 pass-hash, 4 legacy FSR2. It is not a new transport; it is another row
// in the same `calibrator` table. `tdb`/`mv_decode` come from `taa_ref_catalog.hpp`.
struct data
{
    const char *name;
    uint32_t tdb;           // GameIdentity tdb_ver()
    unsigned mv_decode;     // 0 = raw f13 (TDB > 67), 1 = DMC5 conversion (TDB <= 67)
    unsigned provider;      // 5 = the RE Engine provider
    uint32_t pass_id;
    uint32_t depth_reg;
    uint32_t mvec_reg;
    uint32_t color_reg;
    uint32_t color2_reg;   // the TAA history/current sibling, logged only (selected by the profile author)
    uint32_t mask_reg;
    float mv_scale_x;
    float mv_scale_y;
    unsigned depth_inverted;
};

// Reads TaaProfile from mgpu.ini beside the add-on. Absent/unknown -> pass_id == 0 (the route stays out).
const data &pick();

}   // namespace taa
}   // namespace mgpu

