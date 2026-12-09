# The equations

What the bridge measures and proves about each frame on the second card, and what it corrects when the proof fails. Each input the game hands the model gets an equation the bridge can evaluate on your machine, so a fault I cannot reproduce here can still be found and handled there. 0.7.0 brings the first input under it, the motion vectors; depth and the other inputs follow in later releases, in this same document.

This page is written so the numbers in `ReShade.log` can be read.

## 1. The motion vectors (0.7.0)

Keys: `MVecValidate`, `MVecValidateGuard`, `MVecTailGuard`, `MVecValidateMotion`, `MVecValidateCsv`.

### Inputs

Three textures the bridge already holds on the second card for the current frame:

- `A` - the game frame before this one (luminance kept from the previous evaluate).
- `B` - this game frame.
- `v` - the motion vectors the game handed to DLSS for `B`, scaled to pixels of the vector texture.

Nothing is read from the game's memory. The check runs on copies that reached the bridge through DLSS or ReShade.

### The test per pixel

A motion vector says where the content at pixel `x` came from. If it is right, following it back into `A` explains `B` better than not moving:

```
e_stay(x)   = sum over the 3x3 box of | B - A | at x
e_follow(x) = sum over the 3x3 box of | B(x) - A(x + v(x)) |

followed  if  e_follow <= 0.7 * e_stay + eps          (eps: one 8-bit step over the box)
static    if  |v(x)| < 0.20 px                         (handed as an exact zero)
flat      if  e_stay < f and e_follow < f              (f: 1.5 steps; the picture cannot tell)
out       if  x + v(x) is outside the picture          (cannot be tested)
failed    if  e_follow > 2 * e_stay + eps              (a gross failure, marked at once)
          or a marginal failure twice in a row
```

The test runs on blocks of 2x2 pixels when the picture is at rest and 4x4 when it moves; each pixel keeps its own vector, the block carries the verdict. A failed pixel is zeroed only when the whole frame reads as at rest (mean `|v|` under 4 px). In motion the game's vector is handed as it is: a zero on a pixel that moved tells the model it stood still, and the model trails history onto it.

### The frame that is not this frame's

What produces the strobe or flicker at a stop after a fast camera move is a frame whose vectors belong to another frame: the frame before was still, and now every pixel moves, a tenth or more of them off-screen, while the picture itself did not change. The last part is what separates it from a real fast camera start, where the picture changes everywhere. "Did not change" is measured against the picture's own change when the camera is still - the floor:

```
floor = median of the mean e_stay over the last three still episodes (eight still frames or more each),
        never under one 8-bit step
signature = frame before still (>= 90 % static, under 1 px)
            and static < 1 %  and  off-screen >= 10 %
            and mean e_stay over the frame < 2.5 * floor
```

A frame that signs is handed the zero field whole - a still frame. The floor is measured on your machine and your title; it is not a number I chose. It needs eight still frames before anything can sign, which is why the check acts only after a second or two of standing still in gameplay.

### The guard on where the vectors are read

With `MVecBarrierSource=2` the bridge judges once whether the end-of-frame copy of the vectors equals the copy taken at the DLSS call, and if so uses the cheaper one. On Cyberpunk 2077 the two are equal while standing in a menu and differ at the first stop after a fast move. 0.7.0 counts only gameplay frames in that judgement, does not give the end-of-frame copy the verdict until frames after such a stop have been judged, and if the signature above fires while that copy carries, goes back to the DLSS-call copy at once. `MVecTailGuard=0` restores 0.6.0's judgement.

### The stand-down

On a title where following the handed vectors explains nothing in motion - most moving pixels fail, few are followed, over 90 evaluates with structure - the scale or the test does not fit that title, and the checked copy stands down to the game's vectors (`[R447] VALIDATION STOOD DOWN`). It judges again after 18000 evaluates, on a scale change and on a pass rebuild. `MVecValidateGuard=0` turns it off.

### The wave

Five numbers per evaluate describe how the picture behaves after a stop, read from the model's output `N` against the game's frame:

- `m`   - mean `|v|` over the frame, in pixels (clamped at 64).
- `r`   - evaluates since the camera stopped (`m` under `MVecValidateRest`, 0.50 px).
- `rho` - the model's own frame-to-frame change over the game's own change, on still pixels. 0 means the output is as steady as the game; 1 means it changes as much as the game does.
- `phi` - the share of still pixels whose change flips sign from one evaluate to the next. This is the sizzle meter: a steady output reads near 0.
- `beta` - the lift of the blacks: the model's output minus the game's on dark pixels, in 8-bit steps.

### The log line

`[R440] WAVE at game frame N, 300 evaluates ...` prints six times 300 evaluates apart, then every 1800. It carries: the shares (static, followed, zeroed, out, flat), the length histogram (over 8, 64, 512 px), `m`, how much better following explained than staying on the followed and on the zeroed pixels, how many frames signed and how many were handed the zero field whole, the stops after a fast move, whether the stand-down fired, the grid used, the floor, and `rho`/`phi`/`beta` by evaluates since the stop. On a title with no DLSS of its own the rest bins print `-`; the shares and the floor still read. `MVecValidateCsv=1` writes the same per evaluate to `mgpu\mgpu_wave_*.csv`.

### What it does not do

- It cannot recover a right vector the game never handed; it can only hand zero where zero is right.
- It cannot tell a wrong vector from a right one where the picture is flat.
- A frame can be judged only on its own evidence. A garbage frame and a real fast start that both leave the picture barely changed are told apart by the floor; a few single frames per minute of stops still get through on Cyberpunk 2077 with path tracing. The next step is a measure of the vector field's coherence, not another threshold.
- On Skyrim Special Edition the vectors the bridge finds through the tap do not describe the motion in either unit; the check stands down there, and the picture is 0.6.0's.
