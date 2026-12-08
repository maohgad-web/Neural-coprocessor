#pragma once

// MGPU Bridge - R436 path-tracing vectors (0.6.1)
//
// WHAT THIS IS FOR
//
// With path tracing the game runs DLSS Ray Reconstruction (NGX feature 13) and sets its MotionVectors parameter to
// a FOUR-channel float texture (DXGI 10). Without path tracing it sets a two-channel one (DXGI 34). The add-on's
// vector source on a title with the game's NGX table is that parameter (R289, 0.3.1), so with path tracing DLSS-NR
// was handed the four-channel texture, and the neural frame strobes with it. Two-channel vectors do not strobe.
// Ray Reconstruction keeps its own two-channel copy of the game's vectors on the game's device: the texture NGX
// names nv.sl.tex2d.resource.dlssd.PrevMvecNondilated, the size of the vectors the game declares. With this module
// on, while Ray Reconstruction is running, that texture is the vector source.
//
// THE CONTRACT
//   - OPTIONAL MODULE, its own key in mgpu.ini, read once at attach:
//       PTVectors   1: on. Absent or anything else: off - source() returns 0, hold() is false, nothing changes.
//   - In force only while a Ray Reconstruction feature is the scene feature being evaluated (calibrator::rr_running),
//     and then only when the stream was armed with it running, or the panel's Path Tracing button was pressed after
//     the arm. The button counts for the arm it was pressed in.
//   - Which texture: the census's two-channel float buffer (R16G16_FLOAT) of the declared size whose D3D name holds
//     PrevMvecNondilated (probe.cpp tags it at its own barrier). None tagged yet: the one already offered, else the
//     first, and the log says it may not be the vectors; the named one replaces it when seen. Held while it exists.
//   - How it is carried: by the copy at the tail of the frame (MVecBarrierSource=2, the default). While in force,
//     gpu1_context keeps the vector judge in its TAIL phase and the copy at the DLSS call off: that copy takes the
//     declared four-channel texture, which a two-channel lane refuses (gpu1::set_mvec_tail_only).
//   - The vector lane is laid out once per launch, at the arm. So before the arm, with Ray Reconstruction running and
//     the texture not in the census yet, the arm is asked to wait (hold(), 7 s at most), and while the stream
//     produces the texture is the source only if the lane has its size and format and the tail copy exists. Else
//     the vectors stay the game's until the next launch, said once with both shapes.
//   - Game render thread, atomics only. It takes no lock and writes nothing of the stream.
//   - Leans on a name inside NVIDIA's Ray Reconstruction. A DLSS version that renames the texture: the "first one"
//     path above, and its line.
//
// TO REMOVE: these two files; the CMakeLists line; in dllmain.cpp the lines marked R436 (init, the block at the R103
// override, button(), status()); calibrator.cpp g_rr / rr_add / rr_remove / rr_running; probe.cpp the g_like_* atomics,
// r436_name, cand::tag and the block marked R436 in dump(); gpu1_context.cpp set_mvec_tail_only, set_mvec_arm_hold,
// stream_mvec_lane and the two blocks marked R436b / R436d.

namespace mgpu::ptvec
{
// Once, at attach. Reads the key.
void init();

// The panel's Path Tracing button was pressed. One atomic store.
void button();

// Game render thread, once per frame, where a contract title's vector source is set. `producing`: the stream is armed
// and producing. `w`, `h`: the size of the vector buffer the game declares. `lane_*`: what this arm's vector lane was
// laid out for and whether it has the tail copy (gpu1::stream_mvec_lane). Returns the handle to use in place of the game's, or 0 = not in force (the
// caller hands the game's, as before).
unsigned long long source(bool producing, unsigned w, unsigned h, unsigned lane_w, unsigned lane_h, unsigned lane_fmt,
                          bool tail_route);

// Any thread. Ray Reconstruction is running, the stream is not armed yet and the texture has not been found yet:
// the arm should wait (a few seconds at most), so the lane is laid out for the texture and not for the buffer the
// game declares. False with the key off.
bool hold();

// For the panel, any thread: one line on what the module is doing, or nullptr (key off, or no Ray Reconstruction).
const char *status();
}
