# Contributed keys

Every `mgpu.ini` key that came from someone other than the primary author, in one place: who it came from,
what it does, and whether it changes the picture. The credit and the story behind each contribution are in
[`CONTRIBUTORS.md`](../CONTRIBUTORS.md).

The rule for all of them: **a contributed path stays off until its key is set.** With the key absent (or 0) the
add-on runs exactly as it would without the contribution. The one exception is a fix that repairs code that was
already running (`DrainGpu0` below); it says so.

All keys go in `mgpu.ini`, next to the add-on. Changes are read when the bridge arms: restart the game after
editing.

## lordzaxxon555-art - R300 (T1.19)

Full description, log tags and how each part was checked: [`docs/R300_T119.md`](R300_T119.md). With at least one
of these keys set, `ReShade.log` has one `[R300]` line at start listing which are on.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `SceneHandleSet` | `1` | The DLSS evaluate filter takes every latched scene feature, not only the newest. Fixes lost vectors when a game (Starfield) evaluates an older DLSS feature | Yes: more frames carry vectors |
| `FeatureDiag` | `1` | Logs each DLSS create / release, and says when the game stops evaluating its scene feature | No |
| `TemporalDiag` | `1` | Per-evaluate record: does the vector belong to the colour frame, ages, frames elapsed. `TemporalDiagLines` sets how many lines | No |
| `TemporalMV` | `multiply`, `single` | `single`: vectors at one game frame instead of the frames elapsed | Yes |
| `TemporalResetK` | `0`, `3`-`5` | Resets NR history when this many game frames passed | Yes |
| `TemporalRequireTuple` | `1` | Does not bind a vector that belongs to another frame | Yes |
| `JitterSlot` | `1` | Slot jitter delta instead of R104's (needs `JitterComp=1`). `JitterFallback`, `JitterSlotStamp`, `JitterDiag` tune it | Yes |
| `Perf11` | `1` | GPU 1 job timing and the copy-queue split. `PerfLines` sets how many lines | No |
| `PerfPrefetch` | `1` (needs `Perf11=1`) | Evaluates the frame the copy queue already armed instead of the newest. `PerfPrefetchMax` `0`-`4`. Experimental | Yes: which frame is evaluated |
| `ProducerDiag` | `1` | The producer's CPU cost on GPU 0, bytes sealed vs evaluated, backlog every `ProducerReport` frames | No |
| `Gpu0Timers` | `1` | GPU timestamps around the producer's copies. Writes queries into the game's command lists: compare fps on and off | No (may cost fps) |
| `SLTagsMvec` | `1` (needs `SLTags=1` or `2`) | The motion vectors the game declared to Streamline replace the ranked source | Yes |
| `SLTagsCapture` | `1`, `2` (needs `SLTags=1` or `2`) | Also copies the vectors at the Streamline tag call. `1`: eOnlyValidNow tags only. `2`: every lifecycle | Yes |
| `BetterConsoleGuard` | `1` | With BetterConsole.dll loaded, uses the composition mode instead of the bridge window (BetterConsole aborts the game in the window's swapchain call) | No |
| `DcompNoFallback` | `1` | When composition fails, no bridge window at all | No |
| `PanelAutoHeight` | `1` | The panel's two boxes use the overlay's height | Panel only |
| `PanelStats` | `1` | Game present cadence, derived interval, payload, vector age in the panel | Panel only |
| `PanelPersist` | `1` | Panel and hotkey changes are written back to `mgpu.ini` | Panel only |
| `FrameCap` | `0`, `20`-`500` | Caps the game's present. The panel section shows only when the line exists | Caps fps |
| `NRScaleResolveDepth` | `0` (absent or `1`: unchanged) | With `NRScale`, the residual composite runs without its depth guard while DLSS-NR keeps depth. Fixes stripes and a dark veil on shadowed faces (Starfield, `Depth=1`) | Yes: removes those artefacts |

With `PerfPrefetch=1`, the present gate waits for the frame the copy queue armed instead of `consumed+1`. Before,
the bridge thread spun on a frame that had already arrived. No new key: it is part of `PerfPrefetch`.

## NO1950

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `PanelOverPicture` | `1` | Opens the panel on the GPU 1 runtime, over the live neural picture, instead of on the game's runtime. Composition mode (`DcompOverlay=1`) | Panel only |
| `NRScale` | `0.30` to `NRScaleCap` | Residual neural rendering at a reduced scale: DLSS-NR runs at this fraction of native and its difference is added back onto the native frame. `1` is on, at 1:1. Changed live from the panel (R299) | Yes |
| `NRScaleCap` | default `1.00` | How far the panel's scale slider may go | With `NRScale` |
| `NRScaleX`, `NRScaleY`, `NRSharpness`, `NRDetailGain`, `NRMode`, `NRColorStrength` | | Tuning of the `NRScale` path. Read only when the `NRScale` line is present | With `NRScale` |
| `NRPreset1`, `NRPreset2` (`NRPreset3`, `NRPreset4`) | `0`, `1`, `2` | The DLSS-NR network each pass is created with: `0` the DLL's default (the small network on `nvngx_dlssnr.dll` 310.9.16 or newer), `1` the big network, `2` the small network by name. Older DLLs carry the big network only. The panel switches it live (R349) | Yes: a different network |
| `NRSPass` | `2` (absent or `1`: pass 1 only) | With `NRScale`, every pass runs the `NRScale` path, at the same scale (R354) | Yes |
| `NRProbe` | `1` | Measures the neural effect in the log (R299c). Works with or without `NRScale` | No |
| `NRSetAtCreate` | `1` | Applies the `Set.*` lines of `mgpu.ini` to DLSS-NR before its CreateFeature as well as at each evaluate (P6.2c), for keys that size the network. Does nothing without `Set.*` lines. Separate from `NRScale` | Only through the `Set.*` keys |
| `PanelSimple` | `1` | Shows the simple panel (Chinese labels, layout in `panel_simple.txt` beside the add-on) instead of the full panel. CTRL+ALT+F4 flips this key in game. Without `panel_simple.txt` the simple panel shows nothing and the full panel stays (R330) | Panel only |

### The 0.6.0 port (2026-11-29)

The same work as [PR #84](https://github.com/maohgad-web/Neural-coprocessor/pull/84), re-derived on 0.6.0.
The keys below are the ones the port adds; `FrameGen`, `FGMulti`, `FGLive`, `FgBackend`, `FgMvUnit`,
`FGSkipCarry` and `NRScaleResolveDepth` already exist and are read as they were. Every new path is off (or
at the value that changes nothing) with its key absent, except `DepthFunnel` / `DispHitThrough`, which are
read-only gauges and the hit-test arm respectively - both say so below.

**Depth lane.** The game declares its depth as an 8-byte depth+stencil family (`19`/`20`/`21`) while the
lane is `41`: the plane that can be copied is the 4-byte depth plane, which `GetCopyableFootprints`
reports as `39`. The lane now accepts that family, and the four-layer net decides *which declared handle*
fills it.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `DepthFunnel` | absent or `1`: on. `0`: off | The four-layer depth net runs at every declaring call and reports one line per change (`[R801]`). It decides which DECLARED handle is copied; it never copies, binds or rebinds anything | No (with `DepthFollowContract` at its default) |
| `DepthFollowContract` | absent or `1`: follow. `0`: the net may hold a different handle | With `1` every branch returns this call's own declaration. With `0` a substitution is refused and counted, and the frame takes the tap | Yes |
| `DepthCarry` | `1`: on. Absent or `0`: off | On a frame whose depth did not come from the declaration, substitutes the last DECLARED depth for the tap's, bounded by the frame-generation reuse window. `[R809c]` counts kept/used/stale | Yes: one depth convention per stream |
| `DepthProbeEvery` | default `301`. `0`: off | Cadence of the `[R811b]` readback: 256x256 of the depth texture the consumer is about to get, bucketed by the convention that frame carried. Odd on purpose (an even period lands on the same half of a generated pair) | No |

**Vector lane.** The vector table now records which provider filled it (`src=ngx` / `src=ffx`), merges
instead of clobbering when two providers publish the same frame, and counts the two halves of the keep.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `MVecFunnel` | absent or `1`: on. `0`: off | The sieve runs as a read-only classifier: every declared handle is measured and classified PIX / FRAC / DEAD / UNKNOWN, and one line per change is printed (`[R486d]`) | No |
| `MVecFunnelPick` | `0` (default) | Would let the sieve substitute a different handle. Substitution is refused by transport-only, and the key warns when set | No: it is refused |
| `MVecContract` | absent or `1`: on. `0`: off | Ablation. `0` disables the contract's evaluate copy, so the barrier/census route is the lane's last writer. `[R139b]` then reads `SAME=no` by design | Yes |
| `MVecProbeEvery` | default `301`. `0`: off | Cadence of the `[R486]` 256x256 vector window | No |
| `FreshFrac`, `KeepFrac` | `-2.0` to `2.0`, default `1.0` | Multiply the vector scale on a frame with a fresh field / on the kept field. `1.0` is byte-identical to the shipped path; a negative value tests the other side of the interval | Yes |
| `KeepBind` | `1` (default). `0`: a carried frame gets no vectors | Whether the last good field is bound on a frame with no fresh one | Yes |
| `KeepCarry` | `0` (default). `1`: on | Lets the keep fire even when our own frame generation is off, i.e. the carry is exactly "this frame has no fresh field, hand it the last good one". Diagnostic | Yes |
| `VecLive` | `0` (default). `1`: on | Re-reads the keep keys while running | Yes |

**The game's own frame generation.** `SignalAt=3` is new: the gate opens at effects time while the game's
own DLSS-G feature is evaluating, and at `finish_present` while it is not. On a title with frame generation
on, that is the difference between a gate that opens on the frame the data belongs to and one that opens a
frame late.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `SignalAt` | `0`: effects time. `1`: present. `2`: finish_present. `3`: conditional | `3` is new; `0`/`1`/`2` unchanged | Yes: which event carries the frame |
| `StopReset` | `1`: on. Absent or `0`: off | Arms one `DLSSNR.Reset` on the first evaluate after the lane goes still, pass 0 only (`[R826]`). Diagnostic | Yes |
| `NREvalAll` | `1`: on. Absent or `0`: off | Evaluates every seal, including one that is not the newest. Tests whether the newest-only gate is a path for a defect (`[R141i]`) | Yes |
| `FgSkipTapDepth` | `1`: on. Absent or `0`: off | The frame-generation record gets depth only when it came from the game's declaration; a tap/carry frame passes nullptr and the module skips it (`[R141j]`). This is 0.5.1's rule | Yes |

**Mode 0 (`DcompOverlay=0`): mouse, focus and visibility.** On our machine the composed chain
(`DcompOverlay=1`) costs the display's own variable refresh and reads visibly less smooth, so mode 0 is the
mode we play in - and in mode 0 the bridge's window is what covers the game, which is why all of the
following is mode 0 only.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `DispHitThrough` | absent or `1`: hit-through. `0`: the PostMessage pump | The window is created `WS_EX_LAYERED` + `WS_EX_NOREDIRECTIONBITMAP` + `WS_EX_NOACTIVATE` + `WS_EX_TOOLWINDOW` + `WS_EX_TRANSPARENT` and made opaque with `LWA_ALPHA=255`, so hit testing skips it and the GAME window under the pointer receives the real mouse - no synthesised messages, its own cursor, raw input intact. `WS_EX_TRANSPARENT` on a non-layered top-level window does nothing; the layered style is the half that was missing | No |
| `DispClickThrough` | `0` (default). `1`: the old pass-through arm | Only read when `DispHitThrough=0`: no pump, no forwarding, the game underneath is never reached | No |
| `DispFollow` | absent or `0`: off. `1`: follow | Shown and topmost while the game owns the foreground; hidden after 250 ms without it, never during the first 120 presents. Makes Alt+Tab and the window underneath work again (`[R454]`) | No |
| `NgxProbe` | absent or `0`: off (this is a change: it used to run). `1`: on | The NGX probe no longer runs unless asked. With a stale previous instance alive it made `Init_Ext`/`CreateFeature`/`Evaluate`/`Release` on the game's device, and that crashed the game's render thread about two seconds later | No (may cost fps) |

**The readout and the live frame-generation switches.** `FgHud` turns on the during-play readout from our
0.5.1 module: a layered GDI window outside the render path, so it cannot touch the chain. The live on/off
and the live multiplier do not add a key - they use `FrameGen`, `FGMulti` and `FGLive`, which already exist.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `FgHud` | absent or `1`: on. `0`: off | The during-play frame-rate readout: source hand-overs, frames presented, current hand-over interval | No |

| `NgxHook` | `1` (use with `Calib=0`) | The alternative route to the game's DLSS call: an inline hook on NGX (R377). Off by default | No |
| `FfxHook` | `1` | The FSR contract route: an inline hook on the game's FidelityFX API (R381). Off by default | No |
| `FGPace` | `3` | A free-running clock for frame generation, NO1950's display-paced shape (R372). For comparison | Frame timing only |

The simple panel is R330 (`src/panel_simple.cpp`, `src/panel_simple.hpp`, `assets/panel_simple.txt`, the hotkey in
`src/worker.cpp`). Every later commit on it takes the next letter, one letter per squashed commit: R330a, R330b, ...
Labels inside the controls are `ui.<name> | label` lines in `panel_simple.txt`; a missing line shows the English text.

## MoHasan9505

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `DrainGpu0` | absent or `1`: on. `0`: off | At teardown, waits (at most 2 s) for the game's queue before the shared transfer buffer is freed (R275). **On by default**: it repairs a drain that never ran. The add-on writes `0` here itself, with the reason in `DrainGpu0Off`, if the wait ever reaches 2 s | No |

His other fix, the four-argument NGX `Init` (R274), has no key: it is tried only after the five-argument call has
failed with `FAIL_OutOfDate`.

## grtninja

No keys. Both contributions (adapter selection, `mgpu.ini` parsing) are fixes to code that always runs.

## ZhizhenS

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `PresentBuffers` | `2`-`6` (absent or `2`: unchanged) | How many buffers the bridge's swap chain rotates through. Measured clean at `6`, with frame generation at 2X and 4X | Yes: removes the bands |
| `PresentLatency1` | `1` (shipped `mgpu.ini` from 0.6.0: `1`) | The bridge's swap chain is waitable with a frame latency of 1: at most one frame waits behind the one on screen (R375) | Frame timing only |
| `PresentRaceProbe` | `1` | Diagnostic. Every frame's back buffer is cleared to magenta first, so a screen reading a buffer mid-write shows a magenta band | Yes, on purpose |

## davidm71

Written here from his designs. Absent = off, except `StageCopy`, which is on in the shipped `mgpu.ini` from 0.5.0.

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `StageCopy` | `1` (shipped `mgpu.ini`: `1`) | The copies to the neural card go through a staging ring on GPU 0 and a GPU 0 copy queue instead of the game's queue (R333) | No |
| `FrameGen` | `4` | DLSS Frame Generation on the neural card (R341) | Yes: generated frames |
| `MVecSealValid` | `1` | Vector and depth validity decided by the frame tag written with the frame (R331) | No |
| `LateLatch`, `LateLatchAge` | `1`; age `2` | The neural card evaluates the newest frame that has arrived (R343) | Frame timing only |
| `DcompMultiDisplay` | `1` | The multi-display composition behaviour from his fork (R267 / R273) | No |
| `FrameGen` | `3` | FSR frame generation on the neural card (R380). Experimental | Yes: generated frames |
| `FGPace` | `2` | One steady clock for frame generation that shows each frame by its scene time (R372) | Frame timing only |

## Knownmind

| Key | Values | What it does | Changes the picture |
|---|---|---|---|
| `ChainColorSpace` | `auto`, `0`, `12` (absent: never set) | The colour space of the bridge's swap chain: `auto` follows the game, `0` sRGB, `12` HDR10 (R345 / R353). The shipped `mgpu.ini` has `auto` | On HDR displays |

