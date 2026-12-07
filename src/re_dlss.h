// MGPU Bridge - TAA B (2026-12-06): the DLSS backend the TAA->DLSS adapter calls.
//
// WHAT THIS IS. The adapter (REFramework's TemporalUpscaler, RE2/RE-engine) only has to provide two
// things: a command list that is submitted this frame, and an output texture. The FOUR INPUTS come
// from A's identification handoff (mgpu_re_provider_publish stores the frame; mgpu_re_last_frame hands
// it over), which is exactly the architecture: A identifies, B converts, C feeds the consumers.
//
// WHAT IT IS NOT. It does not publish a contract, declare depth or copy vectors. B replaces the image
// and stops there. With TaaBackendBridge=1 the consumers are fed by C (the NGX evaluate capture); A's
// own table publish and finish-effects feed are off (see gpu1_context::taa_backend_bridge).
#pragma once

#include <stdint.h>

// 1 = TaaBackendBridge is on. The adapter asks this once at init so the switch lives in ONE place
// (the bridge's key) and the adapter never parses mgpu.ini itself.
extern "C" __declspec(dllexport) int mgpu_re_taa_active();

// Creates (or reuses) the display-size output texture on `device` and returns it (ID3D12Resource*).
// UNORDERED_ACCESS: DLSS writes it and the adapter copies it to the backbuffer.
extern "C" __declspec(dllexport) void *mgpu_re_dlss_init(void *device, unsigned display_w, unsigned display_h,
                                                         unsigned format);

// Evaluates DLSS for the frame A last identified, writing `output` on `cmd_list`.
// 1 = wrote the output; 0 = did not (the adapter must leave the frame to the game).
extern "C" __declspec(dllexport) int mgpu_re_dlss_eval(void *cmd_list, void *output);

// Releases the DLSS feature and the output texture.
extern "C" __declspec(dllexport) void mgpu_re_dlss_release();
