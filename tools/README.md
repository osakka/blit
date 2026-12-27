# Development and verification tools

The files in this directory are not the Blit runtime and are not required to
run an installed server. They are reproducible developer tooling:

- `tools/build-tcc.sh` builds every target (server, update helper, Hibr
  adapter, compositor); `tools/build-flags.sh` finds the system's libraries
  through `pkg-config` (ADR 0230); `tools/tcc-link.sh` is the one link step
  (ADR 0238).
- `tools/run-gates.sh` runs the gate suites ([development
  workflow](../docs/development-workflow.md)).
- `tools/run-gates-boxed.sh` builds everything and runs every suite in a
  sealed box with no network, on any host; `tools/fill-box-stock.sh` fetches
  beforehand what it needs, and `tools/box-probe.py` says in two seconds
  whether a box can run it.
- `tools/build-env/` is the Debian 13 podman environment releases are built
  in; `tools/release/` builds a release (`build-release.sh`), writes its
  manifest (`generate-manifest.sh`), records the gate runs
  (`record-gates.sh`), makes a release key (`keygen`) and signs a release
  (`sign-release.sh`, through `blit-sign.c`, Ed25519 with the pinned
  Monocypher); `tools/deploy/update-live.sh` updates a running Blit through
  its API with the release's signature, checks the box after, and with
  `--rollback-to` reinstalls the previous release when that check fails.
- `tools/fonts/` builds the icon font, the font registry's header
  (`build-font-registry.py`, from `assets/fonts/fonts.source.json`) and the
  font reference; `tools/build-hibr-font.py` builds Hibr's glyph font.
- `tools/probes/` contains QEMU init scripts, staging helpers, input emitters,
  and small protocol probes used by the acceptance gates.
- `tools/tests/` contains repeatable contract and network tests.
- `packaging/build-deb.sh` is a build-time packaging script.
- `tools/diagnostics/http.sh` is the shared authenticated read-only transport
  for live captures. `capture-live.sh` is the canonical evidence collector;
  the experience, troubleshooting, pointer, and input tools use its transport
  rather than carrying separate token handling.
- `tools/diagnostics/validate-capture.py` is the completeness check for the
  canonical bundle; it verifies JSON, completion metadata, and screenshot
  capture headers.

The installed runtime is the TCC-built `blit-server` binary, exposed as
`/usr/bin/blit`. Hibr owns desktop lifecycle. Blit installs and runs only
small Hibr-script launchers (`/usr/share/blit/hibr`, see
[`hibr/README.md`](../hibr/README.md)); Hibr's own commands do the rest.

The optional `hibr/console-blit.so` provider is a C module for Hibr programs
that explicitly load the provider. It is separate from desktop orchestration.

`host_login_policy.rb` verifies API-owned login startup configuration on the
physical host. It requires `BLIT_AUTH_TOKEN` and explicit `BLIT_LOGIN_PANE`;
`BLIT_LIVE` selects the API URL. It saves through revision-checked settings,
and only restarts when `BLIT_ALLOW_RESTART=1` is explicitly provided. That
restart is disruptive: use a disposable/login-screen state, not an active
desktop. The probe verifies a new login child, clean saved policy, unchanged
geometry/backend/font and one login terminal; it does not authenticate or
start joins. `BLIT_EVIDENCE_DIR` selects its credential-free JSON evidence.

- `wake-and-capture.sh` is the bounded live login-manager diagnostic. It
  records before/after state and screenshots, injects one one-pixel pointer
  motion by default or one complete pointer click when explicitly passed
  `click`, and reports whether a surface or screenshot changed. It does not
  create sessions, send keys, or modify Hibr.

`host_motion_agreement.rb` is the live counterpart to the local
motion-trail gate. It creates a bounded static API surface, moves a known
block through it, and compares only coherent capture revisions. It cleans
up its own session and is not a Hibr desktop test.

`host_kitty_composition.rb` is the live direct-KMS graphics boundary probe. It
creates a bounded API surface, paints a known cell background, emits a known
2x2 RGB Kitty image from the child PTY, captures exact image and surrounding
cell pixels, emits the Kitty image delete, and verifies that the old image
pixels return to the cell background. It is not a Hibr desktop or physical
input test. Both live probes discover the output and pane geometry from
`/v1/topology`; direct-KMS screenshots are decoded from their advertised BMP
bit depth.

`host_grid_font_edges.rb` checks complete edge cells and 19 glyph cells against
the generated font bitmap, including a bold diamond in the last column. It
requires a free pane and the canonical 8x16 font; it never overwrites the
desktop. Set `BLIT_AUTH_TOKEN`, optionally `BLIT_LIVE`/`BLIT_EVIDENCE_DIR`.
Its run on the DRM mock checks 21 cells / 2688 pixels; physical-host
acceptance must run independently after deployment.

`host_render_agreement.rb` now compares revision-matched blank and solid/half
block cell colours against scanout pixels. It refuses retained-graphics
surfaces and excludes unsupported styles, visible terminal cursor and a
bounded software-pointer neighbourhood. Those exclusions are not acceptance
claims. Run it as `host_render_agreement.rb HOST:PORT [TOKEN] [SURFACE] [ATTEMPTS]`:
the token is the second argument, and `BLIT_AUTH_TOKEN` is used only when it
is omitted, so a surface needs the token before it. A moving revision or changing
pointer state across capture discards the sample; it is not reported as a
renderer failure. Pointer exclusions are refreshed for every attempt.

`host_utf8_stream.rb` reproduces issue #94 using a real PTY: a split UTF-8
lead followed by a shell write larger than 4 KiB must retain its half block,
4000 text cells and final ANSI-positioned marker. It requires a free pane,
restores original focus, and removes only its own temporary session. Run with
`BLIT_AUTH_TOKEN` set; optionally set `BLIT_LIVE` and `BLIT_EVIDENCE_DIR`.

`host_damage_union.rb` reproduces issue #89 through the live API, writing the
bottom-right cell before the top-left cell and verifying both reached scanout.
It also checks exact upper/lower half-block foreground/background colors.

`host_pty_pointer_stress.rb` runs a genuine PTY animation alongside pointer
traffic, waits for its final frame, checks every visible blank cell pixel, and
compares completed flips with DRM vblank sequences during the active workload.
It restores focus/pointer and deletes only its temporary shell session. A free
pane is required; it does not start Hibr or change backend/topology.

```sh
export BLIT_LIVE=http://HOST:8080
export BLIT_AUTH_TOKEN='<API token>'
ruby tools/probes/host_damage_union.rb
BLIT_REQUIRE_REFRESH=1 BLIT_STRESS_FRAMES=6000 \
  BLIT_EVIDENCE_DIR=diagnostics/pty-pointer-soak \
  ruby tools/probes/host_pty_pointer_stress.rb
```

For direct KMS, refresh acceptance requires two distinct active clock samples
and **zero skipped vblanks**, independently of nominal mode rounding or clock
variation. Evidence includes the final BMP/state, runtime samples, render and
vblank traces, and a machine-readable scanout verdict. Pixel and refresh checks
are separate. These are renderer tests, not authenticated Hibr desktop tests.
