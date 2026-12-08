#pragma once

// MGPU Bridge - R422 a pass's own tuning values
// (discovery, off by default: ToneStrength2, StructureStrength2, SkinStrength2, Style2, AutoMask2 and
// the same with 1, 3, 4. No such line = this module does not exist: nothing is read from the model's
// parameter block, nothing is written to it, no log line; any() is false and every call site is one
// relaxed load.)
//
// WHAT THIS IS FOR
//
// To give one pass its own tone / structure / skin / style / automatic mask while the other passes
// keep theirs: "pass 1 as it is, pass 2 with no skin structure" is one line (SkinStrength2=0.0). It
// is also what the strobe calibrator steps when its lever is one of these values, and what hands the
// other passes their automatic mask back while pass 2 runs under the model's mask (pass_mask.cpp).
//
// THE RULE (pick() below; tests/strobe_score_test.cpp runs it on a host)
//
// The model's parameter block is ONE, shared by every pass, and a key written for one pass stays for
// the next: there is no way to un-write it. So a value that SOME pass has of its own is written for
// EVERY pass, before CreateFeature of the pass and before every evaluate of it:
//   - the pass has its own                  -> its own;
//   - else the group is on (Tuning=1)       -> the group's value (what the pass got before this key);
//   - else the block's own value, as read at arm BEFORE anything wrote it;
//   - else (that value could not be read)   -> the group's value from the file, and one line says so.
// A value no pass has of its own is never written by this module. A value once written keeps being
// written until the next arm (a fresh block), also when the pass that had it gives it up.
// Written twice (CreateFeature and every evaluate) because a pass and its feature can be rebuilt in
// the middle of a game (the network and the Residual / Native buttons do it): whether the model
// reads a value when the feature is built or at the evaluate never has to be known.
// A pass's own StructureStrength is its own: StructureCap (R406) holds the group's value only.
//
// THE CONTRACT
//   - Holds no gpu1_context type. gpu1_context hands it the block, the pass index and the group's
//     values as they are at that moment (the panel moves them live).
//   - Bridge thread only: the arm, the three CreateFeature sites, every evaluate, the calibrator's step.
//     (R437: the panel's two calls at the end of this file are the exception - atomics, any thread.)
//   - Written right after the group's own Sets and before the Set.<key> lines, so a Set.DLSSNR.<key>
//     line in mgpu.ini still wins.
//   - OFF COSTS: one file read at arm, then one relaxed load per call site.

struct NVSDK_NGX_Parameter;

namespace mgpu::passvalues
{
// The five values, as bits. The same numbers the [R422] line prints.
enum : unsigned { TONE = 1u, STRUCTURE = 2u, SKIN = 4u, STYLE = 8u, AUTOMASK = 16u };
const unsigned MAX_PASSES = 4u;

// One pass's own values. `have` says which of the five it has; the others are not looked at.
struct own
{
    unsigned have = 0u;
    float tone = 1.0f, structure = 1.0f, skin = 1.0f, style = 0.0f;
    bool automask = true;
};

// The group's values as the stream holds them now: Tuning and its five keys, the structure after StructureCap.
struct group
{
    bool on = false;
    float tone = 1.0f, structure = 1.0f, skin = 1.0f, style = 0.0f;
    bool automask = true;
};

// THE RULE, as plain arithmetic. `keys`: the values that are written at all. `base`: the block's own
// values read at arm (base.have = those that could be read). Returns what the pass is handed, with
// .have = keys; a value outside `keys` is not written and its field means nothing.
inline own pick(const own &mine, unsigned keys, const group &g, const own &base)
{
    own o;
    o.have = keys;
    const unsigned from_group = g.on ? ~0u : ~base.have;   // the group's value: the group is on, or the block's own is unknown
    o.tone      = (mine.have & TONE)      ? mine.tone      : ((from_group & TONE)      ? g.tone      : base.tone);
    o.structure = (mine.have & STRUCTURE) ? mine.structure : ((from_group & STRUCTURE) ? g.structure : base.structure);
    o.skin      = (mine.have & SKIN)      ? mine.skin      : ((from_group & SKIN)      ? g.skin      : base.skin);
    o.style     = (mine.have & STYLE)     ? mine.style     : ((from_group & STYLE)     ? g.style     : base.style);
    o.automask  = (mine.have & AUTOMASK)  ? mine.automask  : ((from_group & AUTOMASK)  ? g.automask  : base.automask);
    return o;
}

// The same values: the same `have`, and every value they have is equal.
inline bool same(const own &a, const own &b)
{
    if (a.have != b.have) return false;
    if ((a.have & TONE) && a.tone != b.tone) return false;
    if ((a.have & STRUCTURE) && a.structure != b.structure) return false;
    if ((a.have & SKIN) && a.skin != b.skin) return false;
    if ((a.have & STYLE) && a.style != b.style) return false;
    if ((a.have & AUTOMASK) && a.automask != b.automask) return false;
    return true;
}

// At arm, before the first CreateFeature, once the modules that add values have armed. Reads the keys
// itself. `built`: the pass features this arm builds. `more`: values that will be written although no
// line names them (the calibrator's lever, the automatic mask under the model's mask). Reads what the
// block holds for the values about to be written BEFORE anything writes them and says, in one or two
// [R422] lines, what every pass will be handed. With nothing to write: no Get, no line.
void arm(NVSDK_NGX_Parameter *p, unsigned built, unsigned more, const group &g);

// Some value is written. One relaxed load.
bool any();

// Before CreateFeature of pass `pi` and before every evaluate of it: the rule above, for every value in use.
void write(NVSDK_NGX_Parameter *p, unsigned pi, const group &g);

// A pass's own values now, and their live setter (the strobe calibrator's step). The caller rebuilds the
// pass after a change. A value a pass gives up keeps being written, with what the rule then says.
own get(unsigned pi);
void set(unsigned pi, const own &v);

void release();

// R437 (0.6.1), the panel's door: pass `pi`'s own skin strength, without a line in mgpu.ini.
//   ui_skin_ask    any thread; atomics only. own_value false: the pass gives its own up. Kept for the session:
//                  it outranks SkinStrength<N> at every arm. Not written to mgpu.ini.
//   ui_skin_shown  any thread. true: the pass has its own (asked, or from the file); *v its value (1.0 if none yet).
//   ui_take        bridge thread, before the write at every evaluate: one relaxed load unless the panel asked.
void ui_skin_ask(unsigned pi, bool own_value, float v);
bool ui_skin_shown(unsigned pi, float *v);
void ui_take(NVSDK_NGX_Parameter *p, bool group_on);
}
