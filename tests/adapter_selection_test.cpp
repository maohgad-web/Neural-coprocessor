#include "adapter_selection.hpp"

#include <cstdio>
#include <cstdlib>

namespace
{
    LUID luid(LONG high, DWORD low)
    {
        LUID out{};
        out.HighPart = high;
        out.LowPart = low;
        return out;
    }

    void require(bool condition, const char *message)
    {
        if (!condition)
        {
            std::fprintf(stderr, "adapter selection regression: %s\n", message);
            std::exit(1);
        }
    }

    void check_case(const char *name, const mgpu::adapter::choice_input *entries,
                    std::size_t count, LUID game_luid, bool expect_valid,
                    std::size_t expect_index, bool expect_game_found,
                    bool expect_degenerate)
    {
        const auto result = mgpu::adapter::choose_adapter(entries, count, game_luid);
        char message[256];
        std::snprintf(message, sizeof message, "%s: unexpected valid result", name);
        require(result.valid == expect_valid, message);
        std::snprintf(message, sizeof message, "%s: unexpected game-LUID presence", name);
        require(result.game_luid_found == expect_game_found, message);
        std::snprintf(message, sizeof message, "%s: unexpected selected index", name);
        require(result.selected_index == expect_index, message);
        std::snprintf(message, sizeof message, "%s: unexpected degenerate result", name);
        require(result.degenerate == expect_degenerate, message);
    }

    // R301. The layered path: which layer decided matters as much as which
    // adapter came out, because the log line and the refusal text are built
    // from it.
    void check_layered(const char *name, const mgpu::adapter::choice_input *entries,
                       std::size_t count, LUID game_luid,
                       const mgpu::adapter::pin_spec *pin, bool expect_valid,
                       std::size_t expect_index,
                       mgpu::adapter::choice_result::decision expect_by)
    {
        const auto result = mgpu::adapter::choose_adapter(entries, count, game_luid, pin);
        char message[256];
        std::snprintf(message, sizeof message, "%s: unexpected valid result", name);
        require(result.valid == expect_valid, message);
        std::snprintf(message, sizeof message, "%s: unexpected selected index", name);
        require(result.selected_index == expect_index, message);
        std::snprintf(message, sizeof message, "%s: wrong deciding layer", name);
        require(result.by == expect_by, message);
    }
}

int main()
{
    using mgpu::adapter::choice_input;

    // Missing authoritative game identity must refuse for every hardware
    // count, including the old >2-device output-count corner case.
    const choice_input missing_one[] = {
        {luid(0, 1), false, 1},
    };
    check_case("missing game with one hardware adapter", missing_one, 1,
               luid(0, 99), false, static_cast<std::size_t>(-1), false, false);

    const choice_input missing_two[] = {
        {luid(0, 1), false, 0},
        {luid(0, 2), false, 1},
    };
    check_case("missing game with two hardware adapters", missing_two, 2,
               luid(0, 99), false, static_cast<std::size_t>(-1), false, false);

    const choice_input missing_three[] = {
        {luid(0, 1), false, 0},
        {luid(0, 2), false, 1},
        {luid(0, 3), false, 0},
    };
    check_case("missing game with three hardware adapters", missing_three, 3,
               luid(0, 99), false, static_cast<std::size_t>(-1), false, false);

    // Normal two-GPU exclusion remains selectable.
    const choice_input two_gpu[] = {
        {luid(0, 10), false, 1},
        {luid(0, 11), false, 0},
    };
    check_case("two-GPU exclusion", two_gpu, 2, luid(0, 10), true, 1, true,
               false);

    // Software entries are excluded from candidates, but a software game
    // adapter still proves that the authoritative game LUID was found.
    const choice_input software_filter[] = {
        {luid(0, 20), false, 1},
        {luid(0, 21), true, 1},
        {luid(0, 22), false, 0},
    };
    check_case("software filtering", software_filter, 3, luid(0, 20), true, 2,
               true, false);

    const choice_input software_game[] = {
        {luid(0, 30), true, 0},
        {luid(0, 31), false, 0},
    };
    check_case("software game adapter", software_game, 2, luid(0, 30), true, 1,
               true, false);

    const choice_input no_candidates[] = {
        {luid(0, 40), false, 1},
        {luid(0, 41), true, 0},
    };
    check_case("no hardware candidates", no_candidates, 2, luid(0, 40), false,
               static_cast<std::size_t>(-1), true, false);

    // The documented >2-hardware output tiebreak remains valid when the game
    // LUID is present and exactly one non-game candidate has outputs.
    const choice_input unique_output[] = {
        {luid(0, 50), false, 1},
        {luid(0, 51), false, 1},
        {luid(0, 52), false, 0},
    };
    check_case("unique output tiebreak", unique_output, 3, luid(0, 50), true,
               1, true, true);

    // R189-A. THE SAME TOPOLOGY WITH ONE DISPLAY INVERTS THE TIEBREAK.
    // Extended desktop above: the bridge takes the card that owns the second
    // screen, because that is where its window goes. One display below: the
    // single display marks the card the game renders on, so the bridge takes
    // the card with nothing plugged into it. Selecting the display card there
    // would put both stages on one GPU.
    const choice_input unique_output_single_display[] = {
        {luid(0, 50), false, 1},   // game card, and the only display
        {luid(0, 51), false, 0},
        {luid(0, 52), false, 0},
    };
    check_case("single-display tiebreak refuses when both candidates are dark",
               unique_output_single_display, 3, luid(0, 50), false,
               static_cast<std::size_t>(-1), true, false);

    const choice_input single_display_on_candidate[] = {
        {luid(0, 55), false, 0},   // game card, nothing plugged in
        {luid(0, 56), false, 1},   // candidate holding the only display
        {luid(0, 57), false, 0},   // candidate with nothing plugged in
    };
    check_case("single display selects the dark candidate",
               single_display_on_candidate, 3, luid(0, 55), true, 2, true,
               true);

    const choice_input ambiguous_output[] = {
        {luid(0, 60), false, 1},
        {luid(0, 61), false, 1},
        {luid(0, 62), false, 1},
    };
    check_case("ambiguous output tiebreak", ambiguous_output, 3, luid(0, 60),
               false, static_cast<std::size_t>(-1), true, false);

    // R131. An adapter that cannot run the neural stage is real hardware but
    // never a candidate. Without the filter this topology - game card, a
    // capable second card, and an iGPU with a display - has two candidates
    // with outputs and refuses as ambiguous. With it, exactly one candidate
    // remains and the selection is direct rather than degenerate.
    const choice_input igpu_with_display[] = {
        {luid(0, 80), false, 1, true},   // game card
        {luid(0, 81), false, 1, true},   // the second NVIDIA card
        {luid(0, 82), false, 1, false},  // iGPU, display attached on purpose
    };
    check_case("iGPU with a display is never a candidate", igpu_with_display, 3,
               luid(0, 80), true, 1, true, false);

    // The same topology WITHOUT the filter is the 0.2.2 failure, kept as a
    // test so the regression is visible rather than remembered.
    const choice_input igpu_unfiltered[] = {
        {luid(0, 80), false, 1, true},
        {luid(0, 81), false, 1, true},
        {luid(0, 82), false, 1, true},
    };
    check_case("three capable adapters with outputs still refuse",
               igpu_unfiltered, 3, luid(0, 80), false,
               static_cast<std::size_t>(-1), true, false);

    // A non-capable adapter must not stop the game's own LUID being found,
    // and must not be selectable even when it is the only non-game adapter.
    const choice_input only_igpu[] = {
        {luid(0, 90), false, 1, true},
        {luid(0, 91), false, 1, false},
    };
    check_case("iGPU as the only non-game adapter refuses", only_igpu, 2,
               luid(0, 90), false, static_cast<std::size_t>(-1), true, false);

    // LUID comparison must include HighPart; matching only LowPart would
    // incorrectly treat the second entry as the game adapter.
    const choice_input high_luid_mismatch[] = {
        {luid(1, 0x1234), false, 1},
        {luid(2, 0x1234), false, 0},
        {luid(9, 0x9999), true, 0},
    };
    check_case("high LUID half mismatch", high_luid_mismatch, 3,
               luid(1, 0x1234), true, 1, true, false);

    // Selection is based on identity, not enumeration position; reordering
    // the same topology must select the entry that is now at index zero.
    const choice_input reordered[] = {
        {luid(0, 71), false, 0},
        {luid(0, 70), false, 1},
        {luid(0, 72), true, 0},
    };
    check_case("enumeration reorder", reordered, 3, luid(0, 70), true, 0,
               true, false);

    // ---- R301. THE MEASURED TOPOLOGY, 2026-12-02, THIS RIG ----
    //
    // With a virtual display driver installed, DXGI enumerated FOUR
    // adapters: the game's card, the real second card, a CLONE of the real
    // second card reporting the same vendor 0x10DE, device 0x2C05, SubSysId
    // 0x20007377, Revision 0xA1, 15995 MB and the same description, and
    // WARP. The clone is on the ROOT\DISPLAY bus, so the kernel reports no
    // PCI address for it. Before R301 this exact table made T2 print
    // "REFUSING: 2 non-game hardware adapters remain and the output-count
    // tiebreak is ambiguous" and the whole neural chain never armed.
    {
        using mgpu::adapter::choice_input;
        using mgpu::adapter::choice_result;
        const choice_input measured[] = {
            // luid            sw     out  neural physical owner  subsys      rev   desc
            {luid(0, 0x14F6F), false, 1, true, true,  false, 0x14007377, 0xA1, "NVIDIA GeForce RTX 5070 Ti 1"},
            {luid(0, 0x105C1), false, 0, true, true,  false, 0x20007377, 0xA1, "NVIDIA GeForce RTX 5070 Ti 0"},
            {luid(0, 0x172D9E06), false, 0, true, false, false, 0x20007377, 0xA1, "NVIDIA GeForce RTX 5070 Ti 0"},
            {luid(0, 0x14EF9), true,  0, false, false, false, 0x00000000, 0x00, "Microsoft Basic Render Driver"},
        };
        check_layered("measured virtual-display clone: the physical card wins",
                      measured, 4, luid(0, 0x14F6F), nullptr, true, 1,
                      choice_result::decision::physical);

        // The clone owning the only active display must NOT matter: the
        // physical layer runs first and the owner layer never sees it.
        choice_input clone_owns_display[4];
        for (int i = 0; i < 4; ++i) clone_owns_display[i] = measured[i];
        clone_owns_display[2].display_owner = true;
        check_layered("a cloned adapter that owns the display still loses",
                      clone_owns_display, 4, luid(0, 0x14F6F), nullptr, true, 1,
                      choice_result::decision::physical);

        // Two real cards, no clone, one display: the display owner decides.
        const choice_input two_real_one_display[] = {
            {luid(0, 0x20), false, 1, true, true,  false, 0x11111111, 0xA1, "GPU A"},
            {luid(0, 0x21), false, 0, true, true,  true,  0x22222222, 0xA1, "GPU B"},
            {luid(0, 0x22), false, 0, true, true,  false, 0x33333333, 0xA1, "GPU C"},
        };
        check_layered("two real cards: the display owner is chosen",
                      two_real_one_display, 3, luid(0, 0x20), nullptr, true, 1,
                      choice_result::decision::display_owner);

        // Two real cards, the display on the GAME's card (this rig's
        // arrangement): no candidate owns one, so the owner layer declines
        // and the legacy path decides - here, both dark, so it refuses.
        const choice_input two_real_no_candidate_display[] = {
            {luid(0, 0x30), false, 1, true, true,  true,  0x11111111, 0xA1, "GPU A"},
            {luid(0, 0x31), false, 0, true, true,  false, 0x22222222, 0xA1, "GPU B"},
            {luid(0, 0x32), false, 0, true, true,  false, 0x33333333, 0xA1, "GPU C"},
        };
        check_layered("display on the game's card: the owner layer declines",
                      two_real_no_candidate_display, 3, luid(0, 0x30), nullptr,
                      false, static_cast<std::size_t>(-1),
                      choice_result::decision::none);

        // An explicit pin, honoured and refused. The pin is checked over
        // candidates only and is never a fallback.
        mgpu::adapter::pin_spec pin_luid{};
        pin_luid.present = true;
        pin_luid.has_luid = true;
        pin_luid.luid = luid(0, 0x105C1);
        check_layered("pin by luid selects that card", measured, 4,
                      luid(0, 0x14F6F), &pin_luid, true, 1,
                      choice_result::decision::pin);

        pin_luid.luid = luid(0, 0xDEAD);
        check_layered("pin that matches nothing refuses", measured, 4,
                      luid(0, 0x14F6F), &pin_luid, false,
                      static_cast<std::size_t>(-1),
                      choice_result::decision::none);

        // R301 regression. The first build counted the physical candidates
        // INSIDE the physical layer, so a decision taken by the pin reported
        // "with_pci_address=0" - a field of zeros that reads as "no card has
        // a PCI address". The evidence is now counted before any layer runs.
        {
            mgpu::adapter::pin_spec pin_real{};
            pin_real.present = true;
            pin_real.has_luid = true;
            pin_real.luid = luid(0, 0x105C1);
            const auto r = mgpu::adapter::choose_adapter(measured, 4, luid(0, 0x14F6F), &pin_real);
            require(r.valid && r.by == choice_result::decision::pin,
                    "pin decision: expected a pin selection");
            require(r.physical_candidates == 1,
                    "pin decision: the physical-candidate count must still be reported");
            require(r.display_owner_candidates == 0,
                    "pin decision: the display-owner count must still be reported");
        }

        mgpu::adapter::pin_spec pin_name{};
        pin_name.present = true;
        pin_name.name_contains = "5070";
        check_layered("pin by name matching two candidates refuses", measured, 4,
                      luid(0, 0x14F6F), &pin_name, false,
                      static_cast<std::size_t>(-1),
                      choice_result::decision::none);

        // SubSysId is copied by the clone, so it can never be an automatic
        // rule - only a pin the user typed.
        mgpu::adapter::pin_spec pin_subsys{};
        pin_subsys.present = true;
        pin_subsys.has_subsys = true;
        pin_subsys.subsys = 0x20007377;
        check_layered("pin by subsys matching the real and the clone refuses",
                      measured, 4, luid(0, 0x14F6F), &pin_subsys, false,
                      static_cast<std::size_t>(-1),
                      choice_result::decision::none);

        // The game's card is never selectable, pin or no pin.
        mgpu::adapter::pin_spec pin_game{};
        pin_game.present = true;
        pin_game.has_luid = true;
        pin_game.luid = luid(0, 0x14F6F);
        check_layered("pin on the game's card refuses", measured, 4,
                      luid(0, 0x14F6F), &pin_game, false,
                      static_cast<std::size_t>(-1),
                      choice_result::decision::none);

        // A pin applies to a single candidate too. Without a pin this table
        // takes the unchanged single-candidate path; with one, the pin is the
        // instruction and a miss refuses rather than falling through.
        const choice_input single[] = {
            {luid(0, 0x40), false, 1, true, true, false, 0x11111111, 0xA1, "GPU A"},
            {luid(0, 0x41), false, 0, true, true, false, 0x22222222, 0xA1, "GPU B"},
        };
        check_layered("one candidate, no pin: the old single path",
                      single, 2, luid(0, 0x40), nullptr, true, 1,
                      choice_result::decision::single);
        mgpu::adapter::pin_spec pin_miss{};
        pin_miss.present = true;
        pin_miss.has_luid = true;
        pin_miss.luid = luid(0, 0x99);
        check_layered("one candidate, pin misses: refuses", single, 2,
                      luid(0, 0x40), &pin_miss, false,
                      static_cast<std::size_t>(-1),
                      choice_result::decision::none);
        pin_miss.luid = luid(0, 0x41);
        check_layered("one candidate, pin hits: the pin decides", single, 2,
                      luid(0, 0x40), &pin_miss, true, 1,
                      choice_result::decision::pin);
    }

    return 0;
}