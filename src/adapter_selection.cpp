// MGPU Bridge - pure adapter-choice policy (T2)
#include "adapter_selection.hpp"

#include <vector>

namespace mgpu::adapter
{
namespace
{
    bool luid_eq(const LUID &a, const LUID &b)
    {
        return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
    }

    // ASCII case-insensitive substring, for the name pin. The description is
    // ASCII in practice ("NVIDIA GeForce RTX 5070 Ti 0"); a non-ASCII byte
    // simply never matches an ASCII needle, which is the safe direction.
    bool contains_ci(const char *hay, const char *needle)
    {
        if (hay == nullptr || needle == nullptr || needle[0] == '\0')
            return false;
        for (std::size_t i = 0; hay[i] != '\0'; ++i)
        {
            std::size_t j = 0;
            for (; needle[j] != '\0' && hay[i + j] != '\0'; ++j)
            {
                char a = hay[i + j], b = needle[j];
                if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
                if (a != b) break;
            }
            if (needle[j] == '\0')
                return true;
        }
        return false;
    }

    bool pin_matches(const choice_input &e, const pin_spec &p)
    {
        if (p.has_luid && !luid_eq(e.luid, p.luid))
            return false;
        if (p.has_subsys && e.subsys != p.subsys)
            return false;
        if (p.name_contains != nullptr && !contains_ci(e.desc, p.name_contains))
            return false;
        return true;
    }
}

choice_result choose_adapter(const choice_input *entries, std::size_t count,
                             LUID game_luid, const pin_spec *pin)
{
    choice_result out;
    if (entries == nullptr && count != 0)
        return out;

    std::vector<std::size_t> hardware;
    std::vector<std::size_t> candidates;
    for (std::size_t i = 0; i < count; ++i)
    {
        const bool game_match = luid_eq(entries[i].luid, game_luid);
        out.game_luid_found = out.game_luid_found || game_match;
        if (entries[i].software)
            continue;

        // `hardware` stays a count of PHYSICAL adapters, including ones that
        // cannot run the neural stage. It is only consulted by the rule 4
        // gate below, whose question is "how many real GPUs are in this
        // machine" - and an iGPU is a real GPU. Narrowing it here would
        // change that gate's meaning for a reason unrelated to it.
        hardware.push_back(i);

        // R131. What DOES narrow is candidacy. An adapter that cannot run
        // the neural stage is not a thing to select, so it must not reach
        // the tiebreak and must not be able to make it ambiguous. This is
        // strictly narrowing: it can only remove an adapter that would have
        // failed after selection, so no selection that succeeds today
        // changes.
        if (!entries[i].neural_capable)
            continue;

        if (!game_match)
            candidates.push_back(i);
    }

    // This gate must precede all candidate/tiebreak logic. Otherwise a
    // missing game LUID turns every hardware adapter into a false candidate.
    if (!out.game_luid_found || candidates.empty())
        return out;

    out.candidates = candidates.size();
    out.pin_present = (pin != nullptr && pin->present);

    // R301. Count the two candidate facts BEFORE any layer decides, so that a
    // decision taken by the pin (which is evaluated first) still carries an
    // honest [T2p] evidence line. Counting them inside their own layers left
    // the pin path reporting "with_pci_address=0" when one was physical - a
    // field of zeros reads as "no card has a PCI address", which is the
    // opposite of what was measured.
    std::size_t physical_pick = static_cast<std::size_t>(-1);
    std::size_t physical_count = 0;
    std::size_t owner_pick = static_cast<std::size_t>(-1);
    std::size_t owner_count = 0;
    for (const std::size_t i : candidates)
    {
        if (entries[i].physical)
        {
            physical_pick = i;
            ++physical_count;
        }
        if (entries[i].physical && entries[i].display_owner)
        {
            owner_pick = i;
            ++owner_count;
        }
    }
    out.physical_candidates = physical_count;
    out.display_owner_candidates = owner_count;

    // ---- R301 layer 0: THE EXPLICIT PIN, BEFORE EVERYTHING ELSE ----
    //
    // A pin is a statement about THIS machine by the person who owns it.
    // It is evaluated first, over candidates only (the game's card is never
    // a candidate and can never be pinned into service), and it never falls
    // back: a pin that matches no candidate, or more than one, leaves the
    // result invalid and the caller refuses. Silently continuing past a pin
    // that missed would make the key a suggestion rather than an instruction,
    // and the user would be back to guessing which card was bound.
    if (out.pin_present)
    {
        std::size_t pick = static_cast<std::size_t>(-1);
        std::size_t matches = 0;
        for (const std::size_t i : candidates)
            if (pin_matches(entries[i], *pin))
            {
                pick = i;
                ++matches;
            }
        out.pin_matches = matches;
        if (matches == 1)
        {
            out.valid = true;
            out.selected_index = pick;
            out.by = choice_result::decision::pin;
        }
        return out;
    }

    if (candidates.size() == 1)
    {
        out.valid = true;
        out.selected_index = candidates[0];
        out.by = choice_result::decision::single;
        return out;
    }

    // ---- R301 layer 1: THE PHYSICAL BUS ----
    //
    // Everything the selection has ever keyed on - description, vendor,
    // device id, SubSysId, Revision, VRAM, driver version - is copied
    // verbatim by the display-only clone drivers (measured 2026-12-02 on the
    // author's own rig: a "GameViewer Virtual Display Adapter" reported the
    // same 0x10DE/0x2C05/0x20007377/0xA1/15995 MB and the same description
    // as the real card, and D3D12CreateDevice SUCCEEDED on it). The one
    // fact it cannot copy is that Windows placed it on the ROOT\DISPLAY bus:
    // its kernel adapter address is the all-ones sentinel, where a real GPU
    // reports the PCI bus it is soldered into.
    //
    // "Exactly one" is what makes this safe: with two physical candidates
    // (or none) this layer declines and the ones below decide, so a machine
    // whose real cards are two of a kind cannot be made worse here.
    if (physical_count == 1)
    {
        out.valid = true;
        out.selected_index = physical_pick;
        out.by = choice_result::decision::physical;
        return out;
    }

    // ---- R301 layer 2: THE DISPLAY OWNER ----
    //
    // Among PHYSICAL candidates only: the one that drives an active display
    // is the card the monitor is plugged into, and this product's first
    // topology puts the monitor there (the neural card drives the screen).
    // The physical restriction is what keeps a cloned display adapter - which
    // can own the only active path on a remote-play box - from ever winning
    // this tiebreak.
    //
    // One display owner and one only. On a machine whose monitor is plugged
    // into the GAME's card there is no owner among the candidates at all,
    // and this layer declines; that arrangement is ordinary here and must
    // keep falling through to the layers below rather than refusing.
    if (owner_count == 1)
    {
        out.valid = true;
        out.selected_index = owner_pick;
        out.by = choice_result::decision::display_owner;
        return out;
    }

    // ---- R189-A: THE TIEBREAK DEPENDS ON HOW MANY DISPLAYS EXIST ----
    //
    // Original behaviour, kept unchanged for an EXTENDED desktop: pick the
    // candidate that has a display. Two monitors one per card is the measured
    // arrangement, the bridge presents its own window on the second screen,
    // and it needs an adapter that owns that screen. Nothing about that case
    // was ever wrong and none of it moves here.
    //
    // SINGLE DISPLAY INVERTS IT. With one monitor there is no second screen
    // for the bridge to own, and the one display marks the card Windows
    // renders the game on. Selecting it puts the neural stage on the game's
    // own GPU - both loads on one card, the other idle - and the only symptom
    // is that everything is slower, which reads as a hardware problem rather
    // than a selection one. So with one display the bridge takes the card
    // with NOTHING plugged into it.
    //
    // The display count is summed from this table's own `outputs`, not from
    // the CCD namespace, deliberately: the tiebreak already decides on DXGI
    // output counts, and a gate that asked a different namespace could
    // disagree with the branch it is gating.
    //
    // Reachable only with THREE OR MORE physical GPUs and more than one
    // NVIDIA candidate, which together need the swapchain-derived game LUID
    // to land on an adapter that is neither discrete card - an enabled iGPU
    // being the ordinary way that happens. A two-GPU machine never executes
    // this in either form.
    if (hardware.size() > 2)
    {
        UINT total_outputs = 0;
        for (const std::size_t i : hardware)
            total_outputs += entries[i].outputs;
        const bool single_display = (total_outputs <= 1u);

        std::size_t pick = static_cast<std::size_t>(-1);
        std::size_t matches = 0;
        for (const std::size_t i : candidates)
        {
            const bool want = single_display ? (entries[i].outputs == 0)
                                             : (entries[i].outputs > 0);
            if (want) { pick = i; ++matches; }
        }
        if (matches == 1)
        {
            out.valid = true;
            out.degenerate = true;
            out.selected_index = pick;
            out.by = choice_result::decision::outputs;
        }
    }
    return out;
}
}
