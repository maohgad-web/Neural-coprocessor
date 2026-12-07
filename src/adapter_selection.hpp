// MGPU Bridge - pure adapter-choice policy (T2)
#pragma once

#include <windows.h>
#include <cstddef>

namespace mgpu::adapter
{
    struct choice_input
    {
        LUID luid{};
        bool software = false;
        UINT outputs = 0;

        // R131. Can this adapter run the neural stage at all?
        //
        // The stage is DLSS Neural Rendering, which needs an NVIDIA RTX
        // adapter. An integrated AMD or Intel GPU is hardware, is not
        // software, and could never have been a valid selection - but until
        // R131 it entered the candidate list anyway, and on a machine with a
        // display attached to it, it made the rule 4 tiebreak ambiguous and
        // the whole selection refuse. Reported against 0.2.2 on a rig with
        // three adapters carrying displays by design.
        //
        // DEFAULTS TRUE so that every existing aggregate initialiser - the
        // test file included - keeps its meaning. The vendor rule itself
        // lives in adapter.cpp beside the enumeration that owns vendor ids
        // and does the logging, exactly as `software` already does. This
        // file stays pure policy and knows no vendor numbers.
        bool neural_capable = true;

        // R301. DOES WINDOWS SAY THIS ADAPTER SITS ON A PHYSICAL BUS?
        //
        // A display-only adapter - an IddCx virtual monitor, the kind remote
        // play and "virtual screen" tools install - can be enumerated by DXGI
        // as a full clone of a real GPU: same vendor, device, SubSysId,
        // Revision, VRAM (16 GB), even the same description string, and it
        // accepts D3D12CreateDevice. What it does NOT have is a PCI address:
        // the kernel's D3DKMT_ADAPTERADDRESS for it is the all-ones sentinel,
        // because the device sits on the ROOT\\DISPLAY bus, not on PCI.
        //
        // The flag is therefore "the kernel positively reports a bus address".
        // A failed or unavailable query leaves it TRUE: the layer may only
        // narrow on an affirmative report, never on the absence of one.
        bool physical = true;

        // R301. Does this adapter drive an ACTIVE display path?
        //
        // Sourced from the CCD (sourceInfo.adapterId) and, as the deciding
        // voice, from the kernel's own display->adapter mapping
        // (D3DKMTOpenAdapterFromGdiDisplayName on the path's GDI name), which
        // is the mapping that follows the cable. Used only as a tiebreak
        // among physical candidates, so a cloned display adapter that also
        // owns a display can never win it.
        bool display_owner = false;

        // R301. Identity for the explicit pin keys and for the [T2c] evidence
        // line. Copied from DXGI_ADAPTER_DESC1, which is what the pin values
        // in mgpu.ini were read off - and which a clone also copies, which is
        // exactly why SubSysId is evidence here and not a rule.
        unsigned subsys = 0;
        unsigned revision = 0;
        const char *desc = nullptr;   // owned by the caller; may be null
    };

    // R301. An explicit pin from mgpu.ini. Every field that is present must
    // match; a pin that matches no candidate is NOT a fallback - the caller
    // refuses and says so, because "explicit" has to mean explicit.
    struct pin_spec
    {
        bool present = false;
        bool has_luid = false;
        LUID luid{};
        bool has_subsys = false;
        unsigned subsys = 0;
        const char *name_contains = nullptr;   // null = not pinned by name
    };

    struct choice_result
    {
        bool valid = false;
        bool game_luid_found = false;
        bool degenerate = false;
        std::size_t selected_index = static_cast<std::size_t>(-1);

        // Which layer decided. The caller turns this into the `rule=` text and
        // into one [T2p] line; the policy itself never formats anything.
        enum class decision
        {
            none = 0,       // no selection (refusal or deferral)
            single,         // exactly one candidate - the unchanged old path
            pin,            // an explicit mgpu.ini pin matched exactly one
            physical,       // exactly one candidate has a PCI bus address
            display_owner,  // exactly one physical candidate drives a display
            outputs,        // rule 4's output-count tiebreak
        } by = decision::none;

        // Layer evidence, for the refusal line and the [T2p] lines. Counted
        // over CANDIDATES only (never over the game's card, never over a
        // software adapter).
        std::size_t candidates = 0;
        std::size_t physical_candidates = 0;
        std::size_t display_owner_candidates = 0;
        bool pin_present = false;
        std::size_t pin_matches = 0;
    };

    // Select only when the authoritative game LUID is present in the
    // enumerated table. A missing game adapter is never evidence that every
    // hardware adapter is a candidate: selecting one in that state can bind
    // the bridge to the wrong GPU. `pin` may be null (no explicit pin).
    choice_result choose_adapter(const choice_input *entries, std::size_t count,
                                 LUID game_luid, const pin_spec *pin = nullptr);
}
