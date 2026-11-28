#pragma once
// ============================================================================
// mvec_funnel.hpp - the vector acquisition net, as a PURE function.
//
// H3 (2026-11-11). The depth funnel already answers "which depth, and why" with
// one candidate snapshot, hard identity filters, a small score and a pin. The
// vector side never had that shape: it copied whatever ReShade bound, and the
// route/selector layers around it changed sources at load. This file gives the
// vector side the same skeleton, with the two differences that matter:
//
//   * L0 is the NGX evaluate block's OWN MotionVectors (the inline hook's
//     capture), not the calibrator table's last writer and not the ReShade bind;
//   * the decision is made at the evaluate/barrier moment, immediately before
//     the copy, because a bind fires BEFORE the pass and carries the previous
//     frame's field.
//
// LAYERS (H4: CENSUS-FIRST)
//   L3  census     every acquisition channel: evaluate block, bind/tap, census,
//                  role. No early block gate - the block is a pool member here.
//   L2  content    role/bind/census/source score + write age + barriers; the
//                  block gets only a tie-break, never the 500-point anchor that
//                  made the camera-only field win.
//   L1  identity   2D, 2-channel, sane extent, written recently, not ours.
//   L0  contract   the block handle only CONFIRMS/labels the winner; it cannot
//                  create a winner by itself.
//   hold           keep the pinned identity while it is still valid; otherwise
//                  NONE. Motion is never estimated here - optical flow is a
//                  separate producer and is not part of this funnel.
//
// No Windows, no D3D12, no ReShade: plain data, callable from a unit test.
// ============================================================================

#include <algorithm>
#include <climits>
#include <cstdint>

namespace mgpu::mvecfunnel
{

struct candidate
{
    std::uint64_t handle = 0ull;
    std::uint32_t w = 0u, h = 0u, fmt = 0u;
    std::uint32_t acq_age = 0xffffffffu;   // frames since the last write->read edge
    std::uint64_t barriers = 0ull;
    bool in_census = false;
    bool is_block = false;                 // the handle this evaluate declared
    bool is_role = false;                  // the drawn-into role pick at render extent
    bool is_bind = false;                  // the game's own bind/tap source (11/03 route)
    bool is_pin = false;                   // the pinned identity carried into this census
    // H4e: the reference build's eligible table. Only these rows may win on
    // source/area; block/bind/role outside this table are confirmation only.
    bool eligible = false;
    unsigned rank = 0u;                    // reference census rank; only meaningful if rank_valid
    // [DF-16] `rank` is a CENSUS fact. This tree has no census, so the caller must leave this
    // false; otherwise the table's insertion order silently becomes a 350-point advantage.
    bool rank_valid = false;
    // H4d content facts (mvec_grade / [R75]); ungraded means "no evidence yet",
    // not "bad". A graded row with zero>=95 or |v|>0.20 is a scratch/dead field.
    bool graded = false;
    unsigned grade_zero = 0u;              // 0..100
    unsigned grade_mean_milli = 0u;        // |v| * 1000 (raw/normalized units)
    bool grade_changed = false;
    // ==================================================================================
    // [DF-13, 2026-11-21] THE ONE EXTENSION THIS TREE NEEDS, AND WHY.
    //
    // This file was written where the delivered field is in SCREEN-FRACTION units, so its only
    // magnitude test is "implausibly LARGE" (grade_mean_milli > 200 in score_of - |v| > 0.2 of the
    // screen, about 445 px at 2228). Measured on PBZ 2026-11-21 with the game's own frame
    // generation on, the declared vectors arrive in TWO conventions from two different identities:
    // |x| mean 60-150 (PIXELS - the contract itself says MVecScale 1.0) and |x| mean 0.005-0.2
    // (fraction-like). Feeding raw numbers would make this funnel reject the PIXEL field as
    // "implausibly large" and accept the fraction one - exactly backwards. So the caller states
    // which convention it MEASURED, and this one term expresses the finding: a pixel-unit field is
    // the one that reprojects; a fraction-unit one is as good as no motion. Nothing else is
    // changed - the dead-field test (grade_zero >= 95) is the one this file already had.
    // 0 unknown, 1 pixel-unit (usable), 2 fraction-unit (as good as no motion), 3 dead
    unsigned unit_class = 0u;
};

struct input
{
    std::uint64_t frame = 0ull;
    std::uint32_t render_w = 0u, render_h = 0u;
    std::uint32_t lane_w = 0u, lane_h = 0u;
    // H4f: the reference g_pick_locked anchor. Before the stream has produced a
    // valid copy, the funnel may pick a fresh eligible source but must NOT pin
    // it; a load can kill that source before any frame reaches the consumer.
    bool producing = false;
    // [DF-16] The consumer's reuse window in produced frames (2 x (MultiFrameCount+1) presents).
    // The caller passes fgmap::reuse_window(); 0 keeps the historical 60-frame fallback for a
    // caller that has no frame generator.
    unsigned reuse_window = 60u;
    // [DF-17 2026-11-25] THE SCALE THAT WILL BE APPLIED, so the unit verdict is relative to it.
    //
    // A unit class is not a property of the bytes alone; it is a property of the bytes AND the scale
    // the consumer is told to apply. This file judged the field in isolation, and on 2026-11-25 that
    // produced a wrong answer on the first non-DLSS lane we ever fed it: with the game on FSR there is
    // no vector contract, the lane carried a UV field (|x| 0.002-0.06), the bridge had already bound
    // MVecScale=(2880,1620) so that UV x extent IS the pixel motion - and the funnel called it
    // "fraction-unit, no motion for the model" and answered pick=0x0 at f=6629 ([R486d]).
    // [R78] simultaneously printed scale=(2880.000,1620.000) and [R257e] effective |x| mean=77.63.
    // Kept at 1.0 by default, which is the DLSS-contract case and byte-identical to before.
    float scale_x = 1.0f, scale_y = 1.0f;
    const candidate *cands = nullptr;
    std::uint32_t n = 0u;
};

// True when the consumer will scale the field by the frame extent, i.e. a UV/NDC field becomes pixels.
inline bool uv_scaled(const input &in) noexcept { return in.scale_x > 1.5f || in.scale_y > 1.5f; }

struct state
{
    std::uint64_t pin = 0ull;
    std::uint32_t pin_w = 0u, pin_h = 0u, pin_fmt = 0u;
    std::uint64_t pin_frame = 0ull;
    // H3: two consecutive frames without any valid candidate release the pin.
    // This is an event count, not a wall-clock window; it exists so a dead
    // handle cannot be held forever and copied after the game freed it.
    std::uint32_t pin_miss = 0u;
};

struct result
{
    const char *layer = "NONE";
    const char *reason = "none";
    std::uint64_t handle = 0ull;
    std::uint32_t w = 0u, h = 0u, fmt = 0u;
    int score = 0;
};

inline bool two_channel(std::uint32_t f) noexcept
{
    // [DF-14] 34 = R16G16_FLOAT, 37 = R16G16_SNORM, 10 = R16G16B16A16_FLOAT (FOUR channels,
    // 8 B). The name is historical: the lane is armed from the game's own MV resource, so all
    // three are valid LANE formats, and removing 10 would break a four-channel lane title.
    // The filter is only as good as the format it is given: note_declared() currently passes
    // the lane's own format for every row (V9), so it cannot reject a source whose real format
    // differs until the probe catalogue supplies that description.
    return f == 34u || f == 37u || f == 10u;
}

inline bool plausible(const candidate &c, const input &in) noexcept
{
    if (c.handle == 0ull) return false;
    if (c.w < 64u || c.h < 64u) return false;
    if (!two_channel(c.fmt)) return false;
    if (in.lane_w != 0u && c.w > in.lane_w) return false;
    if (in.lane_h != 0u && c.h > in.lane_h) return false;
    // A vector field at least half the render width; smaller is a probe/scratch.
    if (in.render_w >= 128u && c.w * 2u < in.render_w) return false;
    if (in.render_h >= 128u && c.h * 2u < in.render_h) return false;
    return true;
}

inline int score_of(const candidate &c, const input &in) noexcept
{
    int s = 0;
    // H4e: the reference build's rule, reproduced. The eligible census pick is
    // the authority; rank 0 (largest area / strongest barrier evidence) wins.
    // block/bind/role are confirmation only and must not buy a source by name.
    // [DF-16] A REAL RANK OR NO RANK. `rank` is the reference census order; when the caller has
    // no census (rank_valid=false) every eligible row gets the same 500 and the table's insertion
    // order cannot buy points.
    if (c.eligible) s += c.rank_valid ? (500 - (int)std::min<unsigned>(c.rank, 8u) * 50) : 500;
    if (c.is_pin && c.eligible && in.producing) s += 80;   // reference g_pick_locked hold
    if (c.is_block) s += 5;                   // L0 confirmation only
    if (c.is_bind) s += 5;                    // same handle may also be bind
    if (c.is_role) s += 5;
    if (c.in_census && !c.eligible) s += 10;  // live but rejected by the reference filters
    // H4d: content evidence is a small tie-break, not a source selector.
    if (c.graded && c.grade_changed) s += 20;
    if (c.graded && c.grade_zero < 5u) s += 10;
    if (c.graded && c.grade_mean_milli < 120u) s += 5;
    // [DF-13] THE ONE NEW TERM, and it is a MEASURED fact, not a threshold to tune: a declared
    // field whose |v| reads in pixels reprojects; one that reads as a screen fraction (or dead
    // pixels) does not. Weighted above the structural terms because it is the difference between
    // a usable guide and none, and below `eligible` so the census still has the last word when
    // both identities measure the same.
    // [DF-14] DIAGNOSTIC ONLY. Nothing delivers this ranking any more: the lane copies the handle
    // the game declared. The [DF-13] unit term below is kept because it makes the LOG distinguish
    // a reprojectable field from a no-motion one; it must never become a source selector again.
    // [DF-17 2026-11-25] AND IT IS NOW RELATIVE TO THE BOUND SCALE. A FRAC verdict used to be a
    // flat -150 ("as good as no motion"), which is right only while the consumer is told scale 1 -
    // the DLSS-contract shape. With a non-unit scale bound, UV * extent IS the pixel field, so it
    // scores as usable. Without this, the sieve would have refused a correct field on the FSR lane.
    if (c.unit_class == 1u) s += 400;         // pixel-unit: the field a denoiser can reproject with
    else if (c.unit_class == 2u) s += uv_scaled(in) ? 390 : -150;   // UV + extent-bound scale = pixels
    else if (c.unit_class == 3u) s -= 250;    // measured dead (>=95% zero)
    if (c.acq_age <= 1u) s += 200;            // written this/next frame
    else if (c.acq_age <= 4u) s += 60;
    else if (c.acq_age <= 12u) s += 10;
    s += (int)std::min<std::uint64_t>(c.barriers, 120ull);
    if (in.render_w != 0u && in.render_h != 0u &&
        c.w == in.render_w && c.h == in.render_h) s += 30;
    // H4b: the breadth pass includes half-res (1114x628) candidates the eligible
    // snapshot dropped. They are valid low-res sources but must not outrank a
    // full render-extent field on shape alone.
    if (in.render_w != 0u && c.w < in.render_w) s -= 80;
    return s;
}

inline result decide(const input &in, state &st)
{
    result r{};

    const candidate *best = nullptr;
    // [DF-13c, 2026-11-21] A NEGATIVE SCORE COULD NEVER WIN. The sentinel was -1, so a candidate the
    // one added term pushed below zero (a measured FRAC or DEAD identity, -150 / -250) failed the
    // `s > best_score` test against it and the funnel answered "no valid vector" while holding a
    // perfectly plausible candidate - measured on PBZ 18:58: 4,800 frames of `pick=0x0`. The
    // sentinel is now the lowest int, so every plausible candidate is scored and the ranking is the
    // ranking. Nothing else about the ordering changes.
    int best_score = INT_MIN;
    const candidate *pin = nullptr;
    int pin_score = INT_MIN;

    // H4 CENSUS-FIRST ORDER: L3 (the whole candidate list) -> L2 (score all
    // candidates, no early block gate) -> L1 (hard identity) -> L0 (the block
    // only confirms or labels the winner). The depth funnel keeps its L0-first
    // order because depth has one trustworthy contract; vectors are a pool.
    for (std::uint32_t i = 0u; i < in.n; ++i)
    {
        const candidate &c = in.cands[i];
        // H4d L1 content: a graded row that is dead (>=95% zero) or carries an
        // implausible per-frame magnitude (|v| > 0.20 ~ 445 px at 2228) is not a
        // scene velocity field. Ungraded rows still pass - absence of evidence
        // is not evidence of a bad field.
        if (c.graded && (c.grade_zero >= 95u || c.grade_mean_milli > 200u)) continue;
        const int s = score_of(c, in);          // L2: content/source score
        if (!plausible(c, in)) continue;        // L1: hard identity
        // [DF-16] STALE IS THE CONSUMER'S REUSE WINDOW, NOT 60 FRAMES. 60 was ~1 s at 55 fps and
        // 2 s at 30; the caller passes fgmap::reuse_window() (2 x (MultiFrameCount+1) presents).
        // 0 keeps the fallback for a caller with no frame generator.
        const unsigned stale = (in.reuse_window != 0u) ? in.reuse_window : 60u;
        if (!c.is_block && c.acq_age > stale) continue;
        if (c.handle == st.pin) { pin = &c; pin_score = s; }
        if (s > best_score) { best = &c; best_score = s; }
    }

    // L0/L1/L2: the block is a candidate, not an automatic winner. If the
    // pinned identity is still plausible and within a small band of the best,
    // keep it (hysteresis); otherwise take the best candidate.
    // A drawn-into role pick is allowed to break the hysteresis: the camera-only
    // block must not pin the funnel for the whole session just because it is the
    // declared handle.
    if (pin != nullptr && pin_score != INT_MIN && best_score != INT_MIN &&
        best_score - pin_score <= 60 &&
        !(best->is_role && !pin->is_role) &&
        !(best->is_bind && !pin->is_bind))
        best = pin, best_score = pin_score;

    if (best != nullptr)
    {
        // L0: a block hit confirms the winner; it does not create a winner.
        r.layer = (best->is_pin && in.producing) ? "HOLD"
                                                  : (best->is_block ? "CONTRACT"
                                                 : (best->is_role ? "ROLE"
                                                                  : (best->is_bind ? "BIND"
                                                                                   : (best->in_census ? "CENSUS" : "IDENTITY"))));
        r.reason = (best->is_pin && in.producing) ? "carried-pin"
                                                   : (best->is_block ? "l0-contract-confirmed"
                                                  : (best->is_role ? "l2-role-full"
                                                                   : (best->is_bind ? "l2-bind-full"
                                                                                    : (best->in_census ? "l2-census-full" : "l1-identity"))));
        r.handle = best->handle;
        r.w = best->w;
        r.h = best->h;
        r.fmt = best->fmt;
        r.score = best_score;
        st.pin_miss = 0u;
        if (!in.producing)
        {
            // [DF-14] H4f, actually implemented. Before the stream has delivered a field, the
            // funnel may RANK a fresh source but must not PIN it: a load can kill that source
            // before any frame reaches the consumer. Clear any pin inherited from a prior arm.
            st.pin = 0ull;
            st.pin_w = st.pin_h = st.pin_fmt = 0u;
            st.pin_frame = 0ull;
        }
        else if (st.pin != best->handle)
        {
            st.pin = best->handle;
            st.pin_w = best->w;
            st.pin_h = best->h;
            st.pin_fmt = best->fmt;
            st.pin_frame = in.frame;
        }
        return r;
    }

    // L3: hold the pinned identity for at most two frames without any valid
    // candidate, then release. There is no ESTIMATE layer: an invented motion
    // field is worse than NONE, and an unreleased dead handle is worse still.
    if (st.pin != 0ull && in.producing)
    {
        if (st.pin_miss < 2u)
        {
            ++st.pin_miss;
            r.layer = "HOLD";
            r.reason = "held-identity";
            r.handle = st.pin;
            r.w = st.pin_w;
            r.h = st.pin_h;
            r.fmt = st.pin_fmt;
            return r;
        }
        st.pin = 0ull;
        st.pin_w = st.pin_h = st.pin_fmt = 0u;
        st.pin_miss = 0u;
    }

    r.layer = "NONE";
    r.reason = "no-valid-vector";
    return r;
}

} // namespace mgpu::mvecfunnel
