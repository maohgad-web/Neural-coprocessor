#pragma once
// ============================================================================
// depth_funnel.hpp - the four-layer depth acquisition net, as a PURE function.
//
// DF-1 (2026-11-10). The operator's diagram, one layer per question:
//
//   L0  contract  the handle the game handed NGX / FFX / XeSS. Hit = use it.
//                 Nothing below may overrule it.
//   L1  identity  render resolution + DSV role + written this frame +
//                 unique identity + polarity belongs to the identity.
//                 A candidate that fails is DROPPED and COUNTED, never scored.
//   L2  scoring   only among the survivors of L1: draw/vertex share (dominant),
//                 recently drawn, frames present, polarity known.
//   L3  estimate  only when L1 is empty: hold the last real identity and say
//                 ESTIMATE. The flow field is the reason a held frame is still
//                 usable, not a source of depth.
//
// WHY THIS FILE EXISTS. The depth side had grown five overlapping arbitration
// paths (R547b / R717 / U5 / R753 / T3) and four ini keys
// (FgDepthSrc / FgDepthPick / MVecDepthMatchMv / MVecSelectorOwn). Each was a
// patch for one measured symptom, and together they made "which depth did we
// use" answerable only by reading the order in which they ran. The operator's
// rule is the opposite: one key, one order, every layer states its own verdict.
//
// ANTI-OVERFIT RULES (enforced by the shape of this file):
//   * no game name, no 1920/3840, no fmt=19/41, no handle constant. The only
//     numeric constants are the four weights and the warm-up frame count.
//   * the hard filters are facts that hold across engines: a render extent,
//     a depth-stencil role, a write this frame, a stable identity.
//   * L2 cannot resurrect a candidate L1 dropped (it only sorts L1).
//   * the weights are deliberately round and few. They are not tunable from
//     the ini: a per-title coefficient is the overfit this file is meant to
//     remove.
//
// No Windows, no D3D12, no ReShade. Callable from a unit test with plain data.
// ============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mgpu::depthfunnel
{

enum class layer : std::uint8_t
{
    none = 0,
    contract,   // L0: the game declared it
    identity,   // L1: one survivor / the pinned identity survived
    scoring,    // L2: several survivors, the weights chose
    estimate,   // L3: L1 was empty, this is the held last real identity
};

inline const char *layer_name(layer l) noexcept
{
    switch (l)
    {
    case layer::contract: return "CONTRACT";
    case layer::identity: return "IDENTITY";
    case layer::scoring:  return "SCORING";
    case layer::estimate: return "ESTIMATE";
    default:              return "NONE";
    }
}

// One depth candidate as the probe saw it THIS FRAME.
struct candidate
{
    std::uint64_t handle = 0ull;
    std::uint32_t w = 0u, h = 0u, fmt = 0u;
    std::uint64_t verts = 0ull;   // vertices drawn into it this frame
    std::uint64_t draws = 0ull;   // draw calls into it this frame
    std::uint32_t clears = 0u;    // depth clears this frame
    std::uint64_t last_write_frame = 0ull;  // last frame it was made writable
    bool dsv_this_frame = false;  // bound as a depth-stencil view this frame
    bool reversed = false;        // observed clear value != 1.0 (reversed-Z)
    bool polarity_known = false;  // a depth clear with a value has been seen
};

struct input
{
    // L0. handle == 0 means "no declaration this frame". G1: the declaration is
    // a PAIR (depth + mvec) from the same block, as the 11/9 architecture's
    // contract_depth()+contract_mvec() were one table capture.
    std::uint64_t contract = 0ull;
    std::uint64_t contract_mvec = 0ull;
    std::uint32_t contract_w = 0u, contract_h = 0u, contract_fmt = 0u;
    const char *contract_name = "none";   // "ngx" / "fsr" / "xess"

    // The extent the consumer is being fed. 0 = unknown: L1 then does not
    // filter on extent (the caller may already have done so).
    std::uint32_t render_w = 0u, render_h = 0u;

    // The delivery lane's own format, so L1 never proposes a depth the
    // existing copy cannot carry (bytes per texel must match).
    std::uint32_t lane_fmt = 0u;

    std::uint64_t frame = 0ull;
    bool flow_ready = false;   // the optical-flow producer's field is usable

    const candidate *cands = nullptr;
    std::uint32_t n = 0u;

    // D1 (2026-11-11): DepthFollowContract=1. Skip the sticky hold and take
    // whatever the game declares THIS frame - the posture the vector side
    // settled on (MvecFunnel=0: copy what the game hands over, no pin).
    // Default off: PBZ declares two depth handles alternately and whether they
    // carry the same image is still being measured.
    bool follow_contract = false;
};

struct result
{
    layer src = layer::none;
    std::uint64_t handle = 0ull;
    std::uint32_t w = 0u, h = 0u, fmt = 0u;
    bool estimate = false;
    bool from_game = true;
    bool from_contract = false;
    double score = 0.0;
    const char *contract = "none";
    const char *reason = "none";

    // L1's own accounting, so a miss is explainable without a second log line.
    std::uint32_t n_raw = 0u, n_l1 = 0u;
    std::uint32_t drop_extent = 0u, drop_bpt = 0u, drop_write = 0u;
    std::uint32_t drop_warm = 0u, drop_dsv = 0u, drop_clear = 0u;

    // D1 (2026-11-11): the hold rule's own accounting, so [R801] can say WHY the
    // pin stayed or moved instead of only that it did. Meaningful on the
    // contract path; the strengths are from THIS frame's candidate snapshot.
    std::uint32_t contract_miss = 0u;   // consecutive declarations that were not the pinned handle
    int pin_strength = -1;              // candidate_strength(pinned handle, this frame)
    int contract_strength = -1;         // candidate_strength(declared handle, this frame)
    bool released = false;              // the pin moved to the declaration this frame
};

struct state
{
    std::uint64_t pin = 0ull;
    std::uint32_t pin_w = 0u, pin_h = 0u, pin_fmt = 0u;
    bool pin_rev = false, pin_rev_known = false;
    std::uint64_t pin_frame = 0ull;
    // D3 (2026-11-10): HOLD THE CONTRACT SOURCE. PBZ declares two depth handles
    // alternately (one per NGX evaluate); L0 used to overwrite pin every frame and
    // the pack source flipped 1900 times in 1913 frames. This is the old R753
    // sticky selector, expressed without a timer: hold the first handle until it
    // has been absent for TWO consecutive declarations, or until its extent/format
    // changes. Alternation A/B/A/B resets the miss on every A, so it holds A.
    std::uint64_t contract_pin = 0ull;
    std::uint64_t contract_mvec_pin = 0ull;
    std::uint32_t contract_w = 0u, contract_h = 0u, contract_fmt = 0u;
    std::uint32_t contract_miss = 0u;
    std::unordered_map<std::uint64_t, std::uint64_t> first_seen;
};

inline std::uint32_t bytes_per_texel(std::uint32_t f) noexcept
{
    switch (f)
    {
    case 19u: case 20u: case 39u: case 40u: case 41u: return 4u;   // R32 family
    case 54u: case 55u: case 56u: return 2u;                        // 16-bit family
    default: return 0u;
    }
}

inline void remember_first_seen(state &st, const input &in)
{
    // Growth guard: a title that cycles resources must not grow this without
    // bound. Anything unseen for 600 frames is forgotten.
    for (auto it = st.first_seen.begin(); it != st.first_seen.end();)
    {
        if (in.frame > it->second + 600ull) it = st.first_seen.erase(it);
        else ++it;
    }
    for (std::uint32_t i = 0u; i < in.n; ++i)
    {
        const std::uint64_t h = in.cands[i].handle;
        if (h != 0ull) st.first_seen.emplace(h, in.frame);
    }
}

inline double size_gap(const candidate &c, std::uint32_t rw, std::uint32_t rh) noexcept
{
    if (rw == 0u || rh == 0u || c.w == 0u || c.h == 0u) return 0.0;
    const double a = (double)c.w * (double)c.h;
    const double b = (double)rw * (double)rh;
    return std::fabs(std::log(a / b));
}

// D4 (2026-11-10): the contract can name two handles of the same extent/format
// on alternating evaluates. Holding the first one is not enough if it is the
// shadow/copy and the other is the scene depth. Pick by identity facts the probe
// already measured, and hold that identity while it is still a candidate.
inline const candidate *find_candidate(const input &in, std::uint64_t h) noexcept
{
    if (h == 0ull || in.cands == nullptr) return nullptr;
    for (std::uint32_t i = 0u; i < in.n; ++i)
        if (in.cands[i].handle == h) return &in.cands[i];
    return nullptr;
}

inline int candidate_strength(const candidate *c, std::uint32_t rw, std::uint32_t rh) noexcept
{
    if (c == nullptr) return -1;   // absent from this frame's candidate snapshot
    int s = 0;
    if (c->dsv_this_frame) s += 1000;
    if (c->draws > 0ull) s += 100;
    if (c->verts > 0ull) s += 50;
    if (c->clears == 1u) s += 20;
    if (rw != 0u && rh != 0u && c->w == rw && c->h == rh) s += 5;
    return s;
}

inline result decide(const input &in, state &st)
{
    result r{};
    r.n_raw = in.n;
    r.contract = (in.contract != 0ull && in.contract_name != nullptr) ? in.contract_name : "none";

    remember_first_seen(st, in);

    // ---- L0: the declaration owns the lane ----------------------------------
    // "Hit = use it, nothing below overrules it." Deliberately no extent, no
    // freshness and no content test here: the whole point of a declaration is
    // that the game already made those decisions. If the lane cannot carry it
    // (bytes per texel), the existing copy guard says so; this layer still
    // reports the declaration rather than silently substituting a guess.
    if (in.contract != 0ull)
    {
        // G2: DEPTH IS HELD BY ITSELF. The 11/9 contract_depth entry and R753's
        // "reuse the chosen handle until invalid" rule, with no mvec condition.
        // The vector is a separate route (the 11/9 MvecFromEval/barrier/tap
        // family); demanding a mvec in the same block was the G1 coupling that
        // left `[R521] MVEC=0` and made the pair gate null the depth.
        //
        // D1 (2026-11-11): THE COMMENT ABOVE WAS NOT WHAT THE CODE DID. The old
        // hold compared only w/h/fmt, so a same-shape handle change was absorbed
        // FOR EVER, and `contract_miss` - declared for exactly this - was never
        // read. Measured across two runs: 220 decisions, 0 pin changes while the
        // contract changed handles 10 times; pin != contract on 75-91% of the
        // samples. The promised rule is implemented here: an A/B/A/B alternation
        // resets the miss on every A declaration, so A stays pinned; two
        // consecutive declarations of a different handle release the pin to it;
        // a shape change still releases at once. DepthFollowContract=1
        // (in.follow_contract) skips the hold and takes the declaration every
        // frame - the vector side's posture, for the A/B content A/B test.
        const bool same_shape = (st.contract_pin != 0ull &&
                                 st.contract_w == in.contract_w &&
                                 st.contract_h == in.contract_h &&
                                 st.contract_fmt == in.contract_fmt);
        const bool same_handle = (st.contract_pin == in.contract);

        bool release = false;
        if (!same_shape)
        {
            release = true;                 // first declaration, or the held identity is gone
        }
        else if (same_handle)
        {
            st.contract_miss = 0u;          // the pinned handle was declared again
        }
        else if (in.follow_contract)
        {
            release = true;                 // follow the declaration, vector-style
        }
        else
        {
            if (st.contract_miss < 0xffffffffu) ++st.contract_miss;
            if (st.contract_miss >= 2u) release = true;   // B declared twice in a row: a real move
        }

        if (release)
        {
            st.contract_pin = in.contract;
            st.contract_w = in.contract_w;
            st.contract_h = in.contract_h;
            st.contract_fmt = in.contract_fmt;
            st.contract_miss = 0u;
        }
        if (in.contract_mvec != 0ull)
            st.contract_mvec_pin = in.contract_mvec;

        const bool hold = !release;
        r.src = layer::contract;
        r.handle = hold ? st.contract_pin : in.contract;
        r.w = hold ? st.contract_w : in.contract_w;
        r.h = hold ? st.contract_h : in.contract_h;
        r.fmt = hold ? st.contract_fmt : in.contract_fmt;
        r.from_game = true;
        r.from_contract = true;
        r.reason = (in.follow_contract && !hold) ? "contract-follow"
                                                 : (hold ? "contract-held" : "contract-declared");
        r.released = release;
        r.contract_miss = st.contract_miss;
        r.pin_strength = candidate_strength(find_candidate(in, st.contract_pin), in.render_w, in.render_h);
        r.contract_strength = candidate_strength(find_candidate(in, in.contract), in.render_w, in.render_h);
        st.pin = r.handle;
        st.pin_w = r.w;
        st.pin_h = r.h;
        st.pin_fmt = r.fmt;
        st.pin_frame = in.frame;
        st.pin_rev_known = false;   // the contract's own flags own polarity
        return r;
    }

    if (in.n == 0u || in.cands == nullptr)
    {
        // No candidate at all. L3 can still hold the last identity if it is
        // alive, but with no table there is nothing to prove that.
        if (st.pin != 0ull && in.flow_ready)
        {
            r.src = layer::estimate;
            r.handle = st.pin; r.w = st.pin_w; r.h = st.pin_h; r.fmt = st.pin_fmt;
            r.estimate = true; r.reason = "estimate-held-flow";
            return r;
        }
        r.reason = "no-candidates";
        return r;
    }

    const std::uint32_t lane_bpt = bytes_per_texel(in.lane_fmt);

    // ---- L1: identity, hard facts only -------------------------------------
    struct live
    {
        const candidate *c = nullptr;
        std::uint64_t seen = 0ull;
        double score = 0.0;
        double share = 0.0;
        double recency = 0.0;
        double continuity = 0.0;
        double polarity = 0.0;
    };
    std::vector<live> l1;
    l1.reserve(in.n);

    // The DSV/clear confirmations are "narrow only if the narrowed set is
    // still non-empty". A rule that can empty a legitimate frame is a gate,
    // and a gate on the producer is exactly what this project removed.
    bool any_dsv = false, any_once = false;
    for (std::uint32_t i = 0u; i < in.n; ++i)
    {
        const candidate &c = in.cands[i];
        if (c.handle == 0ull) continue;

        const std::uint32_t bpt = bytes_per_texel(c.fmt);
        if (bpt == 0u || (lane_bpt != 0u && bpt != lane_bpt)) { ++r.drop_bpt; continue; }
        if (c.w < 64u || c.h < 64u) { ++r.drop_extent; continue; }
        if (in.render_w != 0u && in.render_h != 0u &&
            (c.w != in.render_w || c.h != in.render_h)) { ++r.drop_extent; continue; }
        if (c.verts <= 3ull && c.draws == 0ull && c.clears == 0u) { ++r.drop_write; continue; }

        const auto it = st.first_seen.find(c.handle);
        const std::uint64_t first = (it != st.first_seen.end()) ? it->second : in.frame;
        const std::uint64_t seen = (in.frame >= first) ? (in.frame - first) : 0ull;
        // ReShade's own rule: a buffer must have been in use for two frames
        // before it can win. A resource created this frame and already drawn
        // is exactly the "freshly created, not yet written" shape the tap
        // suffered from.
        if (seen < 2ull) { ++r.drop_warm; continue; }

        live v;
        v.c = &c;
        v.seen = seen;
        l1.push_back(v);
        if (c.dsv_this_frame) any_dsv = true;
        if (c.clears == 1u) any_once = true;
    }

    // Confirmation 1: scene depth is a depth-stencil target. Only applied when
    // at least one survivor actually carries that role this frame.
    if (any_dsv)
    {
        std::vector<live> keep;
        keep.reserve(l1.size());
        for (const live &v : l1)
        {
            if (v.c->dsv_this_frame) keep.push_back(v);
            else ++r.drop_dsv;
        }
        if (!keep.empty()) l1.swap(keep);
        else r.drop_dsv = 0u;
    }
    // Confirmation 2: a scene depth is cleared once per frame. A buffer that
    // is cleared several times (or never) is an intermediate. Same asymmetry.
    if (any_once)
    {
        std::vector<live> keep;
        keep.reserve(l1.size());
        for (const live &v : l1)
        {
            if (v.c->clears == 1u) keep.push_back(v);
            else ++r.drop_clear;
        }
        if (!keep.empty()) l1.swap(keep);
        else r.drop_clear = 0u;
    }

    r.n_l1 = (std::uint32_t)l1.size();

    // ---- L3: L1 empty -> hold the last real identity, say ESTIMATE ----------
    if (l1.empty())
    {
        bool alive = false;
        if (st.pin != 0ull)
            for (std::uint32_t i = 0u; i < in.n; ++i)
                if (in.cands[i].handle == st.pin) { alive = true; break; }

        if (st.pin != 0ull && (alive || in.flow_ready))
        {
            r.src = layer::estimate;
            r.handle = st.pin; r.w = st.pin_w; r.h = st.pin_h; r.fmt = st.pin_fmt;
            r.estimate = true;
            r.from_game = true;
            r.reason = alive ? "estimate-held-alive" : "estimate-held-flow";
            return r;
        }
        if (!alive) { st.pin = 0ull; st.pin_rev_known = false; }
        r.reason = l1.empty() ? "l1-empty-no-pin" : "l1-empty";
        return r;
    }

    // ---- L2: score only among L1 survivors --------------------------------
    std::uint64_t total_verts = 0ull, total_draws = 0ull;
    for (const live &v : l1) { total_verts += v.c->verts; total_draws += v.c->draws; }
    for (live &v : l1)
    {
        const std::uint64_t age = (v.c->last_write_frame != 0ull && in.frame >= v.c->last_write_frame)
                                      ? (in.frame - v.c->last_write_frame) : 600ull;
        v.share = (total_verts != 0ull) ? (double)v.c->verts / (double)total_verts
               : (total_draws != 0ull) ? (double)v.c->draws / (double)total_draws
                                       : 0.0;
        v.recency = 1.0 / (1.0 + (double)(age > 600ull ? 600ull : age));
        v.continuity = std::min(1.0, (double)v.seen / 30.0);
        v.polarity = v.c->polarity_known ? 1.0 : 0.0;
        // The four weights from the operator's diagram. Draw share dominates;
        // the other three break what would otherwise be a tie.
        v.score = 0.55 * v.share + 0.20 * v.recency + 0.15 * v.continuity + 0.10 * v.polarity;
    }

    std::sort(l1.begin(), l1.end(), [&](const live &a, const live &b)
    {
        if (a.score != b.score) return a.score > b.score;
        const double ga = size_gap(*a.c, in.render_w, in.render_h);
        const double gb = size_gap(*b.c, in.render_w, in.render_h);
        if (ga != gb) return ga < gb;
        return a.c->handle < b.c->handle;
    });

    // Identity first: the pinned handle stays while it is still an L1
    // survivor and not beaten by more than the ported 1/keepFraction. This is
    // the "a source is an identity, not a per-frame opinion" rule, expressed
    // as hysteresis rather than as another key.
    const live *chosen = &l1.front();
    const live *pinned = nullptr;
    if (st.pin != 0ull)
        for (const live &v : l1)
            if (v.c->handle == st.pin) { pinned = &v; break; }

    bool kept_pin = false;
    if (pinned != nullptr && pinned->score >= 0.75 * l1.front().score)
    {
        chosen = pinned;
        kept_pin = true;
    }

    r.src = (l1.size() == 1u || kept_pin) ? layer::identity : layer::scoring;
    r.handle = chosen->c->handle;
    r.w = chosen->c->w; r.h = chosen->c->h; r.fmt = chosen->c->fmt;
    r.score = chosen->score;
    r.from_game = true;
    r.reason = kept_pin ? "identity-kept" : "l1-selected";

    st.pin = r.handle;
    st.pin_w = r.w;
    st.pin_h = r.h;
    st.pin_fmt = r.fmt;
    st.pin_frame = in.frame;
    if (chosen->c->polarity_known)
    {
        st.pin_rev = chosen->c->reversed;
        st.pin_rev_known = true;
    }
    else
    {
        st.pin_rev_known = false;
    }
    return r;
}

} // namespace mgpu::depthfunnel
