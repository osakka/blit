# Blit roadmap

Where Blit is, and what comes next, in order. Numbers like #111 are the
internal issue tracker's, not GitHub's. What already works is in
[features](features.md); the plans and restart notes from the 0.1 and 0.2
lines are kept in [history](history/roadmap-0.1-0.2.md).

## Where we are (0.3.161, 2027-01-01)

Blit is the display server under Hibr, released continuously through Hibr's
apt repository. Native KMS is the only way it presents, composed on the GPU
by default, or on the CPU. Terminals, pictures, keyboards, effects, and
programs and games in windows are in daily use on the owner's machine.

Since 0.3.137:

- **Glyph sets** (ADR 0245): any icon font installed as a set, for the
  machine or for one user, over HTTP or the frame channel (0.3.139-0.3.141);
  the emoji set by name (0.3.142); a font face per cell (ADR 0243 step 4,
  0.3.143).
- **Updates that look after themselves**: installing a working pair starts a
  crash-looped Blit (0.3.144); an upgrade that never comes up is put back by
  the update helper (0.3.147).
- **Speed and quiet**: one cell grid (ADR 0246) and a loop that sleeps until
  something is due (ADR 0247, 0.3.148); faster pictures on the CPU
  (0.3.150); only changed rows copied to the screen (0.3.151).
- **One table of routes**, held equal to the OpenAPI document, and the
  server's source divided by subject (ADR 0248, 0.3.149).
- **Looking without touching**: a second key for version and health only
  (ADR 0249, 0.3.153); `blit-report`, off by default (0.3.157).
- **Games**: clicks, pointer locks and coming back (0.3.154-0.3.156), tested
  with the real Hibr desktop (`hibr_games_gate`).
- **Releases by tag** (since 0.3.151), and gates that need no particular
  host (0.3.157).
- **Developed on Worca** (since 2027-01-01): a change is written, tested in a
  box of three quarters of a processor, reviewed and landed there. Releases
  stay by hand.

What each release before that brought is in [features](features.md) and the
[verification ledger](verification-status.md).

## Next, in order

### 1. The mouse in a game you come back to (#240)

Hibr forgot that a game had been played in when its player went to one of the
desktop's own windows or another workspace, and refused it the pointer until a
click. Repaired in Hibr 0.99.640; `hibr_games_gate` has the case. Open until
the owner has played with it: whether that was all of it.

### 2. Performance and smoothness

Measured, not guessed: the same workloads (dragging windows, wallpaper,
video, the browser, games) on the owner's machine, timed per output.

- High refresh rates, 120/240 Hz (#21).
- The 0.2 architecture tickets: retained GPU composition and movement
  acceptance (#125, #122), fair scheduling of input, PTYs, API and rendering
  (#134), per-frame latency tracing (#126), deterministic replay (#127),
  benchmarks against Kitty (#135).
- Solid window moves through Hibr using rectangle copy (#120): the counters
  shipped in 0.3.124 (`rectangle_copies`); a live solid drag is still to be
  measured.

### 3. Browser image sizing (#111)

Images in the browser pane must land on the cell rectangle they were given,
across font-size changes. Reproduce on the owner's machine first: it may
already be fixed.

### 4. Display robustness

- A display mode tried live on the owner's display (#60): built and gated
  on the mock in 0.3.125; Hibr's containment fix is in Hibr 0.99.553.
- Monitor hot-plug on real hardware (#100, #20): see "Waiting for hardware".
- A Blit restarting after an update once took more than 30 s to come back, in
  test boxes only and not reproduced (#239); the gate now records what the
  process was doing.

### 5. Text and glyphs

- Emoji sequences end to end in the terminal, not only in the raster
  (#110). `text_layout: "emoji"` already shapes them, opt-in, since 0.1.578.
- A refined selectable font with explicit coverage (#107).
- Glyph multiplexing (ADR 0243), what is left: the in-band `names`
  capability (a draft, `docs/protocols/glyph-sets.md`), glyphs over several
  cells with Kitty's text sizing (step 5, #213), and dropping the old icon
  range U+100000-U+100494.

### 6. Programs in windows (ADR 0228, ADR 0229)

- **Phase 2's milestone E** (#169): Steam and its games run; still to be
  measured is a Proton game at the display's full refresh rate.
- **Viewports from Hibr's side** (#159): Blit draws crops and scales and
  takes pixel-sized placements (0.3.127); Hibr's sub-window views follow.
- **A dropped file Firefox takes but doesn't open** (#161).
- **Phase 3: full screen** scanned out directly (#174).
- **HiDPI, what is left** (ADR 0242, #170): X's own scale (`WINDOW
  xscale`, XSETTINGS and `Xft.dpi`; X is told 1 today), the filtered
  (bilinear) shrink of a picture drawn smaller than its source, each
  display's physical size (`physical_mm`), and real programs seen at 150%
  and 200%.
- ADR 0229's remaining rows, each its own change: portals (#172), touch and
  tablets (#173).

### 7. Housekeeping

- One entry point exists (`tools/run-gates.sh`, ADR 0216); CI for it is
  still to come (#27). A GPU in the gate suite (#79): the GLES suites run on
  Mesa's software GL, a real GPU only through the opt-in
  `BLIT_GATE_LIVE_DMABUF`.
- `hibr-ime` is fetched from an internal host, so a public checkout cannot
  build Blit yet (#177).
- Joined Hibr displays keep running the old Hibr after an upgrade until they
  are restarted (#219).

### 8. Security defaults

Two findings of [the November 2026 security
review](security-review-2026-11.md) are open; every other one was fixed in
0.3.130-0.3.135.

- **SR-3** (#185): membership of the group `blit` reaches the update
  helper's socket, the staging directory and the API token.
- **SR-9** (#191), what is left: a new install answers its own machine alone
  since 0.3.159; the listener is still plain HTTP, no list of allowed
  commands is set by default, and a session request may set `LD_PRELOAD` and
  its like. An older install keeps its address (the
  [README](../README.md#who-can-reach-it) says how to close it).

## Waiting for hardware

These are built and tested; they need a device to confirm.

| What | Needs | Tracking |
| --- | --- | --- |
| Monitor plugged in or out while running | unplugging and replugging on the owner's machine (two displays since 0.3.126) | #100, #20 |
| 120/240 Hz output | a high-refresh monitor | #21 |
| Touchpad tap, tap-and-drag, typing guard | the HP Chromebook | — |
| Backlight brightness | a laptop panel | — |
| Gamepad dead zone and inversion | a gamepad | — |
