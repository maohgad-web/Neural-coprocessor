#pragma once

// MGPU Bridge - R440 the vectors validated against the game's own pair of frames, and the wave
// (0.7.0 discovery, off by default: MVecValidate=1|2|3; no line or 0 = this module does not exist - no key read
// beyond that one, no texture, no kernel, no extra pass, no log line, no file).
//
// WHAT THIS IS FOR
//
// At the pick the neural card holds the picked game frame G_B, the game frame it evaluated last G_A, and the
// vectors v_B the model is about to be handed. Equation (1) of the linear-rendering ledger, G_B(x) = G_A(x + d),
// is a test with two answers per texel: following the vector explains the picture, or it does not. This module
// runs that test on every texel of the handed vector texture, before the model reads it:
//   - a texel whose vector is shorter than MVecValidateStatic pixels is handed an EXACT zero (a still surface
//     must not be resampled between pixels every frame: Feeder's rule on static pixels);
//   - a texel whose vector makes the frame before match this frame better than not moving keeps it;
//   - a texel whose vector does not (two evaluates in a row) is handed zero; one success restores it.
// With MVecValidate=1 the test only measures (the model is handed what it was). With 2 the model is handed the
// validated copy. With 3 the module is the calibrator's first lever: it judges "as handed", "validated" and
// "the zero field" on the wave below, hands the steadiest, lands and stops; it runs again when a pass is rebuilt
// or the vector buffer changes.
//
// THE WAVE (equation (8) of the ledger), per evaluate, from the same texels and the neural output:
//   m    mean length of the handed vectors (camera / scene motion, in vector pixels)
//   r    evaluates since m fell below MVecValidateRest (time since the stop)
//   rho  the shown picture's change against the game's own change, over the static texels
//   phi  the share of static texels whose shown change flipped sign against the evaluate before (period 2)
//   beta the mean lift of the shown picture over the game's dark static texels, in 8-bit steps
// Written to mgpu\mgpu_wave_<time>.csv beside the log (one row per evaluate) and summarised in the log per bin
// of r every 300 evaluates ([R440] WAVE).
//
// WHAT IT NEVER DOES
//
// It does not hold the neural frame, wait for anything, take a lock, rebuild a pass or write to mgpu.ini. Its two
// compute passes are in the stream's own list on the bridge thread, on frames with vectors, in the plain
// full-frame shape only. It reads the game's frames and the model's output; it changes what the model is handed
// only with 2 (always) or 3 (after a landing that is not "as handed").
//
// WHERE THE PARTS ARE
//   mv_validate.cpp  this module: the two kernels, the kept luminances, the counters and their readback, the wave
//                    file, the landing.
//   gpu1_context.cpp doors only (search "R440").
//
// THE CONTRACT
//   - Keys, read at arm: MVecValidate=1|2|3; MVecValidateStatic (0.20 vector px); MVecValidateRest (0.50 vector
//     px, the m under which the picture counts as at rest).
//   - Holds no gpu1_context type. Bridge thread only: pre() before the passes and post() after the last pass,
//     both inside the stream's list; collect() after that list has run (the stream has already waited for it).
//   - pre() returns the texture the model is to be handed in place of the game's, or null for "as handed". The
//     returned texture has the game's vectors' size, the format R16G16_FLOAT, the same units (the caller hands the
//     same scale and subrect), and rests in NON_PIXEL_SHADER_RESOURCE until the next pre().
//   - Never fatal: a kernel or allocation failure leaves the module off with one line.
//   - Costs: three R16F textures and one R8 at the vectors' size, one R16G16F (two with 3), two compute passes and
//     one 128-byte readback per evaluated frame with vectors.

#include <windows.h>
#include <d3d12.h>

namespace mgpu::mvv
{
struct arm_info
{
    ID3D12Device *dev = nullptr;        // the neural device (borrowed)
    unsigned W = 0, H = 0;              // the neural pass's native extent (the colour)
    unsigned mw = 0, mh = 0;            // the vector texture's extent (the lane's)
    DXGI_FORMAT mv_fmt = DXGI_FORMAT_UNKNOWN;       // the lane's format
    DXGI_FORMAT colour_fmt = DXGI_FORMAT_UNKNOWN;   // the colour's format
};

// At arm, after the stream's textures exist. Reads the keys. False (and off) without MVecValidate.
bool arm(const arm_info &i);

// One relaxed load.
bool active();

// The key as read at arm (1, 2 or 3; 0 when off).
int mode();

// Said once per arm: this frame is not the plain full-frame shape (gpu1_context's bits, as R418's / R427's).
void shape_skip(unsigned why);

// A pass's feature was rebuilt (the panel, x1 <-> x2, Residual / Native): with 3 the landing is judged again.
void pass_rebuilt();

struct pre_frame
{
    ID3D12Resource *game = nullptr;     // the picked game frame (NON_PIXEL_SHADER_RESOURCE)
    ID3D12Resource *mv = nullptr;       // its vectors as the lane holds them (NON_PIXEL_SHADER_RESOURCE)
    float sx = 0.0f, sy = 0.0f;         // the scale the model is handed for this evaluate (frames elapsed included)
    unsigned elapsed = 1;               // game frames since the evaluate before
    unsigned parity = 0;                // picks the descriptor set
    unsigned long long f = 0;           // this evaluate's game frame
    bool dlss = true;                   // the game's own upscaler ran on this frame (false = a menu: not judged)
};

// Before the passes, inside the stream's list. Returns the texture to hand the model (null: as handed). Leaves
// every resource of the caller in the state it found.
ID3D12Resource *pre(ID3D12GraphicsCommandList *cl, const pre_frame &fr);

// After the last pass, inside the stream's list: the wave's neural side. `out` rests in UNORDERED_ACCESS and is
// left so. Nothing happens if pre() did not run this frame.
void post(ID3D12GraphicsCommandList *cl, ID3D12Resource *out, unsigned parity);

// After the list has run: the counters into the wave, the file, the lines, the landing.
void collect();

// R443: true once per detection of the not-this-frame's signature (the evaluate before still, this one every texel
// moving with a fifth leaving the frame, consecutive game frames), with its game frame. Read and cleared by the caller
// (gpu1_context's R442 guard on the tail copy). One relaxed load when nothing was seen.
bool tail_suspect(unsigned long long &f);

// R444: the game frame of the last stop after a wild move (motion of 16 px or more on 6 consecutive evaluates,
// then a still evaluate within 30 game frames), 0 if none this arm. gpu1_context's held verdict (MVecTailGuard)
// does not let the TAIL carry until the judge has compared frames after one of these.
unsigned long long last_stop_frame();

void release();
}
