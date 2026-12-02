#pragma once
// ============================================================================
// depth_sel.hpp - [DF-2, 2026-11-21] the depth funnel wired to the delivery path.
//
// WHAT THIS IS. One decision per declaring call (the game's NGX evaluate, its FSR
// dispatch, its Streamline depth tag): WHICH handle fills the depth lane this
// frame. The decision itself is mgpu::depthfunnel::decide() - the operator's
// four-layer net, transplanted unchanged - and this file is only the glue around
// it: the keys, the per-process state, the accounting, and one log line.
//
// WHAT THIS IS NOT. It copies nothing, transitions nothing and binds nothing. The
// copy stays in gpu1's stream_depth_copy_state(), which is the route already
// measured (315,341 copies, 0 refusals in one 100-minute session). This file
// cannot break that route: with DepthFunnel=0 it is one relaxed load and the
// caller behaves byte for byte as it did before.
//
// THE ONE HAZARD IT EXISTS TO MAKE VISIBLE. PBZ declares depth from TWO handles of
// the same extent and format on alternating calls (measured 11-10 on the nc-base
// tree: the pack source flipped 1900 times in 1913 frames). A copy that takes
// "whatever this call declared" therefore alternates the delivered image. The
// funnel's L0 hold is designed for exactly that, and it is NOT switched on here:
// choosing between two live same-shape handles needs L1's identity facts (DSV role,
// draw share), which need a candidate snapshot, which this build does not carry.
// Holding the wrong one would deliver the previous frame's depth - a worse fault
// than the alternation. So today the funnel reports the alternation and the hold
// arrives with the census.
//
// CALLING DISCIPLINE. Called from the game's own thread, inside
// stream_depth_copy_state(), under its depth_cs try-lock. That is what makes the
// state below single-threaded by construction; do not call it from anywhere else
// without adding a lock.
// ============================================================================

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <unordered_map>

#include "diag.hpp"
#include "depth_funnel.hpp"

namespace mgpu::depthsel
{
namespace
{

std::atomic<bool> g_on{false};
std::atomic<bool> g_follow{true};

// The funnel's own state (its pin and its first-seen table).
depthfunnel::state g_st{};

// handle -> the D3D12 state it was last DECLARED in. Only ever read to answer
// "what state is the handle we are about to copy actually in". Bounded: a title
// that recreates its depth buffer every frame must not grow this without limit.
std::unordered_map<std::uint64_t, unsigned> g_state_of;

std::uint64_t g_frame = 0ull;      // funnel time, one tick per deciding call
std::uint64_t g_last_declared = 0ull;

// Accounting. Every one of these is a count of events, never a threshold.
std::uint64_t c_decisions = 0ull;
std::uint64_t c_contract = 0ull;
std::uint64_t c_none = 0ull;
std::uint64_t c_estimate = 0ull;
std::uint64_t c_declared_changes = 0ull;
std::uint64_t c_released = 0ull;
std::uint64_t c_hold_refused = 0ull;

// Last printed verdict, so [R801] prints on change rather than per frame.
int l_layer = -1;
int l_follow = -1;
std::uint64_t l_handle = 0ull;
std::uint64_t c_full_lines = 0ull;   // full lines printed; the rest is counted only

}   // namespace

inline void init(bool funnel_on, bool follow_contract)
{
    g_follow.store(follow_contract, std::memory_order_relaxed);
    g_on.store(funnel_on, std::memory_order_relaxed);
    char l[460];
    std::snprintf(l, sizeof l,
                  "[MGPU][R801] DEPTH FUNNEL %s | DepthFollowContract=%d | L0 contract is live; "
                  "L1 identity and L2 scoring have no candidate snapshot on this build, so the only "
                  "handle they can see is the declared one; L3 estimate needs a pin and a flow "
                  "producer, neither of which this build has. READ-ONLY on the route: it decides "
                  "which DECLARED handle is copied, never how or where.",
                  funnel_on ? "ON" : "OFF (the declared handle is copied directly, as before)",
                  follow_contract ? 1 : 0);
    mgpu::diag::info(l);
}

inline bool on() { return g_on.load(std::memory_order_relaxed); }

// Returns false when this frame must not be copied from the game's depth at all
// (the funnel said NONE/ESTIMATE); the seal then takes the tap exactly as before.
// `out_handle`/`out_state` are what to copy when it returns true.
inline bool decide(std::uint64_t declared, unsigned dw, unsigned dh, unsigned dfmt,
                   unsigned declared_state, const char *route,
                   std::uint64_t &out_handle, unsigned &out_state)
{
    out_handle = declared;
    out_state = declared_state;
    if (declared == 0ull) return false;
    if (!g_on.load(std::memory_order_relaxed)) return true;   // pre-DF behaviour, untouched

    // The state the game declared for THIS handle, remembered for the day the
    // hold is switched on (and for the sanity check below).
    if (g_state_of.size() > 8u) g_state_of.clear();
    g_state_of[declared] = declared_state;

    depthfunnel::input in{};
    in.contract = declared;
    in.contract_w = dw;
    in.contract_h = dh;
    in.contract_fmt = dfmt;
    in.contract_name = (route != nullptr) ? route : "none";
    // The depth image the game declared IS the render extent as far as this layer
    // can see; with no candidates the L1 extent filter has nothing to reject.
    in.render_w = dw;
    in.render_h = dh;
    in.lane_fmt = 0u;          // unknown here; L1 skips its bytes-per-texel filter at 0
    in.frame = ++g_frame;
    in.flow_ready = false;
    in.cands = nullptr;
    in.n = 0u;
    in.follow_contract = g_follow.load(std::memory_order_relaxed);

    const depthfunnel::result r = depthfunnel::decide(in, g_st);

    ++c_decisions;
    if (g_last_declared != 0ull && g_last_declared != declared) ++c_declared_changes;
    g_last_declared = declared;
    if (r.released) ++c_released;

    if (r.handle == 0ull) out_handle = 0ull;
    else out_handle = r.handle;

    if (r.src == depthfunnel::layer::contract) ++c_contract;
    else if (r.src == depthfunnel::layer::estimate) ++c_estimate;
    else ++c_none;

    // A held handle is only copied if we have seen the state the game declared for
    // it. Unseen -> fall back to the declared handle and count it: refusing to copy
    // one frame is recoverable, guessing a resource state is not.
    if (out_handle != 0ull && out_handle != declared)
    {
        const auto it = g_state_of.find(out_handle);
        if (it == g_state_of.end())
        {
            out_handle = declared;
            ++c_hold_refused;
        }
        else
        {
            out_state = it->second;
        }
    }

    // ---- the log line, rate-limited the way [R139]/[R188] are ----
    //
    // PRINTING IS LIMITED; COUNTING IS NOT. A title that alternates two handles calls
    // this twice per frame, and an un-limited line here is the Starfield lesson (86% of
    // a log was one line). The full line fires for the first few changes, which are the
    // informative ones, and after that the periodic totals line carries the count.
    const int layer_i = (int)r.src;
    const int follow_i = g_follow.load(std::memory_order_relaxed) ? 1 : 0;
    const bool changed_now = (layer_i != l_layer) || (out_handle != l_handle) || (follow_i != l_follow);
    if (changed_now)
    {
        l_layer = layer_i;
        l_handle = out_handle;
        l_follow = follow_i;
        if (c_full_lines < 6ull)
        {
            ++c_full_lines;
            char l[600];
            std::snprintf(l, sizeof l,
                          "[MGPU][R801] DEPTH PICK call=%llu | layer=%s | reason=%s | route=%s | "
                          "declared=0x%llx %ux%u fmt=%u state=0x%X | copied=0x%llx state=0x%X | "
                          "released=%d miss=%u | n_raw=%u n_l1=%u | pin_strength=%d contract_strength=%d | "
                          "declared_changes=%llu",
                          (unsigned long long)in.frame, depthfunnel::layer_name(r.src), r.reason,
                          in.contract_name, (unsigned long long)declared, dw, dh, dfmt, declared_state,
                          (unsigned long long)out_handle, out_state, r.released ? 1 : 0, r.contract_miss,
                          r.n_raw, r.n_l1, r.pin_strength, r.contract_strength,
                          (unsigned long long)c_declared_changes);
            mgpu::diag::info(l);
        }
    }

    if (c_decisions % 600ull == 0ull)
    {
        char l[520];
        std::snprintf(l, sizeof l,
                      "[MGPU][R801] DEPTH PICK totals: decisions=%llu | contract=%llu none=%llu "
                      "estimate=%llu | declared-changes=%llu released=%llu hold-refused=%llu | "
                      "THE NUMBER THAT MATTERS: declared-changes > 1 while extent and format never "
                      "changed is the game alternating two depth handles. The hold that fixes it "
                      "needs the census (L1 identity facts) and is not enabled here.",
                      (unsigned long long)c_decisions, (unsigned long long)c_contract,
                      (unsigned long long)c_none, (unsigned long long)c_estimate,
                      (unsigned long long)c_declared_changes, (unsigned long long)c_released,
                      (unsigned long long)c_hold_refused);
        mgpu::diag::info(l);
    }

    return out_handle != 0ull;
}

}   // namespace mgpu::depthsel
