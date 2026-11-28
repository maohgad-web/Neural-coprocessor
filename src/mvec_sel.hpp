#pragma once
// ============================================================================
// mvec_sel.hpp - [DF-13, 2026-11-21] the VECTOR funnel wired to this tree, as an INSTRUMENT.
//
// WHAT THIS IS. The vector side of the four-layer net (mvec_funnel.hpp, transplanted unchanged
// except for one documented term) fed with the only thing this tree can measure about a
// declared field: WHICH handles the game declares, and WHAT unit each one's content reads in.
//
// WHY IT LOOKS DIFFERENT FROM THE DEPTH SIDE. Depth has one trustworthy declaration, so its
// funnel decides between a declaration and a census. On this title the game declares MOTION
// VECTORS from several identities in rotation: measured 18:34 PBZ, 307 samples over 25 handles,
// 0x19da11bcd0 read |x| 60-150 (pixels, 71 of 83), 0x18dfc380e0 read 0.005-0.2 (fraction-like,
// 53 of 66), 0x18df79cc30 was 46% dead. That is why this instrument exists.
//
// BUT THE CLASS IS CONTENT, NOT IDENTITY. Measured 19:16 PBZ: the SAME handle 0x18b4fa4ce0 was
// PIX (m=29, ~65 px) at 19:17:02 and FRAC (m=15, 0.015) at 19:17:10 - 8 s apart. A field can
// change convention, or the probe can be reading a different source than the one it names; in
// either case the class is evidence about a sample, not a stable property of a handle. It is
// therefore DIAGNOSTIC ONLY and never selects what is delivered.
//
// LAYERS, mapped to what exists here:
//   L0 declaration  every handle the game has declared this session (this table).
//   L1 identity     still being declared recently, sane extent, two-channel format.
//   L2 content      the measured unit class per handle (PIX / FRAC / DEAD) - evidence only.
//   L3 hold         the funnel's own pin (not the texture carry, which already exists).
//
// WHAT IT DOES NOT DO. It copies nothing, changes no source, binds nothing. The lane copies the
// handle the game declared for THIS frame; the funnel's ranking is logged and never delivered.
// `MVecFunnel` absent means ON (read-only - it only adds [R486d]); `MVecFunnel=0` silences it.
// `MVecFunnelPick` is parsed only to say it was IGNORED (DF-14, transport-only rule).
//
// CALLING DISCIPLINE. note_declared() and evaluate() run on the game's thread inside
// stream_mvec_copy(); note_class() runs on the bridge thread at the probe harvest. None of them
// may wait: all three take the same non-blocking g_busy exchange (whoever loses skips one round
// and counts it). This is NOT the stream mutex - note_declared() runs before that try_lock.
// ============================================================================

#include <atomic>
#include <cstdint>
#include <cstdio>

#include "diag.hpp"
#include "mvec_funnel.hpp"

#include "mvec_desc.hpp"   // [C2] the census counters layer 1/2 score with

namespace mgpu::mvecsel
{
namespace
{

// [DF-16] CAPACITY, NOT A TITLE CONSTANT. PBZ declares 7-8 identities in one session; 8 was the
// observed ceiling and a 9th handle would evict one and wipe its class evidence. 16 gives headroom
// for a title with a larger declared set; the per-call scan is still linear and tiny. If a title
// exceeds 16, meas-dropped/decl-skipped make the loss visible rather than silent.
constexpr unsigned MAX_DECLARED = 16u;
// [DF-13b] HOW MANY AGREEING SAMPLES BEFORE A HANDLE'S CLASS CHANGES. Not a tunable threshold on
// the data - an evidence count, the same shape the depth side's hold uses. The probe samples every
// MVecZeroEvery frames, so 3 samples is 2-4 seconds of play at the default cadence: long enough
// that one odd frame cannot flip an identity, short enough that a real change is visible inside a
// scene. [DF-16] The wall-clock span is 3 * MVecZeroEvery / fps, not a universal 3 frames; if the
// probe cadence changes, the time changes with it. The count is the evidence, the time is not.
constexpr unsigned CLASS_HYST = 3u;

struct decl_row
{
    std::uint64_t handle = 0ull;
    unsigned w = 0u, h = 0u, fmt = 0u;
    // [C1] 1 = w/h/fmt came from the probe catalogue (snapshotted at init_resource),
    // 0 = they are the LANE's numbers and the layer-1 extent test is INERT for this row.
    // The sieve cannot filter on a description it does not have; saying so per row is the
    // difference between "the filter passed" and "the filter never ran" (audit V9).
    bool desc_ok = false;
    // [C2] layer 1 / layer 2 inputs from the catalogue. in_census = the probe catalogued this
    // handle as a vector candidate at all; rank/rank_valid = its position by the catalogue's own
    // rank counter (invalid when that counter is blind).
    bool in_census = false;
    unsigned rank = 0u;
    bool rank_valid = false;
    unsigned long long barriers = 0ull;
    unsigned srvs = 0u;
    std::uint64_t last_f = 0ull;      // the frame it was last declared on
    unsigned unit = 0u;               // 0 unknown, 1 PIX, 2 FRAC, 3 DEAD (measured, see header)
    unsigned evidence = 0u;           // consecutive samples that agreed with `unit`
    unsigned zero_pct = 0u;           // last measured zero share
    unsigned mean_milli = 0u;         // last measured |x| in the header's unit (see below)
    // [DF-13b] the candidate class and how many samples have agreed with it, so a class changes on
    // evidence rather than on one sample.
    unsigned pending = 0u;
    unsigned pending_n = 0u;
    bool just_changed = false;        // set when a class was committed; cleared once it is scored
};

decl_row g_rows[MAX_DECLARED];
unsigned g_n = 0u;
mvecfunnel::state g_st{};
std::atomic<bool> g_on{true};
std::atomic<bool> g_said{false};
// [DF-13b] non-blocking mutual exclusion: note_class() runs on the BRIDGE thread (probe harvest)
// and evaluate() on the GAME thread (stream_mvec_copy). Neither may wait for the other - the game
// thread especially. Whoever loses the exchange simply skips this round; the instrument is
// read-only, so a skipped round costs one sample and never a frame.
std::atomic<bool> g_busy{false};
std::uint64_t g_skipped = 0ull;
// [DF-14] declaration rounds that lost the same non-blocking guard, counted separately: "the
// instrument was busy" must be attributable to the side that was skipped.
std::uint64_t g_skipped_decl = 0ull;

// printed verdicts, so [R486d] fires on change and not per frame
std::uint64_t g_last_pick = ~0ull;
unsigned g_last_unit = 99u;
// [C2] the frame of the last declaration, for the gate's line. Nothing decides on it.
std::uint64_t g_last_decl_f = 0ull;
std::uint64_t g_lines = 0ull, g_changes = 0ull;
std::uint64_t g_last_totals_f = ~0ull;   // [DF-14] frame of the last totals line (f==0 must not flood)
// [DF-13b] measurements that could not be attached to a declared identity (table full, evicted, or
// a handle the game never declared on this route). Counted, because a silently dropped measurement
// is how "the table covers everything" gets believed wrongly.
std::uint64_t g_meas_dropped = 0ull;
// [DF-13c] substitutions for the arm that consumes the funnel's answer (MVecFunnelPick=1)
std::uint64_t g_switched = 0ull, g_refused = 0ull;

inline decl_row *find(std::uint64_t h)
{
    for (unsigned i = 0u; i < g_n; ++i)
        if (g_rows[i].handle == h) return &g_rows[i];
    return nullptr;
}

// The header's magnitude unit is SCREEN FRACTION, and its L1 drops a graded row with
// grade_mean_milli > 200 (|v| > 0.2 of the screen). A pixel-unit field measures 60-150, which
// would trip that test - so the pixel reading is converted to the header's unit here, once, and
// the discrimination is carried by unit_class instead. This is the only place the two unit
// systems meet.
inline unsigned to_header_milli(double mean_abs, unsigned render_w)
{
    // [DF-14] NO TITLE-SPECIFIC FALLBACK. If the field's width is not known yet, keep the raw
    // magnitude (the 199 cap below still applies); do NOT divide by a hard-coded 2228.
    const double v = (mean_abs > 1.0 && render_w != 0u) ? (mean_abs / (double)render_w) : mean_abs;
    double milli = v * 1000.0;
    if (milli < 0.0) milli = 0.0;
    // [DF-13d] CAPPED AT 199, AND HERE IS WHY. The header's only use of this number is its
    // "implausibly large" test (grade_mean_milli > 200 drops the row). In the unit it was written
    // for, 0.2 of the screen per frame was implausible; converted to THIS title's unit it is 445 px
    // at 2228 wide, which a fast camera turn legitimately exceeds - measured 19:09 PBZ: a pixel-unit
    // identity read m=281 during a turn and the header would have dropped it exactly when the field
    // was doing the most work. So the value is capped and the real judgement is carried by
    // unit_class. The cap is a unit bridge, not a threshold on the data.
    if (milli > 199.0) milli = 199.0;
    return (unsigned)milli;
}

}   // namespace

inline std::atomic<int> g_mode{1};

inline void init(int mode)
{
    g_mode.store(mode, std::memory_order_relaxed);
    const bool on = (mode >= 1);
    // [DF-14] ONE ARM, ONE TABLE. These are statics; a re-arm (resolution change, a second
    // stream) must not inherit the previous arm's pins, classes or counters.
    g_n = 0u;
    for (unsigned i = 0u; i < MAX_DECLARED; ++i) g_rows[i] = decl_row{};
    g_st = mvecfunnel::state{};
    g_last_pick = ~0ull;
    g_last_unit = 99u;
    g_last_totals_f = ~0ull;
    g_lines = 0ull;
    g_changes = 0ull;
    g_meas_dropped = 0ull;
    g_switched = 0ull;
    g_refused = 0ull;
    g_skipped = 0ull;
    g_skipped_decl = 0ull;
    g_on.store(on, std::memory_order_relaxed);
    if (on && !g_said.exchange(true))
    {
        if (mode >= 2)
            mgpu::diag::info("[MGPU][R486d] VECTOR FUNNEL armed MODE 2 (read-only + VALIDITY GATE): every "
                             "declared handle is tracked with the unit its content measures in and with its "
                             "catalogue rank. A field measured STILL/DEAD (>=95% zero), or a declared handle "
                             "the catalogue does not hold, is NOT copied this frame - the slot stays invalid "
                             "and the consumer is handed NONE, exactly as the depth lane already does. The "
                             "handle itself is never substituted. MVecFunnel=1 removes the gate, =0 the funnel.");
        else
            mgpu::diag::info("[MGPU][R486d] VECTOR FUNNEL armed MODE 1 (read-only): every handle the game "
                             "declares is tracked with the unit its content measures in and with its catalogue "
                             "rank, and the four-layer net ranks them. Nothing is copied differently by this: "
                             "the lane still copies what it copies today. MVecFunnel=2 adds the validity gate, "
                             "=0 silences the funnel.");
    }
}

inline bool on() { return g_on.load(std::memory_order_relaxed); }
inline int mode() { return g_mode.load(std::memory_order_relaxed); }

// [DF-13c] The format of an identity, by handle. No delivery path substitutes any more (DF-14);
// kept because the validator's next slice needs the same lookup when it refuses a declaration.
inline unsigned pick_fmt(std::uint64_t h)
{
    for (unsigned i = 0u; i < g_n; ++i)
        if (g_rows[i].handle == h) return g_rows[i].fmt;
    return 0u;
}

// [DF-13c] HISTORICAL substitution counters. The substitution path was removed on 2026-11-21
// (DF-14): both must stay 0. They remain in the totals line because the log schema only grows.
inline void note_switch()  { ++g_switched; }
inline void note_refused() { ++g_refused; }

// Called with the handle the game just declared for this frame.
inline void note_declared(std::uint64_t h, unsigned w, unsigned hh, unsigned fmt, std::uint64_t f,
                          bool desc_ok)
{
    if (!on() || h == 0ull) return;
    // [DF-14] THE MISSING GUARD. This runs on the GAME thread; note_class() runs on the BRIDGE
    // thread under the same g_busy. Without it, find()/the eviction below and note_class()'s
    // field writes can overlap. The header used to claim the stream mutex serialised them, but
    // this call sits BEFORE the try_lock in stream_mvec_copy(). Non-blocking: whoever loses
    // skips one round and counts it.
    if (g_busy.exchange(true, std::memory_order_acq_rel)) { ++g_skipped_decl; return; }
    struct guard_t { ~guard_t() { g_busy.store(false, std::memory_order_release); } } guard;
    (void)guard;
    decl_row *r = find(h);
    if (r == nullptr)
    {
        if (g_n >= MAX_DECLARED)
        {
            // forget the one seen longest ago; a declared set larger than this is not a rotation
            unsigned oldest = 0u;
            for (unsigned i = 1u; i < g_n; ++i)
                if (g_rows[i].last_f < g_rows[oldest].last_f) oldest = i;
            g_rows[oldest] = decl_row{};
            r = &g_rows[oldest];
        }
        else
        {
            r = &g_rows[g_n++];
        }
        r->handle = h; r->w = w; r->h = hh; r->fmt = fmt; r->desc_ok = desc_ok;
    }
    else if (r->w != w || r->h != hh || r->fmt != fmt)
    {
        // [DF-13] A GAME REUSES ADDRESSES. The same handle with a different description is a
        // DIFFERENT RESOURCE, and carrying the old unit class onto it is how "same handle, two
        // units" got inferred wrongly earlier today from a grouped table. Reset the evidence - the
        // measurement has to be made again for the new resource.
        r->w = w; r->h = hh; r->fmt = fmt; r->desc_ok = desc_ok;
        r->unit = 0u; r->evidence = 0u; r->zero_pct = 0u; r->mean_milli = 0u;
    }
    // [C2] the catalogue counters, fetched with a try-lock: the game's thread never waits for a gauge.
    {
        mgpu::probe::mvec_stats_t st{};
        if (mgpu::probe::mvec_stats(h, st))
        {
            r->in_census = true; r->rank = st.rank; r->rank_valid = st.rank_valid;
            r->barriers = st.barriers; r->srvs = st.srvs;
        }
        else r->in_census = false;
        g_last_decl_f = f;
    }
    r->last_f = f;
}

// Called from the content probe with what it just measured for this handle.
inline void note_class(std::uint64_t h, double zero_pct, double mean_abs, unsigned render_w, bool at_rest, bool carried)
{
    if (!on() || h == 0ull) return;
    if (g_busy.exchange(true, std::memory_order_acq_rel)) { ++g_skipped; return; }   // never wait
    struct guard_t { ~guard_t() { g_busy.store(false, std::memory_order_release); } } guard;
    (void)guard;

    decl_row *r = find(h);
    if (r == nullptr)
    {
        // [DF-13b] COUNTED, not silent: a measurement that cannot be attached means the declared
        // table is not covering what the lane actually carries, and that is a fact about the table.
        ++g_meas_dropped;
        return;
    }

    unsigned unit = 0u;
    if (zero_pct >= 95.0) unit = 3u;                       // dead: measured, not assumed
    else if (mean_abs >= 5.0) unit = 1u;                   // pixels per frame: a real velocity field
    else if (mean_abs > 0.0 && mean_abs < 0.5) unit = 2u;  // a screen-fraction field: no motion for the model
    // anything between 0.5 and 5 is left UNKNOWN on purpose - two samples straddling the boundary
    // must not flip an identity back and forth.

    r->zero_pct = (unsigned)(zero_pct < 0.0 ? 0.0 : (zero_pct > 100.0 ? 100.0 : zero_pct));
    r->mean_milli = to_header_milli(mean_abs, render_w);

    // [DF-16] A STATIONARY PIXEL FIELD READS AS A FRACTION FIELD. Mean magnitude alone cannot tell
    // "0.02 px because the camera is still" from "0.02 screen-fraction because the field is in UV
    // units"; moving the class on that labels every pause FRAC and then PIX again on the next move.
    // The caller passes at_rest (two samples within 1% or below the 0.05 px measurement floor);
    // keep the class and update only the measured numbers. DEAD (zero>=95) still commits: a zero
    // field is dead whether the camera moves or not.
    if (at_rest && unit == 2u)
    {
        r->just_changed = false;
        return;
    }

    // [DF-13b] CLASS_HYST samples must agree before the class moves. `evidence` counts agreement
    // with the class in force; `pending`/`pending_n` count agreement with a challenger. One odd
    // frame therefore cannot make a usable identity look dead (or the reverse).
    if (unit == r->unit)
    {
        if (r->evidence < 0xFFFFu) ++r->evidence;
        r->pending = r->unit; r->pending_n = 0u;
        return;
    }
    // [DF-13c] BOOTSTRAP. A handle that has never been classified takes the FIRST measurement as a
    // PROVISIONAL class - otherwise a declared set that rotates faster than CLASS_HYST samples
    // would sit at UNKNOWN for the whole session, which is exactly what the 18:58 run showed (every
    // row UNKNOWN with n=0 while 4,800 frames went by). The hysteresis still governs CHANGES: once a
    // class is in force, it takes CLASS_HYST agreeing samples to move it.
    if (r->unit == 0u && r->evidence == 0u)
    {
        r->unit = unit;
        r->pending = unit; r->pending_n = 0u;
        r->just_changed = true;
        char l[300];
        std::snprintf(l, sizeof l,
                      "[MGPU][R486d] MV IDENTITY CLASS FIRST: 0x%llx = %s (provisional, sample=%s, zero=%u%% "
                      "|x|milli=%u). Changes to it need %u agreeing samples.",
                      (unsigned long long)h,
                      (unit == 1u) ? "PIX (pixel-unit, reprojectable)" :
                      (unit == 2u) ? "FRAC (fraction-unit, no motion for the model)" :
                      (unit == 3u) ? "DEAD (>=95% zero)" : "UNKNOWN",
                      carried ? "carried" : "fresh",
                      r->zero_pct, r->mean_milli, CLASS_HYST);
        mgpu::diag::info(l);
        return;
    }
    if (unit == r->pending) { if (r->pending_n < 0xFFFFu) ++r->pending_n; }
    else { r->pending = unit; r->pending_n = 1u; }
    if (r->pending_n >= CLASS_HYST)
    {
        r->unit = unit;
        r->evidence = 0u;
        r->pending_n = 0u;
        r->just_changed = true;
        char l[300];
        std::snprintf(l, sizeof l,
                      "[MGPU][R486d] MV IDENTITY CLASS CHANGED: 0x%llx -> %s after %u agreeing samples "
                      "(sample=%s, zero=%u%% |x|milli=%u). Evidence, not one frame.",
                      (unsigned long long)h,
                      (unit == 1u) ? "PIX (pixel-unit, reprojectable)" :
                      (unit == 2u) ? "FRAC (fraction-unit, no motion for the model)" :
                      (unit == 3u) ? "DEAD (>=95% zero)" : "UNKNOWN",
                      CLASS_HYST, carried ? "carried" : "fresh", r->zero_pct, r->mean_milli);
        mgpu::diag::info(l);
    }
}

// Called once per declaration. Returns the RANKED identity for the log; the caller never delivers
// it (DF-14: the lane copies the handle the game declared). `declared` is this call's handle, so
// CONTRACT means "the game declared it", not "we picked it last time".
inline std::uint64_t evaluate(std::uint64_t f, std::uint64_t declared, unsigned render_w,
                              unsigned render_h, bool producing, unsigned reuse_window,
                              float scale_x = 1.0f, float scale_y = 1.0f)
{
    if (!on() || g_n == 0u) return 0ull;
    if (g_busy.exchange(true, std::memory_order_acq_rel)) { ++g_skipped; return g_last_pick; }
    struct guard_t { ~guard_t() { g_busy.store(false, std::memory_order_release); } } guard;
    (void)guard;

    mvecfunnel::candidate cands[MAX_DECLARED];
    unsigned n = 0u;
    for (unsigned i = 0u; i < g_n; ++i)
    {
        const decl_row &r = g_rows[i];
        if (r.handle == 0ull) continue;
        mvecfunnel::candidate &c = cands[n];
        c.handle = r.handle;
        c.w = r.w; c.h = r.h; c.fmt = r.fmt;
        c.acq_age = (unsigned)((f >= r.last_f) ? (f - r.last_f) : 0ull);
        c.barriers = 0ull;
        c.in_census = false;
        // [DF-14] THE HANDLE THIS CALL DECLARED, not last call's pick. The old test let the
        // previous winner award itself +5 and made "CONTRACT" mean "what we picked last time".
        c.is_block = (r.handle == declared);
        c.is_role = false;
        c.is_bind = false;
        c.is_pin = (r.handle == g_st.pin);
        // the census table does not exist on this route; every declared identity is eligible to win
        c.eligible = (r.unit == 1u);
        // [DF-16] NO CENSUS RANK ON THIS ROUTE. The old `rank = i` fed the table's insertion order
        // into score_of's 500 - rank*50 term, so the first-declared PIX row collected up to 350
        // points of free advantage over a later, identical one. rank_valid=false makes every
        // eligible row worth the same 500; the reference census can fill a real rank later.
        c.rank = 0u;
        c.rank_valid = false;
        c.graded = (r.unit != 0u);
        c.grade_zero = r.zero_pct;
        c.grade_mean_milli = r.mean_milli;
        // [DF-13b] grade_changed now means "this identity's class moved recently", not "it has been
        // sampled at all" - the old reading handed +20 to every handle as soon as it was measured.
        c.grade_changed = r.just_changed;
        c.unit_class = r.unit;
        ++n;
    }

    mvecfunnel::input in{};
    in.frame = f;
    in.render_w = render_w;
    in.render_h = render_h;
    in.lane_w = render_w;
    in.lane_h = render_h;
    // [DF-13c] `producing` is the funnel's own anchor ("the stream has delivered at least one
    // field"), and it was hard-coded true - so the pin could latch on a session's first frames,
    // before anything had been consumed. Handed in by the caller now.
    in.producing = producing;
    // [DF-16] The stale-row threshold is the consumer's own reuse window (2 x (MultiFrameCount+1)
    // presents), not a hard-coded 60 frames that means ~1 s at 55 fps and 2 s at 30 fps.
    in.reuse_window = reuse_window;
    // [DF-17 2026-11-25] the scale the consumer will be told to apply, so the unit term is relative
    // to it. 1.0/1.0 (the default) is the DLSS-contract case and scores byte-identically to before.
    in.scale_x = scale_x;
    in.scale_y = scale_y;
    in.cands = cands;
    in.n = n;

    const mvecfunnel::result r = mvecfunnel::decide(in, g_st);

    // [DF-13b] THE PICK'S OWN CLASS, not row 0's. The old test read g_rows[0].unit, so a change in
    // table order printed a MV PICK that had not happened - a false event in the one line meant to
    // report real ones.
    unsigned pick_unit = 0u;
    for (unsigned i = 0u; i < g_n; ++i)
        if (g_rows[i].handle == r.handle) { pick_unit = g_rows[i].unit; break; }

    const bool changed = (r.handle != g_last_pick) || (pick_unit != g_last_unit);
    if (changed)
    {
        // [DF-14] COUNTING AND PRINTING ARE SEPARATE. The old code incremented g_changes only
        // inside the 12-line print cap, so "changes=12" was the cap, not the number of changes,
        // and g_last_pick stopped moving after 12 lines (every later frame compared against an
        // old pick). Count every change; print the first 12.
        ++g_changes;
        if (g_lines < 12ull)
        {
            ++g_lines;
            char l[620];
            std::snprintf(l, sizeof l,
                          "[MGPU][R486d] MV PICK f=%llu | layer=%s | reason=%s | pick=0x%llx class=%s | "
                          "candidates=%u | declared=0x%llx | scale=%.0f,%.0f -> %s | %s",
                          (unsigned long long)f, r.layer, r.reason, (unsigned long long)r.handle,
                          (pick_unit == 1u) ? "PIX" : (pick_unit == 2u) ? "FRAC" : (pick_unit == 3u) ? "DEAD" : "UNKNOWN",
                          n, (unsigned long long)declared,
                          scale_x, scale_y,
                          mvecfunnel::uv_scaled(in) ? "UV x extent = pixels (FRAC is usable here)"
                                                    : "unit-space, scale 1 (FRAC is no motion here)",
                          (r.handle == 0ull) ? "RANKED NONE for this call; the lane still copies the DECLARED handle"
                                             : "RANKED, NOT DELIVERED: the lane copies the DECLARED handle");
            mgpu::diag::info(l);
        }
        g_last_pick = r.handle;
        g_last_unit = pick_unit;
    }

    // the "just changed" flag is spent by the decision that saw it
    for (unsigned i = 0u; i < g_n; ++i) g_rows[i].just_changed = false;

    // [DF-14b] A DELTA, NOT A MODULO. `f` is the produced-frame counter, and a declaration does
    // not land on every frame; `f % 600 == 0` almost never fires (measured 19:45: zero totals
    // lines in a 1,600-line run). Print the first time f >= 600 and then every 600 produced
    // frames, whatever frame the declaration lands on.
    if (f != 0ull && (g_last_totals_f == ~0ull || f >= g_last_totals_f + 600ull) && g_n > 0u)
    {
        g_last_totals_f = f;
        // [DF-16] 16 rows x ~55 chars needs more than the old 800; the loop below still stops
        // cleanly at the buffer edge and `handles` tells the reader when it was truncated.
        char l[1400];
        int used = 0;
        used += std::snprintf(l + used, sizeof l - used,
                              "[MGPU][R486d] DECLARED VECTORS f=%llu: %u handle(s) |",
                              (unsigned long long)f, g_n);
        for (unsigned i = 0u; i < g_n && used < (int)sizeof l - 110; ++i)
        {
            const char *u = (g_rows[i].unit == 1u) ? "PIX"
                          : (g_rows[i].unit == 2u) ? "FRAC"
                          : (g_rows[i].unit == 3u) ? "DEAD" : "UNKNOWN";
            // [C1] `desc=` is appended at the END of this row's segment: the schema only grows,
            // and a reader of the old format still parses everything before it.
            used += std::snprintf(l + used, sizeof l - used,
                                  " 0x%llx=%s(z=%u%%,m=%u,n=%u,desc=%s,cen=%u,rank=%s)",
                                  (unsigned long long)g_rows[i].handle, u,
                                  g_rows[i].zero_pct, g_rows[i].mean_milli, g_rows[i].evidence,
                                  g_rows[i].desc_ok ? "snap" : "lane",
                                  g_rows[i].in_census ? 1u : 0u,
                                  g_rows[i].in_census ? (g_rows[i].rank_valid ? "N" : "blind") : "-");
        }
        // [DF-13b] the two counters that make this table auditable: how many measurements could NOT
        // be attached (table too small / handle never declared) and how many rounds lost the
        // non-blocking guard. A table that looks complete while dropping measurements is the same
        // trap as a gauge that reads the wrong object.
        // [DF-14] full-lines is the print cap; changes is the real count. decl-skipped is the
        // declaration side of the same guard, kept separate from the harvest side.
        std::snprintf(l + used, sizeof l - used,
                      " | changes=%llu full-lines=%llu meas-dropped=%llu rounds-skipped=%llu "
                      "decl-skipped=%llu switched=%llu refused=%llu",
                      (unsigned long long)g_changes, (unsigned long long)g_lines,
                      (unsigned long long)g_meas_dropped, (unsigned long long)g_skipped,
                      (unsigned long long)g_skipped_decl, (unsigned long long)g_switched,
                      (unsigned long long)g_refused);
        mgpu::diag::info(l);
    }
    return r.handle;
}


// ---- [C2b 2026-11-23] THE VALIDITY GATE (MVecFunnel >= 2) ----
//
// WHAT IT IS NOT. It never substitutes a handle, never rescales a value and never drops a frame the
// game declared as MOVING. It answers one question about the DECLARED field: does what we are about
// to hand the consumer look like a motion field at all?
//
// WHY IT EXISTS. Measured 2026-11-23 (PBZ): the same declared handle read zero=73% with 72.9% of
// its texels identical to one value - a CLEARED buffer (a load/cut frame), transported as if it were
// motion. The depth lane has refused that class since R61 ("an honest absence beats a false flat
// plane", [R63] skipped=). This is the same rule for the vector lane.
//
// TWO CONDITIONS, both conservative:
//   * unit == DEAD  - the content probe measured >= 95% zero for this handle (sticky, CLASS_HYST);
//   * desc_ok && !in_census - the game declared a handle the probe never catalogued as a vector
//     candidate. A handle we cannot describe is not one we can vouch for.
// Unknown content (no sample yet) does NOT gate: absence of measurement is not evidence against.
std::uint64_t g_gated = 0ull, g_gated_said = 0ull;

inline bool refusal(std::uint64_t h)
{
    if (!on() || mode() < 2) return false;
    if (h == 0ull) return false;
    if (g_busy.exchange(true, std::memory_order_acq_rel)) return false;   // never wait, never guess
    struct guard_t { ~guard_t() { g_busy.store(false, std::memory_order_release); } } guard;
    (void)guard;
    const decl_row *r = find(h);
    if (r == nullptr) return false;                 // never declared on this route: not our call
    if (r->unit == 3u) return true;                 // measured STILL/DEAD
    if (r->desc_ok && !r->in_census) return true;   // declared but not a catalogued candidate
    return false;
}

inline void note_gate_skip(std::uint64_t h)
{
    ++g_gated;
    if (g_gated_said == 0ull || g_gated >= g_gated_said + 300ull)
    {
        g_gated_said = g_gated;
        char l[300];
        std::snprintf(l, sizeof l,
                      "[MGPU][R486d] VALIDITY GATE f=%llu: the declared field 0x%llx was NOT copied this frame "
                      "(the consumer gets NONE, the handle is unchanged). skipped so far=%llu. MVecFunnel=1 removes the gate.",
                      (unsigned long long)g_last_decl_f, (unsigned long long)h, (unsigned long long)g_gated);
        mgpu::diag::info(l);
    }
}

}   // namespace mgpu::mvecsel
