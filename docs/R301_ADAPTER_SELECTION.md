# R301 - T2 adapter selection on a machine with a clone display adapter

Status: implemented, unit-tested, and verified end to end on the author's rig on 2026-12-02.
Scope: `src/adapter_selection.{hpp,cpp}` (pure policy), `src/adapter.cpp` (evidence + keys + logging),
`tests/adapter_selection_test.cpp`.

## 1. The failure this fixes

A user's report (Onimusha, RTX 5060 Ti 16G + 8G, a `Zako Display Adapter` installed) showed T2 refusing:

```
[T2] adapter[1] driver=32.0.16.2140 luid=0x00000000-0x0000BF30 ... dedicated_vram=7891MB outputs=0 desc="NVIDIA GeForce RTX 5060 Ti 8G"
[T2] adapter[2] driver=32.0.16.2140 luid=0x00000000-0x002162C9 ... dedicated_vram=7891MB outputs=0 desc="NVIDIA GeForce RTX 5060 Ti 8G"
[T2] ERROR | REFUSING: 2 non-game hardware adapters remain and the output-count tiebreak is ambiguous
```

The second 8G was a display-only clone: the virtual-display driver presents itself to DXGI with the real
card's identity. Nothing about the neural work had failed - the chain never armed because selection refused.

Reproduced on the author's rig on 2026-12-02 with a `GameViewer Virtual Display Adapter` (UU Remote) active:

```
[T2] adapter[1] ... luid=0x00000000-0x000105C1 ... dedicated_vram=15995MB outputs=0 desc="NVIDIA GeForce RTX 5070 Ti 0"
[T2] adapter[2] ... luid=0x00000000-0x000172D9E06 .. dedicated_vram=15995MB outputs=0 desc="NVIDIA GeForce RTX 5070 Ti 0"
[T2] ERROR | REFUSING: 2 non-game hardware adapters remain and the output-count tiebreak is ambiguous
```

## 2. What a clone copies (measured, so none of it can be a rule)

`70_tools\select_probe` enumerates the same table T2 sees and adds the kernel facts. Measured with the
virtual display active:

| Fact | Real card (adapter[1]) | Clone (adapter[2]) |
|---|---|---|
| Vendor / Device | 0x10DE / 0x2C05 | 0x10DE / 0x2C05 |
| `SubSysId` / `Revision` | 0x20007377 / 0x00A1 | **0x20007377 / 0x00A1** |
| Dedicated VRAM | 15995 MB | **15995 MB** |
| Description | "NVIDIA GeForce RTX 5070 Ti 0" | **identical** |
| `CheckInterfaceSupport` UMD | 32.0.16.1742 | **32.0.16.1742** |
| `D3D12CreateDevice` | S_OK | **S_OK** |
| `EnumOutputs` | 0 | 0 |
| **`D3DKMT_ADAPTERADDRESS` (kernel)** | **1:0:0** | **none (0xFFFFFFFF:0xFFFF:0xFFFF)** |

`nvidia-smi --query-gpu=pci.bus_id` reports 00000000:01:00.0 and 00000000:02:00.0 for the two real cards,
which is what the probe prints for adapters 1 and 0. The clone has no PCI address because Windows enumerated
it on the ROOT\DISPLAY bus (`HKLM\SYSTEM\CurrentControlSet\Enum\ROOT\DISPLAY\0000`,
HardwareID `Root\GameViewerIddDriver`, upper filter `IndirectKmd`), and `dxdiag` calls it a
"Display-Only Device".

Two consequences, both against assumptions that were written down before this work:

- **`SubSysId` cannot be a selection criterion.** The handoff proposed "the real card has a board id, a
  display-only adapter reports 0". Measured: the clone reports the real card's `SubSysId` and `Revision`.
- **`D3D12CreateDevice` cannot be the capability filter.** The handoff proposed "the fake cannot create a
  device; create one per candidate and drop the failures". Measured: the clone creates a D3D12 device *and* a
  command queue. The device's `GetAdapterLuid()` returns the clone's own LUID, so this is not a silent WARP
  substitution - the driver really answers D3D12.

Both facts stay in the log as evidence. Neither is a rule.

## 3. The rule order now

`choose_adapter` narrows only: no layer can turn a selection that works today into a different one, and none
can select an adapter the previous code would have refused to select *except* where the previous code refused
outright. Every layer that picks, picks only when it leaves exactly one.

| # | Layer | Decides when | `decision=` in the log |
|---|---|---|---|
| 0 | Explicit pin (`BridgeAdapterLuid`, `BridgeAdapterSubSys`, `BridgeAdapterNameContains`) | exactly one candidate matches all pinned fields | `pin` |
| - | (unchanged) exactly one candidate | one non-game, non-software, NVIDIA adapter exists | `single-candidate` |
| 1 | Physical bus | exactly one candidate has a PCI address | `physical-bus` |
| 2 | Display owner | exactly one *physical* candidate drives an active display | `display-owner` |
| 3 | (unchanged) rule 4 output count | 3+ hardware adapters and exactly one candidate matches the output polarity | `outputs` |
| 4 | refuse | anything else | - |

Notes that matter:

- **A pin is never a fallback.** A pin that matches zero candidates, or more than one, refuses. That is the
  whole value of the key: it says which card, and a silent miss would be worse than a refusal. A malformed pin
  value also refuses, naming the key and the text.
- **The game's card is not pin-able.** Pins are matched over candidates only; the swapchain-derived game LUID
  is still the exclusion, exactly as before.
- **The display-owner layer runs on physical candidates only.** On a remote-play box the virtual display can
  own the only active path; a cloned adapter must never win that tiebreak.
- **"No candidate owns a display" is ordinary.** When the monitor is cabled to the game's card (README §1 puts
  it on the neural card, and [R265]/[R185] price the other arrangement at ~9-11% more latency) the owner layer
  declines and the physical layer decides first anyway. Measured both ways on 2026-12-02: with the game on the
  monitor's card `display_owner=no / driving_a_display=0`; after the operator moved the game to the other card,
  `display_owner=YES / driving_a_display=1` pointing at the bridge, with the CCD id and the kernel mapping in
  agreement - so the source follows the cable, not composition.
- **The single-candidate path is untouched when no pin is set.** With no `BridgeAdapter*` key present,
  `candidates.size() == 1` returns before the physical and display-owner layers, and the only additions on that
  path are two read-only kernel queries and two log lines. A pin is evaluated first and DOES apply to a single
  candidate - that is the point of an explicit key.

## 4. The keys

All three go in `mgpu.ini`, beside the add-on. At least one present enables the pin; every field that is
present must match (AND). Values are read from `DXGI_ADAPTER_DESC1` and are printed for every candidate in
the `[T2c]` lines, so the values to type are in the log.

| Key | Format | Matches |
|---|---|---|
| `BridgeAdapterLuid` | `0x00000000-0x000105C1` (as printed) or `0x105C1` (low part only) | the adapter LUID, HighPart compared too |
| `BridgeAdapterSubSys` | `0x20007377` | `DXGI_ADAPTER_DESC1::SubSysId` |
| `BridgeAdapterNameContains` | `8G`, `5070 Ti 0` | case-insensitive substring of the description |

```
BridgeAdapterLuid=0x00000000-0x000105C1
```

A pin on a machine with a clone is the escape hatch, not the fix: the physical-bus layer already picks the
real card there. Use a pin when the two candidates are *genuinely* alike (two identical real cards).

**A LUID is assigned per boot.** The reported machine's own log shows the same 8G at `0xBEF0` before a reboot
and at `0xBF30` after it, so a `BridgeAdapterLuid=` written today can stop matching tomorrow. Prefer
`BridgeAdapterSubSys=` or `BridgeAdapterNameContains=`, or re-read the `[T2c]` line after the reboot.

`Display=\\.\DISPLAYn` (R269) still works and is applied after the rules, but **a `BridgeAdapter*` pin outranks it**:
when any pin is present the `[R269]` line says `Display= NOT applied` and the pin's outcome stands - a pin that
decided is not overridden, and a pin that missed is not rescued.

## 5. Log schema (additive)

The existing `[T2] adapter[i] ...` line is unchanged (parsers depend on it). New lines:

```
[MGPU][T2p] display owners: CCD=1 path(s) adapter(s), kernel=1 resolved - ...
[MGPU][T2p] display owner luid=0x00000000-0x00014F6F
[MGPU][T2c] candidate adapter[1] luid=... desc="..." subsys=0x20007377 rev=0x00A1 vram=15995MB outputs=0 bus=1:0:0 physical=YES display_owner=no
[MGPU][T2c] candidate adapter[2] luid=... desc="..." subsys=0x20007377 rev=0x00A1 vram=15995MB outputs=0 bus=none physical=NO display_owner=no
[MGPU][T2p] decision=physical-bus selected=adapter[1] luid=... | candidates=2 with_pci_address=1 driving_a_display=0 pin=no
```

The refusal line now names the layer results and the keys to type. `bus=unknown` means the kernel query could
not run; `physical` stays YES in that case, because the layer may only narrow on an affirmative report.

## 6. Acceptance, 2026-12-02

| Case | Result |
|---|---|
| Virtual display active, old build | reproduced: `REFUSING: 2 non-game hardware adapters remain` (`80_logs\20261202_1407_repro_vdd_T2_refuse.log`) |
| Virtual display active, new build | `decision=physical-bus` -> adapter[1] (real), clone excluded by `bus=none`; `[T3] D3D12CreateDevice hr=0x00000000`; `[P4.0] stream REQUESTED`; `[R78] MVEC TRANSPORT f=601 ... copies=601 missing=0`; zero `ERROR` lines (`80_logs\20261202_1413_final_dwell.log`, again with the delivered artifact in `80_logs\20261202_1418_final_deployed.log`) |
| Same binary, game moved to the other card (monitor now on the neural card) | `[T2c] ... display_owner=YES`, `driving_a_display=1`, `[R185] CCD adapterId matched: GAME 0, BRIDGE 1`, `[R265] ... -> the BRIDGE's card`; zero `ERROR` (`80_logs\20261202_1423_operator_run_bridge_on_display_card.log`) |
| Pin to a LUID that does not exist | `REFUSING: the BridgeAdapter* pin in mgpu.ini matched 0 of 2 candidates` |
| Pin to the real card's LUID | `decision=pin selected=adapter[1]`; the pin beats the physical layer as designed |
| Pin plus `Display=\\.\DISPLAY5` (a display on the game's card) | `decision=pin`, then `[R269] Display= NOT applied: a BridgeAdapter* pin already decided ... a pin outranks the display key` |
| `Display=` alone, pointing at the game's display (R269 regression) | unchanged: `[R269] REFUSING: the display you chose ... is on the card the game renders on` |
| `mgpu.ini` restored | SHA256 back to the pre-test value; next run selects by `physical-bus` again |
| Unit tests (`tests/adapter_selection_test.cpp`) | pass, including the measured 4-adapter table, clone-owns-display, pin hit/miss/ambiguous, and the evidence-count regression |

Not exercised on hardware: the display-owner layer *deciding* (it needs 3+ physical GPUs with two NVIDIA
candidates) and the `Zako` driver itself. The layer's input was verified in both directions on 2026-12-02 (see
above and `80_logs\20261202_1423_operator_run_bridge_on_display_card.log`); Zako shares the ROOT\DISPLAY
mechanism with the driver that was measured.

## 7. Boundaries

- Measured on Windows 11 26100, driver 617.42, 2x RTX 5070 Ti, UU Remote `GameViewer` virtual display 15.6.5.199.
- A display-only adapter on a bus that *does* report a PCI address would defeat layer 1; then the pin (layer 0)
  is the remaining answer, and the `[T2c]` table shows what to pin.
- The physical test is `bus == 0xFFFFFFFF && device == 0xFFFF && function == 0xFFFF`, the all-ones sentinel.
  A driver that fabricates a plausible address would defeat it. Nothing in the measured set does.
