#pragma once

// MGPU Bridge - R436 path-tracing vectors (0.6.1)
//
// WHAT THIS IS FOR
//
// With path tracing the game runs DLSS Ray Reconstruction (NGX feature 13) and declares a different vector buffer for
// it than the velocity buffer it declares without path tracing. Since 0.3.1 (R289) the add-on hands DLSS-NR the buffer
// the game declares; with that one the neural frame strobes. The velocity buffer is still there, in the census. With
// this module on, while Ray Reconstruction is running, the census's velocity buffer is the vector source instead.
//
// THE CONTRACT
//   - OPTIONAL MODULE, its own key in mgpu.ini, read once at attach:
//       PTVectors   1: on. Absent or anything else: off - source() returns 0 and nothing changes.
//   - In force only while the game's Ray Reconstruction feature is the one being evaluated, and then only when the
//     stream was armed with it running, or the panel's Path Tracing button was pressed after the arm.
//   - While the stream produces, only if this arm's vector lane has the velocity buffer's size and format (the lane
//     refuses any other buffer). Else the vectors stay the game's until the next arm, said once with both shapes.
//   - The button counts for the arm it was pressed in.
//   - The buffer: the first one in the census's own order that is a two-channel float buffer (R16G16_FLOAT) of the
//     size of the vectors the game declares. None found: not in force, said once in the log.
//   - Game render thread, atomics only. It takes no lock and writes nothing of the stream.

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
