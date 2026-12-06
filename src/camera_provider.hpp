// MGPU Bridge - camera provider (M2, 2026-12-05): a camera stated by a constant buffer.
//
// THE INTERFACE IS THE EXISTING calibrator::cam, not a new contract. The bridge already has one
// camera channel (calibrator.cpp `cam_publish`, from the title's DLSS-G block) and one consumer
// (gpu1_context.cpp, the XeSS-FG guide). This provider adds a SECOND SOURCE into a separate
// channel with the same struct, so the consumer can prefer the DLSS-G statement and fall back to
// this one - two providers, one interface, one consumer. (The plan said "KEY_CAMERA in
// calibrator::table"; the table has resources and extents, while the camera already had its own
// seqlock channel. Duplicating it into the table would create two camera contracts, which is the
// opposite of the plan's intent.)
//
// THE MATH IS THE REFERENCE'S, NOT OURS. RE4DLSS upscaler.cpp:1056-1111 (RtMatrices) derives
// world-to-view from SceneInfo.transposeViewMat and view-to-clip = inverse(world-to-view) *
// viewProjMat; it validates with LooksLikeProjection and an orthonormality test, and it rejects
// the mirrored second view by the sign of the projection's x scale. This file is that code,
// parameterised by the profile's word offsets.
#pragma once

#include <cstdint>

#include "fsr2_core.hpp"

namespace mgpu
{
namespace camera
{

struct frame
{
    float world_to_view[16];
    float view_to_clip[16];
    float pos[3];
    bool w2v_ok;
    bool v2c_ok;
    unsigned layout;   // 1 = transposeViewMat read as columns, 2 = as rows, 0 = unusable
};

// SceneInfo -> camera. `words` is the raw 528-byte block as floats. `render_w/h` is the main view's
// render size from the last cbFSR2 (0 = not known yet: the size check is then skipped, the matrix
// checks still run). Returns false and sets *why on the first failed check; every check is the
// reference's, in its order.
bool from_scene_info(const float *words, uint32_t word_count, const fsr2core::scene_info_layout &l,
                     uint32_t render_w, uint32_t render_h, frame &out, const char **why);

// Hands the camera to the calibrator's SceneInfo channel. Never blocks the caller beyond the
// publish mutex; a failed publish is a false, never a partial camera.
bool publish(const frame &f);

}   // namespace camera
}   // namespace mgpu
