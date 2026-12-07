# Neural Coprocessor / MGPU Bridge

**Run DLSS Neural Rendering on a second GPU while the first GPU renders the game.**

**English** | **[简体中文](README.md)**

![release](https://img.shields.io/badge/release-fsr--evidence--20261208-orange)
![platform](https://img.shields.io/badge/platform-Windows%20x64-blue)
![license](https://img.shields.io/badge/license-MIT-green)

**[Download](https://github.com/NO1950/Neural-coprocessor/releases/latest)** · **[简体中文](README.md)** · **[HDR note](#hdr-support-matrix)** · **[Full 0.6.0 delta](#what-is-different-from-060)** · **[Issues](https://github.com/NO1950/Neural-coprocessor/issues)**

> **Note:** this is a maintenance fork of `maohgad-web/Neural-coprocessor` 0.6.0, not the author's original release. The branch `pr/060-xess-fg` carries a large XeSS-FG / depth / vector / panel delta plus the 2026-12-05 HDR work. Read the HDR matrix before enabling HDR + frame generation.

> **Latest build:** `2,156,544 B / DDC29054… / 2026-12-08` (FFX evidence discipline: bounded injection / create ceiling / debug view / lens line / title verdicts need a contract)

---

## 2026-12-08 (cont.) — evidence discipline on the FFX route (`fsr-evidence-20261208`)

**One line:** no new capability; this release makes the FFX (A-stage) route's instruments and conclusions *provable*. Six changes, each with its own log line.

| Piece | What it does | Evidence (log) |
|---|---|---|
| **Bounded injection** | `FfxDescTest=1` refuses only the first N upscale frames (`FfxDescTestCount`, default 1), then publishes normally | `desc-bad=1` and `published` keeps climbing (the old build: `desc-bad=2276 published=0`) |
| **Create-time ceiling** | `maxRenderSize` / `maxUpscaleSize` are now guard fields: a dispatch ABOVE either is refused, one below is legal (dynamic resolution) | `render-exceeds-create` / `upscale-exceeds-create` |
| **Debug view** | `DRAW_DEBUG_VIEW` set ⇒ the frame is not published, not handed to the lanes, not fed as a camera | `[R381] FSR DISPATCH DRAW_DEBUG_VIEW`, counter `debug-view=` |
| **Lens line** | the five lens keys are read in `init()`; the one-shot prints at the first frame, at the first usable tuple and on change; new `implies hFOV=`; `FOV SUSPECT` only for a vertical fov no camera has | KCD2: `fovY=1.2492 rad (71.57 deg) … implies hFOV=105.00 deg at aspect 1.808` |
| **A title verdict needs a contract** | `[R311e]` now writes `MVecTap=0 + MVecExtractOff=1`; both "close the vector lane" writes require that some producer published a contract in this session | `is NOT written (no contract was observed in this session)` |
| **Non-NVIDIA render device** | `FfxBackend=1` warns once when the game's device is not NVIDIA (diagnosis only, nothing refused) | `FfxBackend=1 ON A RENDER DEVICE THAT IS NOT NVIDIA (vendor 0x…)`; absent on an NVIDIA render card |

**Why this release exists.** On KCD2 one run on 12-07 produced frames (`framesPresented=2 genResult=0`) and every later run did not (`-14`, then `gen_enabled=0`). The cause was one ini key: a fault-injection arm refused every FSR frame of its session, the contract table stayed empty, a module wrote "this title has no vectors" into `mgpu.ini`, and each later launch demoted the vector lane to synthetic 30-38 s before the title's own FSR context existed. Both fixes (bounded injection, no conclusion without evidence) are title-blind and vendor-blind.

**Measured.** Injection arm: `desc-bad=1`, then `published=81 → 1281`. Normal arm: `desc-bad=0 | debug-view=0`, `xfg_note_mvec=577 → 2377`, `presents=2400 framesPresented=2 gen_enabled=1 genResult=0`, `[R63] 2701/2701`, `DEVICE_HUNG 0`. Offline guard self-check: `RESULT: PASS (0 failures)`.

**Not yet demonstrated:** a title that actually asks for the debug view, a non-NVIDIA render device, a degenerate-first-frame title, and the R2 injection arm. See [`docs/UPDATE_20261208_ZH.md`](docs/UPDATE_20261208_ZH.md).

## 2026-12-08 — FSR 3.1 / 4.x coverage becomes provable instead of guessed

**One line:** FSR 4 and FSR 3.1 **share the FFX API and the same 432-byte upscale dispatch layout** (checked field by field by compiling AMD's v1.1.3, v2.1.0 and v2.4.0 headers); what actually changed between them is the **create-time version negotiation**. So "can this FSR game be picked up" depends only on **whether it goes through the FFX API**, not on the FSR major version.

### Three new pieces

| Piece | What it does | Evidence (log) |
|---|---|---|
| **A1 pinned at build time** | SDK pinned to `7539ae8b` (tag v2.4.0, `FFX_UPSCALER_VERSION=4.1.2`); 12 new `static_assert`s cover the dispatch's exposure/sharpness/camera/flags and both create-time max sizes — **a layout change fails the build** | startup line `FFX_UPSCALER_VERSION=0x01001002 (4.1.2 …)`, `sizeof(dispatch)=432`, `sizeof(resource)=48` |
| **A2 reads the version at run time** | walks the create descriptor's pNext chain (≤8 links, bounded + SEH) for `0x0001000B` and decodes `major.minor.patch`; **3.1.x-era titles never send it**, so "not seen" is reported as "the title does not negotiate" | `UPSCALER VERSION: the title requested …` or `… sends no version descriptor … (1 pNext link walked)`; `version table: 3.x/4.0.x/4.1.x -> layout_432` |
| **A3 descriptor guard** | nine named checks before `publish_external` (four resources non-null / render>0 / upscale≥render / output extent / \|jitter\|≤1 / vector-format whitelist). Any failure ⇒ **nothing leaves this route for that frame**; the title's own FSR still draws | `UNKNOWN FSR DESCRIPTOR VERSION (type=0x00010001, hex=…, check=<name>)`; `desc-bad=` counter |

**Fault injection:** `FfxDescTest=1` makes the guard refuse every frame, printing **exactly one** `check=injected` alarm and freezing `published` — the switch that proves the alarm can fire (off by default).

**Offline self-check:** `tests/ffx_desc_guard_test.cpp` drives each of the nine checks into its own failure and proves a sane descriptor passes.

### A silent misread caught on the spot (the most valuable find this round)

`FfxApiResourceDescription::format` is **not** a `DXGI_FORMAT`: AMD maps the resource's DXGI format through `ffxApiGetSurfaceFormatDX12()` into its own `FfxApiSurfaceFormat` enum (which has no depth formats at all). Two independent sides of the same frame pin it down: the descriptor says `mvec=18` (AMD `R16G16_FLOAT`) while the resource itself reads `DXGI 34` (`R16G16_FLOAT`); the descriptor says `depth=8` (`R32_UINT`) while the resource reads `DXGI 44` (`D24_UNORM_S8_UINT`). A new `RESOURCE FORMATS` line prints both numberings side by side for the same four handles.

### Measured (same build `CB1E1ACC` / 2,148,352 B)

| Title | Reading | Verdict |
|---|---|---|
| KCD2 (FFX API) | `dispatch=710 upscale=710 published=710 desc-bad=0`, `[R63] 902/901`, `[R78] copies=902`, `[XFG] framesPresented=2 genResult=0`, `DEVICE_HUNG 0` | ✅ zero UNKNOWN lines |
| KCD2 (`FfxDescTest=1`) | one `check=injected` line, `published=0`, `desc-bad=2276`, consumers still 100%, `DEVICE_HUNG 0` | ✅ injection proven |
| RE4 (pass chain) | `[R381o] REPLACE accumulate #600`, `[R63] f=601 valid=601`, `[R78] copies=601`, `[XFG] framesPresented=5 genResult=0` | ✅ unaffected |
| DI2 (pass chain, legacy FSR2) | binary swapped, ini untouched (`FfxBackend=0`): `[R381] no FidelityFX API DLL is loaded yet`, `[R381f] HOOK LIVE via exe export`, `[R63] f=2701 valid=2701`, `[R78] copies=2548 missing=153`, `[R809c] kept=2542 stale=85`, `[XFG] presents=2400 framesPresented=5 genResult=0`, `DEVICE_HUNG 0` | ✅ (`[R63]`/`[XFG]` byte-identical to the 12-07 baseline; `[R78]` 94.3% vs 97.4%, different save/scene, not attributed) |

> Full detail: `40_reports/RUN_20261208_FSR_universality_ZH.md` (version table, coverage matrix, corrections log).

## 2026-12-07 — REFramework integrated (works for the RE Engine family)

**One line:** REFramework is built into the game process as the **A-side identifier** — every frame it publishes the Scene render layer's colour / depth / velocity (provider `src=5`, a peer of NGX/FFX/FSR2) — while the bridge keeps doing **B** (DLSS-NR) and **C** (XeSS-FG). The identification comes from the framework's SDK, not from per-title hard-coded data, so **in principle every RE Engine title REFramework supports** can run NR and frame generation. Measured so far on **RE2 (pure TAA)**, **RE4 (FSR2)**, **KCD2 (native DLSS, 24-bit declared depth)** and **DI2 (FSR2 2.2)**.

### Fixed in this build

- **Keyboard grabbed / Alt+Tab broken** = REFramework's `DInputHook` calls `Unacquire → SetCooperativeLevel(FOREGROUND) → Acquire` on the game's own keyboard device. The hook stays, its side effects are gone; `WindowsMessageHook` is no longer installed; the ImGui frame is never started.
- **Neural picture covered by the game window** = with `DispFollow=0` the bridge window asserts topmost only once, at creation. Public key `DispFollow=1` (re-assert while the game owns the foreground, `SW_HIDE` otherwise, so Alt+Tab works).
- **Uncertain arm timing** = the bridge used to guess (600 frames + 3 s of swapchain quiet). The framework now calls `mgpu_re_arm_now()` on the first gameplay frame (same entry as the panel's START NOW and the hotkey).
- **`MVecScale` sign**: `xess_fg.cpp` used to `fabs` the declared scale, feeding RE2's `(1476.5, -830.5)` as positive and inverting pitch; the signed value is passed through now.
- **Framework menu retired**: closed at startup (`MenuKey_V2=-1`, `MenuOpen=false`); the ReShade panel has exactly one tab, `MGPU Bridge`.

### Switching titles: no keys to fill by default

A3 goes through the REFramework SDK; `taa_ref_catalog.hpp` carries 14 titles' TDB / runtime layout / reflection names (`DepthStencilTex` / `VelocityTarget` / `HDRTarget` / `SceneInfo`, identical across the family) / velocity-decode branch. `MVecScale` is derived as `±render/2` (REFramework's `update_motion_scale`) and can be checked by the `[R258]` warp test. **No manual key is needed** unless the title is not in the table, you take the A2 TAA-pass route, or you want to override the derived value — `TaaProfile` only serves A2 (one row = one TAA pixel pass: `pass_id`, slots, scale/polarity); A3 does not need it.

### Verified 2026-12-07 (same build `520A1D3E` / 2,141,184 B / built 01:01:39)

| Title | Path | Key readings |
|---|---|---|
| RE2 (pure TAA) | A3→NR→XeFG | `[A3-PROBE] publish=1`, `[REP] publish=1 src=5`, `[P4.1] Init_Ext Success`, `[R63] mode=1`, `[R454] foreground follow ON` |
| RE4 (FSR2) | A→B→C | `[R63] f=4501 valid=4501 invalid=0`, `[R78] copies=4501 missing=0`, `[XFG] presents=4200 framesPresented=5 genResult=0` |
| DI2 (FSR2 2.2) | A→B→C | `[R63] f=2701 valid=2701`, `[R78] copies=2631 missing=70`, `[XFG] presents=2400 framesPresented=5 genResult=0` |
| KCD2 (native DLSS + 24-bit depth) | C | `[R376d] lane class=UNORM24`, `[R63] f=1201 valid=1201 class-rejected=0`, `[R78] copies=1201 missing=0`, `[R809c] kept=1185 stale=0`, `[R811b] src=declared fmt=46 zero=0.0%`, `[XFG] presents=1200 framesPresented=2 genResult=0` |

All four: `DEVICE_HUNG: 0`. KCD2's 24-bit declared depth (DXGI 44) now builds the lane by format class (`dst fmt=46`, 44→46 bit-exact) instead of falling back to the tap.

### Packages

- **`REFramework_pack_20261207_full.zip`** (full): 43 files / 418.9 MB, including `source\` (our REFramework and Bridge patches plus the reproducibility evidence);
- **`REFramework_pack_20261207_lite.zip`** (lite): 29 files / 24.6 MB (our code + config + panel + tap + docs only);
- Both ship `check.ps1` (seven criteria) and `SHA256SUMS.txt`.

## 2026-12-06 — FSR2 → DLSS (a native FSR2 title upscales with DLSS; the frame generator takes its guides from that evaluate)

**One line:** a native FSR2 title can have its accumulate dispatch replaced by DLSS, and the frame generator's depth/vectors come from the *same* DLSS evaluate (same frame, same handle). Players who do not convert keep the old FSR2-direct path.

### The three modules (this branch's structure)

| Module | Applies to | Does exactly one thing | Evidence |
|---|---|---|---|
| A | native FSR2 | FSR2 chain depth/vectors → contract → consumer | `[R381i] CONTRACT from the pass chain` + `[R376] ACTIVE … at the game's FSR upscale call` |
| B | native FSR2 | replace the accumulate dispatch with DLSS, then it is done | `[R381p] DLSS evaluate … Success`, `[R381o] REPLACE` |
| C | any DLSS title | take the contract at the NGX evaluate → consumer | `[R101] evaluates==captured`, `[R376] ACTIVE … at the game's DLSS evaluate` |

Only `A→consumer`, `B`, `C→consumer` are legal; `A+C` and `B+C` create two writers for one fact. With `FfxBackend=1` module A stands down automatically (the `b_replaces` gate in `publish_contract`).

### Deployment (one new mandatory file)

`nvngx_dlss.dll` must sit next to the game's exe. Without it: `[R381p] … capability: Available=0 … FeatureInitResult=0xBAD00004`, then `CreateFeature` returns `0xBAD0000B` and no frame is ever replaced. With it, the same build reports `Available=1`. The full package ships it; the lite package does not.

### Measured (2026-12-06, one box; build `2,108,928 B` / `7A8CAD52…`)

| Title | Path | Numbers | Picture |
|---|---|---|---|
| Dead Island 2 (FSR2 2.2) | A→B→C | evaluate 2400/2400 Success; `captured 2611/2611`; depth kept **2322/2402 (96.7%)**; vectors 2332/2402; `framesPresented=5 genResult=0`; no TDR | no artifacts, no flicker, no stripes |
| Resident Evil 4 (FSR2 2.1) | A→B→C | evaluate `#600` Success; `captured == evaluates`; depth kept **1197/1201, stale=0** (state 0xC0); vectors 1202/1201; `framesPresented=5`; no TDR | normal |
| Kingdom Come 2 (native DLSS) | C only | `captured 1880/1880`; vectors 1802/1801; `framesPresented=2 genResult=0`; no TDR | normal |
| Dead Island 2 | A only (`FfxBackend=0`) | depth kept 2023/2101; vectors 2031/2101; `framesPresented=5` | flicker gone; FSR2's own stripes remain |

~~KCD2's declared depth is 24-bit (`R24G8_TYPELESS`) while the lane is `R32_FLOAT`, so the format family refuses it (`refused: format 960`); the ReShade tap carries depth and the picture is normal — a pre-existing coverage gap, not a regression from this build.~~

> **2026-12-06 16:46 update (build `2,114,048 B` / `C8309E9D…`, not repackaged yet):** the sentence above is superseded. The lane is now built from the **format class of the source**: KCD2's 24-bit declared depth goes into a `R24_UNORM_X8_TYPELESS` (fmt 46) lane and is no longer refused. Measured in one run: `[R376d] lane class=UNORM24 lane fmt=46`, `[R376] copied 3360/3600` (the 240 difference is all pre-arm `not-armed`), `[R63] producer valid=3901/3901 class-rejected=0`, `[R811b] src=declared fmt=46 zero=0%`, `[XFG][HO] presents=3600 framesPresented=2 genResult=0`, zero `DEVICE_HUNG`. RE4/DI2 regression is in `40_reports/RUN_20261206_1700_KCD2_24bit_depth_class_ZH.md`. 44/45 cannot be the lane texture (44 is typeless, 45 is depth-only); 46 is the SRV-able member of that family — device readings and reasoning in §1.1/§2.3 of that report.

### Packages

- Full `FSR2DLSS_pack_20261206_full.zip` (278,089,350 B): add-on + `nvngx_dlss.dll` + `nvngx_dlssd.dll` + XeSS DLLs/models + ReShade + VC runtime.
- Lite `FSR2DLSS_pack_20261206_lite.zip` (951,081 B): add-on + ini + depth tap + docs only.


## 2026-12-05 — what was actually proven

**scRGB linear HDR (FP16, `dxgi=10`) games can now run NR with a display-referred colour bridge. They still cannot run XeSS frame generation on scRGB.**

If you want **HDR and XeSS-FG at the same time**, there are only two options:

1. **Find an HDR10 output path built into the game**, like KCD2's `r_HDRPipeline=2`. Switch the game to **HDR10 (`fmt24` / `R10G10B10A2` / PQ)**; only then can XeSS-FG take over. KCD2's own `r_HDROutput` callback overwrites `r_HDRPipeline=2` from `user.cfg`, so this build provides an optional, default-off, one-byte in-memory quirk for one exact `WHGame.dll` build (`Kcd2Hdr10=1`).
2. **Give up HDR in that game** and use XeSS-FG in SDR.

This is not our gate and not a driver bug. The DLSS Frame Generation and XeSS-FG developer guides both state that HDR is supported only as **HDR10 / `R10G10B10A2_UNORM` / BT.2100**, not FP16 / scRGB. XeSS-FG's guide says it verbatim:

> *"XeSS-FG provides support for HDR displays with the `R10G10B10A2_UNORM` pixel format. … must be in HDR10 / BT.2100 color space."*
>
> *"Please note that XeSS-FG does not support the FP16 HDR format and scRGB color space."*

`XeFgFormatGate=auto` therefore falls back to **1× on `fmt10`** — stable, no crash, no generated frames. It does not "fix" scRGB for FG.

---

## HDR support matrix

| Game output | NR (colour bridge) | XeSS frame generation | Notes |
|---|---|---|---|
| **SDR** (`fmt28` etc.) | not needed | **yes** | unchanged |
| **HDR10** (`fmt24`, `R10G10B10A2` / PQ) | not needed; the model sees PQ code values | **yes** | RE4 verified; recommended HDR + FG path |
| **scRGB linear HDR** (`fmt10`, FP16) | **yes** (automatic bridge) | **no** | XeSS-FG only accepts HDR10; gate falls back to 1× |
| **scRGB + built-in HDR10 path** (KCD2 `r_HDRPipeline=2`) | output becomes `fmt24`; bridge turns off | **yes** | KCD2 needs `Kcd2Hdr10=1` (exact build, in-memory quirk) |
| **scRGB, no HDR10 path** | yes | no | choose HDR without FG, or SDR with FG |

**How to tell:** look at `[P9.0] … dxgi=` in `ReShade.log`. `10` = scRGB FP16, `24` = HDR10, `28` = SDR. Do not guess from the game's menu.

---

## What this is

MGPU Bridge is a **ReShade add-on** (`.addon64`, log prefix `[MGPU]`), not a driver, not a game patch, and not SLI. The game finishes a frame; the add-on sends it to a second GPU for DLSS Neural Rendering and brings the result back for composition. It does not modify game files and does not require native DLSS support in the game.

**Two baselines:** upstream **0.6.0** is the starting point. `pr/060-xess-fg` is **not** "0.6.0 + an HDR patch". On top of clean 0.6.0 it first ported the four 0.5.1 lanes (vectors / depth / the game's own FG / depth carry), then added the window, panel, live-rate and R301 work, then XeSS-FG, and only then the HDR work. As of 2026-12-05, `0.6.0..HEAD` is **19 commits, 52 files, about +13.2k/−0.8k lines (including docs)**.

---

## What is different from 0.6.0

> 0.6.0's existing features (camera responsiveness, DLSS-G stability, dynamic mode, the path-tracing workaround, FSR FG, presets, VSync, launcher) are still there. The table below lists only what this branch **adds or changes**.

### Summary

| Subsystem | 0.6.0 | This branch (`pr/060-xess-fg`) | Keys / visibility | Evidence |
|---|---|---|---|---|
| **Vector lane** | basic path; provider label / merge / keep incomplete | provider label, two binding-path multipliers, merge rule, keep half; `[R78]` refills 5 fields | `MVec=3`, `MVecFunnel`, `MVecContract` | `scale=(1.000,1.000)`, ~45% carried, `[R139b] src=ngx`, fresh+keep=bound |
| **Depth lane** | no complete depth lane | `same_family` accepts the 4-byte plane inside DXGI 19/20/21 8-byte depth+stencil; four-layer net; per-door refusals | `Depth=1`, `DepthTransport=3/1`, `DepthContract`, `DepthFunnel` | `[R376] copied 962/1200`, `[R63] 100%`, `[R801] decisions=1200` |
| **Game's own FG** | `SignalAt` parsed only 0/1/2 | `SignalAt=3` conditional door: game FG active → effects-time, otherwise finish_present; `StopReset` | `SignalAt=3` | `[R141o] CONDITIONAL`, `game_fg_active=1`, `[R63] 100%` |
| **DF-11 depth carry** | door present, `tex_depth_keep` never created (dead) | create/release + `[R809c]` instrument; `DepthCarry=1` | `DepthCarry` | `[R809c] kept/used/stale`, `[R811b] src=carried` |
| **Window / mouse / foreground** | no Magpie hit-test or foreground follow | layered hit-through window, `DispFollow`, `Ctrl+Alt+F6` peek, `[FG1]` foreground hand-back | `DispHitThrough=1`, `DispFollow`, `DispClickThrough=0` | `[MP3] HIT-THROUGH`, `[R455]`, `[FG1] equal=1` |
| **Panel / HUD / T5** | panel did not cover the new keys; T5 logged every frame | 6 replacements, 73 rows, zero unknown IDs; T5 down to 23/run; `FgHud` frame-rate HUD | `PanelSimple=1`, `FgHud` | `[R330] 73 row(s)`; T5 10,804 → 23 |
| **Live rate / on-off** | some rate switching; FG on/off not ported | on/off hot switch, 2x–6x, `[GROW]`/`[SHRINK]` allocate/release intermediates | `FGLive`, `XeFGFrames`, `XeFGMaxInterp` | `[R372]` 3x takes effect; `[R341]` grow/shrink MB |
| **XeSS-FG** | none | Intel FG on the bridge's own chain: hand-over, 2x–6x, per-frame tags, `SetPresentId`, XeLL markers, five-site unlock | `XeFG=1`, `XeFGHandover=1`, `XeFGGen=1`, `XeFGUnlock=3`, `XeFGFrames`, `XeFGMaxInterp=5`, `XeFGSceneThreshold=0.7`, `XeFGGapResetMs=100` | 5× PBZ: 4.95× PresentMon, p50 6.068 ms, 14,336 calls, 0 warnings / 0 errors |
| **Depth-lane fixes** | n/a | lane format follows the tap, tag uses the common sub-region, a smaller source fits; removed `XeFGGuideCrop`/`DepthCapacity` | none | PBZ `size-rejected=0`, RE4 5× unchanged, zero `PRESENT HOLE` |
| **R301 adapter selection** | a cloned display adapter could make T2 refuse to arm | kernel PCI address (`D3DKMT_ADAPTERADDRESS`) distinguishes real vs clone; 162-line unit test | none | no refusal with a virtual display present |
| **FgCutReset / HWS** | none | title's history reset (rising edge) merged into `DLSSG.Reset`; read-only HWS diagnostic | `FgCutReset=1` | `[R341]` reset count; `HWS ON/OFF` |
| **HDR scRGB** | only followed the game's HDR; broken `fmt10` readback/pitch; model saw linear light | `64×4` pitch fix, sRGB+SoftKnee bridge, auto `NrHdrScrgb`/gate, white-point slider, KCD2 HDR10 quirk | `NrHdrScrgb=auto`, `NrHdrWhiteNits=203`, `XeFgFormatGate=auto`, `Kcd2Hdr10=0/1` | KCD2 scRGB NR; RE4 HDR10+FG; KCD2 HDR10+FG |

### XeSS-FG — the largest addition

- **Where:** `src/xess_fg.cpp` / `xess_fg.hpp`. `InitFromSwapChain` on the bridge's own window chain; per-frame tags for depth / mvec / back-buffer / constants; `SetPresentId` before Present; six XeLL markers; five-site unlock (table from Coldwood1026 / OptiScaler).
- **Range:** 2x–6x, one panel row off / 2x / 3x / 4x / 5x / 6x. `XeFGMaxInterp=5` is the baked ceiling; `XeFGFrames` is the current step. `XeFGSceneThreshold=0.7` and `XeFGGapResetMs=100` are keys and are printed on the GATE line.
- **Hard requirement `DcompOverlay=0`:** XeSS-FG needs a real HWND. `DcompOverlay=1` uses a composition chain with no HWND; `InitFromSwapChain` returns `-18`, and the process dies about 9 ms later. `DcompOverlay=0` gives an independent flip chain and is also the VRR / G-Sync path.
- **Measured:** PBZ 5×, 12,544 presents (the game's own chain: 2,535; PresentMon 4.95×), interval p50 6.068 ms, 14,336 provider calls, 0 warnings / 0 errors, `framesPresented=5`.
- **Not solved / not measured:** 4×/40 fps high-load switching drops frames (100% Present budget); 5×/30 fps has headroom. 6× is built but untested (KCD2 caps at 30 fps → 180 > 165 Hz). Do not promise "smooth in every scenario".

### Vectors, depth, the game's own FG, depth carry

- **Vectors:** provider label `[R139b] src=ngx`; `[R78]` refills five fields; merge/keep rules; `scale=(1.000,1.000)`, ~45% carried, `bound-fresh + bound-keep = bound`.
- **Depth:** `same_family` accepts the 4-byte plane inside DXGI 19/20/21 8-byte depth+stencil; `DepthFunnel`/`DepthFollowContract` four-layer net; `[R376b]` splits refusals by door; `[R376] copied 962/1200`, `[R63] 100%`, `[R801] decisions=1200`.
- **Game's own FG:** `SignalAt=3` conditional door — game FG active → effects-time, inactive → finish_present; `[R141o]` declares it, `game_fg_active=1`; `StopReset`.
- **DF-11 depth carry:** `DepthCarry=1` creates/releases `tex_depth_keep`; `[R809c] kept/used/stale`, `[R811b] src=carried`. Previously the door existed but the resource was never created — the mechanism was dead; this branch wires it.
- **Depth-lane fixes:** the lane format follows the tap (not the declared depth+stencil format), the tag uses the min common sub-region of depth/mvec, and a source smaller than the lane is accepted; the one-day `XeFGGuideCrop`/`DepthCapacity` keys are gone.

### Window, panel, live rate

- **Window / mouse / foreground:** Magpie hit-through layered window (`WS_EX_LAYERED | NOREDIRECTIONBITMAP | NOACTIVATE | TOOLWINDOW | TRANSPARENT`); `DispHitThrough=1` by default; `DispFollow`; `Ctrl+Alt+F6` peek; `[FG1]` gives the foreground back after showing.
- **Panel / HUD / T5:** six panel replacements for the 0.6.0 port; `[R330] 73 row(s)` with zero unknown IDs; T5 down from 10,804 per run to 23; `FgHud` frame-rate HUD outside the render path.
- **Live rate / on-off:** FG on/off hot switch (no new chain, no re-arm); 2x–6x hot switch; `[GROW]`/`[SHRINK]` allocate intermediates and release VRAM on downgrade, `[R341]` prints the MB delta.
- **The two faces of `DcompOverlay`:** `=0` gives an independent flip chain / VRR but keeps a bridge window; `=1` has no bridge window, but XeSS-FG cannot hand over (`-18` crash). Use 0 for FG.

### R301 adapter selection

A cloned display adapter reports `FFFFFFFF:FFFF:FFFF` as its PCI address. This branch uses the kernel PCI address from `D3DKMT_ADAPTERADDRESS` to distinguish a real GPU from a clone instead of the old "output count" heuristic. A virtual display no longer makes T2 refuse to arm; pure policy + a 162-line unit test + real-machine verification. See [`docs/R301_ADAPTER_SELECTION.md`](docs/R301_ADAPTER_SELECTION.md).

### FgCutReset and HWS diagnostic

- `FgCutReset=1`: the title's own `Reset` (cut, teleport, resolution change) is merged into `DLSSG.Reset` on a **rising edge**, one reset per edge; default off; `[R341]` prints how many were sent.
- `[R341] HWS`: reads `HwSchMode` and prints ON/OFF. DLSS-G's guide requires HWS; this is read-only diagnostics, it does not change the OS setting.

### HDR in this build

0.6.0 only "followed the game's HDR". This branch fixes the `fmt10` readback/pitch, adds the scRGB colour bridge and auto keys, the white-point slider, and the optional KCD2 HDR10 quirk. The full matrix is above; the technical note is [`docs/HDR_20261205_ZH.md`](docs/HDR_20261205_ZH.md) (Chinese).

---

## Install

1. Use an **add-on-enabled** ReShade (add-on API 20). This project does not ship ReShade.
2. Put `nvngx.dll_mgpu_bridge.addon64` next to the game's `.exe` (same folder as ReShade's `dxgi.dll`).
3. Put `mgpu.ini` and `panel_simple.txt` there too.
4. The `mgpu\` folder needs `nvngx_dlssnr.dll`, `libxess_fg.dll`, `libxell.dll`. These runtimes have their own licenses and are **not redistributed** by this repo/release; use your existing install or the official SDK.
5. Start the game and confirm `[MGPU][R141]` and `[MGPU][R141n]` in `ReShade.log`.

**This build does not modify game files.** The one exception is the optional KCD2 `Kcd2Hdr10=1`: it changes one byte in memory, defaults to off, and is restored by a restart.

### Minimal `mgpu.ini`

```ini
; ---- scRGB linear HDR ----
NrHdrScrgb=auto        ; absent/auto: on for fmt10, off for fmt24/28
NrHdrWhiteNits=203     ; BT.2408 reference white; 80 = scene/1.0 (diagnostic)

; ---- XeSS-FG (only if you want frame generation) ----
XeFG=1
XeFGHandover=1
XeFGGen=1
XeFGUnlock=3
XeFGMaxInterp=5        ; baked ceiling: the panel can switch up to 6x
XeFGFrames=1           ; current step: 1 = 2x (conservative; hot-switchable)
DcompOverlay=0         ; required for XeSS-FG; =1 crashes with -18
XeFGSceneThreshold=0.7
XeFGGapResetMs=100

; ---- format gate / KCD2 ----
XeFgFormatGate=auto    ; fmt10: do not hand over (1x); fmt24/28: normal
Kcd2Hdr10=0            ; only KCD2 HDR10 + XeSS-FG: set 1
```

`NrHdrScrgb` / `XeFgFormatGate` absent also means `auto`; `0` is an explicit off. Old 0.6.0 ini files upgrade without changes. **Never combine `DcompOverlay=1` with `XeFG=1`:** XeSS-FG needs a real HWND; the composition chain has none, `InitFromSwapChain` returns `-18`, and the process dies about 9 ms later.

---

## Usage / troubleshooting

| Log line | Meaning |
|---|---|
| `[MGPU][R141n] DISK IDENTITY: <bytes> …` | the add-on actually loaded; check this first |
| `[MGPU][P9.0] … dxgi=10/24/28` | game output: 10=scRGB, 24=HDR10, 28=SDR |
| `[MGPU][R139b] src=ngx` / `[R78] scale=(1.000,1.000)` | vector lane is using the game's declared vectors |
| `[MGPU][R376] … copied …` / `[R376b] depth refusals by door` | depth-lane copies / per-door refusals |
| `[MGPU][R809c] DEPTH CARRY` / `[R811b] src=carried` | DF-11 depth carry active |
| `[MGPU][R141o] SignalAt=3 CONDITIONAL` | the game's own FG conditional door |
| `[MGPU][NRHDR] COLOUR BRIDGE ON … (NrHdrScrgb=auto)` | scRGB colour bridge active |
| `[MGPU][NRHDR] auto: format 24 … off` | fmt24 needs no bridge; auto off (normal) |
| `[MGPU][XFG] GATE 5/5 …` | XeSS-FG adapter/library/pipelines passed |
| `[MGPU][XFG] format 10 … handover NOT armed (XeFgFormatGate=auto)` | fmt10 + XeSS-FG safely refused; 1×, no crash |
| `[MGPU][XFG][HO] HANDOVER LIVE … fmt 24` | XeSS-FG took over on the HDR10 chain |
| `[MGPU][KCD2HDR] HDR10 quirk APPLIED` | the KCD2 one-byte quirk hit |
| `[MGPU][KCD2HDR] … not the expected build / 175-byte callback does not match` | KCD2 build mismatch; the game was left alone |
| `[MGPU][HDRD] RECORDING FAILED …` | FP16 readback/pitch problem; should not appear in this build |

**XeSS-FG first checks:** are `[XFG] GATE 1/5 … 5/5` all present; is `DcompOverlay=0`; does `[XFG][HO] HANDOVER LIVE` appear; `-18` / `0x24` is the composition-chain-no-HWND signature. **For scRGB games wanting FG:** check `[P9.0] dxgi=`. If it is 10 and the game has no HDR10 path, do not expect FG; `XeFgFormatGate=auto` only guarantees no crash and 1×. Do not patch `libxess_fg.dll`'s format check.

---

## Build

Windows, CMake and Visual Studio (MSVC, x64). ReShade headers are pinned by the build scripts through `VENDOR_LOCK.md`; Intel XeSS-FG SDK headers cannot be committed and must be placed in `third_party/xess_fg/`.

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release --target mgpu_bridge
```

Output: `build/mgpu_bridge.addon64`. Tested build identity:

```text
2,008,064 bytes
SHA-256 D6BF198778ADFB674B07E0A667E2DC1A0A482F2EDAAD52E0F0BD64AB77B92DAC
2026-12-05 13:04:16
```

`build/`, `ext/` and `third_party/xess_fg/*.h` are not committed (see `.gitignore`).

---

## Known limitations

- **HDR + XeSS-FG is HDR10-only.** This is the DLSS/XeSS developer-guide format contract, not a gate choice in this project.
- **scRGB linear HDR guarantees NR only.** For FG, find the game's own HDR10 path or give up HDR.
- KCD2's `Kcd2Hdr10=1` is valid only for `WHGame.dll` `0x6A350E20 / 0x05B2D000` with the matching 175-byte callback; a game update can invalidate it (it skips safely, it never hard-patches).
- The colour bridge only runs on the NRS path (`NRScale < 1`); the `NRScale=1` `nr16` path is not bridged.
- **XeSS-FG requires `DcompOverlay=0`.** `DcompOverlay=1` has no HWND; `InitFromSwapChain` returns `-18` and the process dies about 9 ms later. Exclusive fullscreen is not supported; use borderless.
- **6x is built but untested** (KCD2 caps at 30 fps; 30×6=180 > 165 Hz). `XeFGMaxInterp=5` is the baked ceiling; the panel switches 2x–6x.
- **4x/40 fps high-load switching drops frames.** It is a Present-budget problem (100% duty cycle), unsolved; 5x/30 fps has headroom. Do not market it as "smooth everywhere".
- The vector/depth lanes were measured only on PBZ, RE4 and KCD2; other titles need their own `[R63]`/`[R376]`/`[R78]` checks.
- `DepthTransport=3` needs the game's own DLSS table; RE4 has no DLSS, so it uses `DepthTransport=1` (output size).
- `FgCutReset` defaults to off; it only merges a title-declared Reset, it does not change the frame-number gap rule.
- R301 only handles cloned display adapters; a different GPU/driver still needs a fresh adapter check.
- HDR was tested only on KCD2 (SDR / scRGB / HDR10) and RE4 (HDR10).
- Research/experimental code, no commercial support; evaluate anti-cheat/online-game risk yourself.

---

## Docs, release, credits

- Full Chinese README: [`README.md`](README.md)
- Changelog: [`CHANGELOG.md`](CHANGELOG.md)
- HDR technical note (Chinese): [`docs/HDR_20261205_ZH.md`](docs/HDR_20261205_ZH.md)
- Depth-lane plan/ledger: [`docs/20261202_depth_lane_PLAN_ZH.md`](docs/20261202_depth_lane_PLAN_ZH.md), [`docs/20261202_depth_lane_LEDGER_ZH.md`](docs/20261202_depth_lane_LEDGER_ZH.md)
- R301 adapter selection: [`docs/R301_ADAPTER_SELECTION.md`](docs/R301_ADAPTER_SELECTION.md)
- Player key table: [`docs/CONTRIBUTED_KEYS.md`](docs/CONTRIBUTED_KEYS.md)
- Release: <https://github.com/NO1950/Neural-coprocessor/releases>

**Credits:** original project and 0.6.0 code by **Marcelo Guibout** (`maohgad-web/Neural-coprocessor`, MIT). XeSS-FG five-site unlock table referenced from Coldwood1026 / OptiScaler; DLSS-NR HDR colour bridge and HDR10 format boundary referenced from OptiScaler's DLSS-NR HDR work and the KCD2 HDR10 quirk (see `THIRD_PARTY.md` and source comments). This branch's vector/depth lanes, window/panel, XeSS-FG, HDR fixes, KCD2 quirk and Chinese/English docs: **NO1950**. Not affiliated with NVIDIA or Intel; DLSS and XeSS are trademarks of their owners.

MIT License, see [`LICENSE`](LICENSE).
