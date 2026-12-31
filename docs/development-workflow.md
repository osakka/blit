# Blit development workflow

This is the operating procedure for every implementation cycle. It keeps the
repository, the running server, and the evidence about them aligned.

## Before changing code

1. Read the relevant schema, architecture note, ADR, and current verification
   entry before editing.
2. Check `git status --short --branch`. Existing untracked logs, screenshots,
   packages, and user files are preserved; they are never swept into a commit
   accidentally.
3. State the invariant being changed and the exact evidence that will prove it.
4. If the change affects a public API, protocol, renderer boundary, terminal
   semantics, display topology, dependency, security policy, or another
   subsystem, write or update an ADR before implementation. Record options,
   decision, consequences, migration, and rejected alternatives.

Small defect fixes may proceed without a new ADR when they preserve an existing
decision. They still require a test and an evidence update.

## One cycle, one source of truth

Each cycle has one narrow change set: change the canonical implementation or
schema; add a regression test; update normative documentation and the
verification ledger; build with TCC; run the relevant gates; inspect captures
and diagnostics; and clean up temporary processes and resources.

Adapters, packages, screenshots, generated bindings, and staging trees are
derived artifacts. They must not become a second implementation or an
undocumented source of behavior. Hibr remains an external dependency: Blit
tests its released executable and modules but does not modify the Hibr tree.
The adapter build must name the exact Hibr checkout whose `HIBR_VER` matches
`packaging/HIBR_VERSION`; a newer development checkout is a deliberate QEMU
fixture input, not a valid package build target.

## Commit and push cadence

### Public publication links

The public repository is `https://github.com/osakka/blit`. Use relative paths
for files within the repository and GitHub `blob/main` or `tree/main` links
when publishing externally. Internal Gitea remains the engineering origin
and backlog: since 2026-11-22 it is `git.uk.home.arpa`, organisation
`itdlabs` (`git.home.arpa` names the same host), with one branch, `main`,
mirrored to GitHub. Forge credentials live outside every checkout and
are never written into one. Do not replace the configured remote or create a
parallel push workflow for a documentation-link change. Verify the public GitHub branch
contains the intended commit before claiming publication. Internal issue
numbers are not automatically GitHub issue numbers: preserve their internal
identity rather than fabricating public issue links. Internal browser-route
failures do not establish failure of the public GitHub documentation.

### Completed-cycle commits

Every completed cycle ends with `git diff --check`, an intentional-file review,
a focused commit, `git push origin main`, and a final branch-status check. The
commit contains the implementation, tests, ADR/documentation changes, and the
evidence needed to understand the result. Do not make a “code now, docs later”
commit or push a package whose binary was not built from that commit. A
generated package may remain untracked locally, but its version, SHA-256, and
build commit belong in the handoff or verification ledger.

A failed cycle is also recorded: commit only a useful, coherent diagnostic or
test improvement, explain the failure, and do not claim the feature passed.
Never amend or rewrite pushed history to hide a failed experiment.

The commit message should identify the boundary changed and the evidence
updated, for example `document API lifecycle and release evidence`. Before
push, inspect the staged file list and confirm that it contains no package,
screenshot, log, QEMU image, token, or unrelated Hibr checkout. After push,
record the commit ID in the release manifest or evidence ledger before making
the next runtime claim.

## Reconcile and retire completed branches

`main` is the canonical integration branch. A temporary maintenance branch may
isolate a released runtime from pending feature work, but its complete tip,
including release/documentation follow-ups, must be reconciled back into main.
Copying/cherry-picking equivalent changes does not by itself reconcile ancestry.

Before merging, fetch the remote, inspect both worktrees (including ignored
build/evidence files), compare unique commits and actual content, and identify
changes already integrated. Merge the reviewed tip without rewriting history.
Resolve overlapping evidence by preserving one historical record and all newer
results, not by duplicating sections or downgrading current source/manifests.
If only history/docs differ, assert production-path tree identity and rebuild
to verify unchanged binary hashes; run the relevant regression gates anyway.

After verification, push main and retire only the exact merged branch tip.
Use an explicit expected remote revision when deleting the remote branch so a
concurrent update cannot be discarded. Preserve historical ignored artifacts:
detach their worktree at the integrated historical commit rather than forcing
its removal. Update the tracking issue and restart-point documentation. A
retained historical build snapshot is not an active development/config owner.

## Required gates

Raster-blending changes require `ruby tools/tests/raster_blend_gate.rb` and
normal font/backend composition gates. The standalone gate exhausts production
channel/alpha arithmetic against a frozen test-only oracle and checks TCC
instruction work. `--benchmark` reports same-process CPU medians, not live FPS;
`--observe` disables the division-count requirement and is not performance
acceptance (ADR 0179).

Image-ingestion changes require `ruby tools/tests/graphics_ingestion_gate.rb`.
It instruments the production decoder, not a parallel decoder. `--observe`
disables the performance assertions and must never be reported as a passing
performance gate (ADR 0178).

Graphics damage changes require
`ruby tools/tests/graphics_placement_damage_gate.rb`, a standalone C probe
(the backend does not apply; `renderer-gles` leaves it out). It compares production incremental
composition against full-redraw pixels; counts or screenshots alone are
insufficient. Preserve held/deferred snapshot acknowledgement and
unknown-caller fallback (ADR 0177).

The `font` suite also runs the production cache workload
(`ruby tools/probes/font_cache_workload.rb --check`), and `timing` verifies
the read-only baseline sampler's units, counter-reset rejection and
backend-change rejection. Report cache work separately from live frame
latency. Keep source/font identities and workload conditions with the result;
never promote an idle API sample into a Kitty comparison.

Use the narrowest suite that proves the change, then `all` before handoff.
What each suite holds (`tools/run-gates.sh` is the authority; each suite is
a function there, `suite_<name>`, listing its gates):

- **schema** -- the API schema and its conformance, the observation and
  stream replay contracts, authentication of every route and the
  diagnostics, the runner's own and the gate environment's tests, the
  package's entrypoint policy, and `documentation_gate.rb` (environment
  variables in `blit(8)`, manual-page formatting, relative links);
- **terminal** -- `terminal_conformance.rb` (with the running server's
  version, XTVERSION), rectangle copy, the Kitty keyboard protocol, session
  lifecycle, write and resize, layout reassertion, ingestion and the child
  environment;
- **font** -- glyph coverage, the glyph stack, icons and their catalogue,
  Arabic, emoji, Nerd and Powerline, Spleen, hinting, the font reference and
  the cache workload;
- **renderer** -- native KMS pixels on the DRM mock: damage, the pointer,
  pictures, effects, displays and their settings, keyboards and pointers,
  audio, the login policy, Arabizi, the session limit, the performance panel;
- **renderer-gles** -- the renderer gates the compositor can change, on
  GLES (Mesa's software GL);
- **hibr** -- singleton ownership and fail-closed resume, joins and
  auxiliary displays, the console adapter, and programs in windows: the
  compositor and Xwayland gates, a game played through the installed Hibr's
  desktop with both (`hibr_games_gate`, from Hibr 0.99.634), the frame channel (descriptors, dmabuf,
  input routes, the keymap) and picture memory;
- **lifecycle** -- restart, shutdown and its key, supervised updates and
  restart after an update, the login manager and identity, the service
  boundary, fault traces, and the deploy script's smoke reading;
- **packaging** -- the `.deb` artifact (allowlist, embedded version,
  install and service checks, checksums, ELF hardening) and the split
  update upload; `update_pair_gate.sh` and `rollback_recovery_gate.sh` run
  in the release build instead (`tools/release/build-release.sh`), as root
  in the build environment;
- **timing** -- measured cadence, frame rate, the bounded PTY soak, the
  baseline sampler, and, with `BLIT_GATE_LIVE`, the live-host gates;
- **root** -- the nine gates of the suites above that run Blit as root, and no
  others, for a run as root beside `all` as a user.

`tools/run-gates-boxed.sh` is all of it in a sealed test box, from one command
that starts as root (of a user namespace, if the box is one; no `sudo`, no
network, no git history): with what `tools/fill-box-stock.sh` fetched beforehand
(`BLIT_STOCK`), it builds, runs `all` and `renderer-gles` as an account without
rights and `root` as root, and has one exit status. A gate left out for want
of root or systemd fails it. `/` and `/tmp` must be
root's there, or `/tmp` is replaced: Blit keeps glyphs and keys only under
directories that are root's.

A box of three quarters of a processor and 2.5 GB is enough. `all` took 42
minutes there with one gate at a time, 35 with `BLIT_GATE_JOBS=2` and 30 with
4 (2026-12-31): some gates only wait, and those that a clock judges run alone
in any case. It computes for 18.

`WORCA_CHANGED`, when set, names a file with the paths a change touches, one a
line. A change to documents alone then runs `schema` and the package's gates
in about three minutes; one to the fonts and their guides `font`, `schema`,
`renderer-gles` and the package's. The last line is then
`RUN_GATES_BOXED_PART_PASS`, and the file `WORCA_LEFT_OUT` names says what was
left out. That answers a writer sooner and is never enough to land or to
release; any other path, or no list, runs everything.

A TCC build is not a gate: the runner never builds, and stops if the binary
is missing. A performance claim needs diagnostics, measured intervals,
CPU/RSS and a bounded workload, not a subjective "feels faster".

For font/catalogue asset changes, regenerate `docs/fonts` with
`tools/fonts/build-reference.py` in the existing pinned fontTools 4.60.1
environment, then run its `--check` mode and
`ruby tools/tests/font_reference_gate.rb`. This documentation gate is included
in the font suite and uses no display. Tables and coverage inventories are
derived from canonical assets; never repair a glyph mapping by editing the
generated reference. A documentation-only change needs these focused checks,
asset identity and link checks, not a live renderer restart.

`tools/run-gates.sh` is that list, executable: the narrowest run is one suite
and the pre-handoff run is `all`:

```sh
tools/run-gates.sh terminal          # the narrowest gate for a terminal change
tools/run-gates.sh all               # before handoff
BLIT_GATE_BACKEND=gles tools/run-gates.sh renderer   # on the GLES compositor
BLIT_GATE_PACKAGE=blit_X.Y.Z-1_amd64.deb tools/run-gates.sh packaging
BLIT_GATE_LIVE=http://HOST:8080 tools/run-gates.sh timing
```

Prefer it over invoking a gate directly. `packaging` is a suite of its own,
skipped unless `BLIT_GATE_PACKAGE` names a `.deb`.

The runner is measured, bounded and parallel (ADR 0216):

| Variable | Effect |
|---|---|
| `BLIT_GATE_JOBS` | Gates run at once; default `min(4, nproc/2)`. `1` is the plain serial run. |
| `BLIT_GATE_TIMEOUT` | Seconds one gate may take; default 300, with more for the few gates that wait on purpose. A gate over it is killed with its server and reported `FAIL ... TIMEOUT`; it is never retried. |
| `BLIT_GATE_PORT_OFFSET` | Added to every fixed gate port. Parallel workers add a stride of 1000 each. Give each checkout or agent running gates at the same time its own offset: 0, 4000, 8000 (the runner refuses offsets that reach the ephemeral port range). |
| `BLIT_HIBR_ROOT` | The pinned Hibr checkout the adapter gates build against; default `/tmp/hibr-<packaging/HIBR_VERSION>` when that exists, else those gates skip. |
| `BLIT_GATE_LIVE_DMABUF` | A live host whose GPU imports dmabufs (with `BLIT_AUTH_TOKEN`); enables `frame_dmabuf_live_gate.sh` in the hibr suite (ADR 0223). |
| `BLIT_GATE_SERVER_ENV` | `NAME=value` words given to every gate server, e.g. `BLIT_GATE_SERVER_ENV='BLIT_FOO=1'`. The one way to give gate servers a variable on purpose; a gate's own settings still win. |

Every gate runs with the run's own `TMPDIR`, inside the runner's scratch
directory, so what a gate leaves there -- its temporary directories, its
servers' Hibr log directories, the DRM mock -- goes when the run ends, passed,
failed or cancelled; a new gate makes its scratch with `mktemp`,
`Dir.mktmpdir` or `tempfile` and never names `/tmp` itself. A failing gate's
whole output is kept in `build/gate-failures/` (`BLIT_GATE_FAILURE_DIR`).

Gate servers are sealed from the host they run on. Every gate starts
blit-server (and blit-compositor) through one helper per language --
`gate_spawn`/`gate_sudo_argv` in `tools/tests/gate_env.rb`,
`server_env`/`process_env` in `tools/tests/gate_env.py`, `$GATE_SERVER_ENV` from
`tools/tests/gate_env.sh` -- with the same rule: the caller's environment minus
every `BLIT_*`, `HIBR_*` and `LISTEN_*` variable, `WAYLAND_DISPLAY`,
`WAYLAND_SOCKET` and `NOTIFY_SOCKET`; then `BLIT_INPUT_ROOT` set to an empty
directory, so no real `/dev/input` device is opened; then the
`BLIT_GATE_SERVER_ENV` words; then what the gate sets. Running the gates from
inside a Blit session therefore changes nothing, and `gate_env_gate.rb` proves
it with a polluted environment. A new gate that starts a server uses the
helper; it never spawns one with the inherited environment.

Gates that depend on a quiet machine (cadence, frame rate, "saved within N
ms", the soak, update/restart timing) are marked `run_serial_gate`: with
`BLIT_GATE_JOBS` above 1 they run alone, after every parallel gate, in the
order they are listed; with 1 every gate runs in suite order anyway. A gate that fails only under parallel load is a bug in the
gate or the server, or belongs in that lane; it is not retried.

Every PASS and FAIL line ends with the gate's wall time (a SKIP line has none). The run ends with the 20
slowest gates and the time per suite, then the unchanged `RUN_GATES_PASS` or
`RUN_GATES_FAIL` line. "Time per suite" and "gate time" are sums over gates, so
with several jobs they exceed the `wall` time. Look at the slowest gates first:
a gate that is slow because it sleeps for a production period is a candidate for
a test-mode knob, not for a retry or a bigger timeout.

`all` includes every other suite, `font` among them: do not run `font` as well.
The release recipe below records three runs: `all`, the `renderer` suite
(native), and `renderer-gles`, the renderer suite on GLES without the gates
the compositor cannot change (their own C probes, the CPU-path hotplug
gates; `all` still runs every one of them). The full GLES pass of every
renderer gate is the second line here, for compositor work:

```sh
tools/run-gates.sh all
BLIT_GATE_BACKEND=gles tools/run-gates.sh renderer   # the full GLES pass
tools/run-gates.sh renderer-gles                     # the sensitive subset
```

Every gate runs against native KMS on the DRM mock (ADR 0184).
`BLIT_GATE_BACKEND=gles` runs the same suites through the GLES compositor on
Mesa's surfaceless platform, reading each frame back. It needs working EGL/GLES
libraries; record its result alongside the native run for compositor changes.
It proves GL composition on software GL, not GPU scanout or physical
refresh-rate performance.

The gates do not share one calling
convention: some take `BLIT_TEST_SERVER`, some `BLIT_GATE_SERVER`, some
`BLIT_GATE_PORT`, some a positional argument; `terminal_conformance.rb` and
`terminal_soak_gate.rb` assert against a server the caller must start; and
`http_fragmentation_gate.rb` and `http_backpressure_gate.rb` are sub-gates
that `network_auth_gate.sh` invokes with its own port, so running either
standalone reports a failure that is not one. The runner owns those details.
A gate that needs QEMU, physical hardware, a package, or a live host is
skipped with that reason rather than counted as a pass or a failure.

QEMU is the repeatable multi-display oracle, and the runner never implies it:
run `BLIT_QEMU_KERNEL=<a VKMS bzImage> tools/tests/qemu_hibr_lifecycle_gate.sh
INITRAMFS` explicitly (without them it exits 77; `tools/qemu/build-fixture.sh`
and `tools/qemu/build-initramfs.sh` build both, see [KMS testing](testing-kms.md)). A physical host is
evidence for that host and its current hardware only; it cannot prove untested
monitor counts, refresh modes, GPUs, or input devices.

## What a green suite does not mean

`RUN_GATES_PASS pass=N skip=M fail=0` means the behaviour the suite can reach
is correct. It is not a statement about the behaviour it cannot reach, and the
distance between those two has cost this project multiple releases. The known
blind spots, so that a green run is read for what it is:

**Compositor coverage depends on the selected backend.** Gates once ran only
against a software renderer in a container without a GPU, while the physical
path used GLES. An optimisation that assumed render-target persistence
produced a visible screensaver trail that survived two "fixed" claims; five
reproductions passed because all five ran in software. See ADRs
[0070](adr/0070-the-scene-cache-needs-a-backend-that-preserves-render-targets.md)/0099 and
issue 79. Run compositor changes on both `native` and `gles`; physical GPU
timing still requires host acceptance.

**A gate that cannot fail is not evidence.** Every gate should be run once
against the reverted change and observed to fail; a gate added alongside a fix
and never seen red proves only that it is consistent with the fix.
`deferred_damage_gate.rb` has no teeth and its header says so and why —
that is the minimum honest treatment, not a precedent to copy.
`evdev_char_gate.c` asserts all 26 letters rather than a sample for this
reason: the arithmetic it replaced was correct for exactly one letter, so a
spot check would have passed against the bug.

**The fixtures are not the devices.** A fabricated evdev node is a regular
file, so it is never opened as a keyboard and `state.open` stays false — the
hotplug gate exercises the device table but not the poll set, which had to be
measured on the host directly. Fabricated nodes also cannot reproduce a USB
hub that resets 66 times.

**The deployment path is partly unexercised.** The default run drives the
KMS code against the DRM mock, not a real card. `physical_multi_display_gate.rb`
and `screenshot_nonblocking_gate.sh` run only with `BLIT_GATE_LIVE` (otherwise
they are skips; an installed host also needs `BLIT_AUTH_TOKEN`, which both
send as a bearer token), and the QEMU oracle only when invoked.
`tools/probes/host_cell_pixel_agreement.rb`, which states the
cells-versus-pixels invariant, is run by no automated path at all.
Unprivileged-profile access to backlight and control devices is unmeasured.
A skip that is never taken is indistinguishable from a test that does not
exist.

**The external boundary is the thinnest-covered and the most load-bearing.**
`console-blit` is Blit-owned code compiled against external Hibr headers and
loaded into an external process. Two of four consecutive releases fixed
defects there — a key *release* translated into a keystroke, and
`'a' + code - KEY_A`, which assumes evdev numbers letters alphabetically when
it numbers them by QWERTY row. Both were invisible to a green suite, because
a plain terminal session goes through Blit's own correct keycode table and a
desktop does not. ADRs 0068 and 0069 and issue #81.

**A desktop's behaviour is not Blit's behaviour.** An owned surface takes
input from the event stream rather than the PTY (ADR 0057), so "keys not
delivered" is the expected reading for a desktop and not a fault. A pointer
click reaches Hibr only once the owner enables mouse reporting; a Blit-hosted
desktop that never sends `console mouse <mode>` cannot be clicked no matter
how correct Blit's `pointer_button` events are. Blit publishing an event and
the desktop acting on it are separate claims requiring separate evidence.

The general rule behind all of these: **the gate environment is not the
deployment environment**, and a fault that lives in the difference is one a
green suite will report as absent. When the machine and the suite disagree,
the machine is right.

## Evidence and claims

The verification ledger records the source commit, TCC version, package,
Hibr, kernel/QEMU fixture, command, result, and known limitations. “Implemented”
means source and focused tests pass; “validated” means the matching runtime
artifact passed the relevant end-to-end gate. Screenshots supplement API/state
assertions; neither substitutes for the other.

A release runs these steps in order. The gates need no particular host: any
box that can run `tools/run-gates-boxed.sh` will do, and `tools/box-probe.py`
says in two seconds whether one can. The packages are built in the Debian 13
build environment (`tools/build-env/`), which needs the exact pinned Hibr
checkout inside this checkout; omitting it fails closed.

The host is shared with other projects' suites, which take turns through
one shared suite lock (a `flock` on a lock file the sharing sessions agree
on). Hold it only while the three suites run, with a timeout matched to
the job (the three take about 40 minutes), and say how long it will be
held; build outside it -- `tools/build-tcc.sh` before, `build-release.sh`'s
podman packaging after. Small targeted runs go beside it at `nice -n 19`
without the lock, and a gate that fails under that load is run again alone
before it is believed. A fix after a full run still means all three suites
again at the new commit: `record-gates.sh` takes only whole suites at the
shipped commit. `build-release.sh` rebuilds `build/blit/` inside the
environment, so after it the host's binaries are built again before any
host gate:

**A release is a tag** (since 0.3.151). `packaging/VERSION` is raised in a
commit; that commit passes `tools/run-gates-boxed.sh` and then the release
checks, `tools/release/build-release.sh OUTDIR`, which builds and signs a pair
that is only tested, not published. The commit is pushed, and the annotated
tag `vX.Y.Z` on it; its message says what passed. The apt repository's builder
builds `packaging/build`'s packages from the tag, checks them with
`packaging/check` and publishes them. A version is out when the public
address serves it. A release that changes only glyphs (artwork, catalogue,
their gates and documents; nothing under `src/`) runs `font`, `schema`,
`renderer-gles` and the release checks instead of the whole set, and its tag
says so. `releases/` has the records of releases up to 0.3.151; the
manifest `build-release.sh` still writes is for its own checks and is not
committed.

What follows is for updating a box directly from a pair built here, which
`update-live.sh` checks against that manifest:

```sh
hibr=build/hibr-$(sed -n '1p' packaging/HIBR_VERSION)   # inside the checkout
out=build/rel-X.Y.Z    # an OUTDIR of its own for each release (below)
prev=build/rel-W       # the previous release's, kept until this one is verified
git commit packaging/VERSION   # the version first: the gates test the commit that ships
tools/build-tcc.sh
tools/build-tcc.sh build/blit/blit-update-helper helper
tools/build-tcc.sh build/blit/blit-compositor compositor
BLIT_HIBR_ROOT=$hibr tools/run-gates.sh all >build/gates-all.txt
tools/run-gates.sh renderer-gles >build/gates-renderer-gles.txt
BLIT_HIBR_ROOT=$hibr tools/release/build-release.sh $out   # signs last: see "Release signing"
tools/release/record-gates.sh releases/X.Y.Z.yaml build/gates-*.txt
tools/release/generate-manifest.sh --check $out/blit_X.Y.Z-1_amd64.deb releases/X.Y.Z.yaml
tools/deploy/update-live.sh --rollback-to $prev/blit_W-1_amd64.deb HOST $out/blit_X.Y.Z-1_amd64.deb
git push origin main   # the forge holds main, current after every release
```

`update-live.sh` sends `$out/blit-release_X.Y.Z-1_amd64.sig` beside the
packages. Every release since 0.3.135 has been deployed this way.

`--rollback-to <previous OUTDIR>/blit_W-1_amd64.deb` names the release
the box runs now, with its compositor, its own `.sig` and its manifest, all
checked before anything is sent (it must be 0.3.133 or later, and the box
must be running it); when the smoke check after the update fails, it
installs that release again and checks the box against the state before
the update. Exit status: 0 installed and the smoke check passed; 1 the
update failed; 2 refused before anything was sent; 3 the smoke check failed
and the previous release is back and passes it; 4 the rollback failed too
(the runbook in the [security review](security-review-2026-11.md)).
Whether every deploy must name it is the owner's call. The previous release's `.sig` is beside its packages only
when each release is built into an OUTDIR of its own (`build-release.sh`
clears its OUTDIR's `.deb` and `.sig` files first, so a shared
`build/release` keeps only the newest); `tools/release/sign-release.sh`
signs a copy of the packages again. Without the option a failed smoke
check leaves the new release installed and prints the state to roll back
to (`BLIT_SMOKE_BASELINE`).

`build-release.sh` builds the binaries, runs `compositor_gate` and
`xwayland_gate`, writes the packages, generates `releases/X.Y.Z.yaml`, runs
the packaging suite on the package, `update_pair_gate.sh` (a real
`dpkg --install` of the pair, as root in the environment) and
`rollback_recovery_gate.sh` (rollback and recovery, rehearsed the same way;
see the [security review](security-review-2026-11.md)), and stops at the
first failure; when all have passed it signs the release (below). The packages are then published to Hibr's apt repository
with the hibr-apt repository's `publish.sh`, given each `.deb`.

`packaging/build-deb.sh` writes two packages to the output directory:
`blit_X.Y.Z-1_amd64.deb` and `blit-compositor_X.Y.Z-1_amd64.deb`
([ADR 0228](adr/0228-blit-is-the-compositor-for-programs.md),
[ADR 0232](adr/0232-an-update-installs-blit-and-its-compositor-together.md)).
`blit-font-sources`, the FreeMono source archive behind the retired Blit
Arabic Modern, is no longer built
([ADR 0243](adr/0243-glyph-multiplexing.md)).
The manifest generator, the artifact gate and `update-live.sh` take the main
package, with `blit-compositor` of the same version beside it; both are
recorded and checked. The documentation is installed once, under
`/usr/share/doc/blit/docs`. The hibr-apt repository should keep the old
`blit-font-sources_20120503-1_all.deb` for as long as it serves a `blit`
of 0.3.130 or earlier, the GPL source of that release's Arabic font.

### Built by the packaging service

`packaging/build deb OUT` builds the same two packages the way
hibr-distributor's builder asks (docs/packaging-build.md in
itdlabs/hibr-distributor): from a fresh clone, as an ordinary user, with no
network, on Debian 13 (Debian 12's wayland-protocols is older than the
compositor needs). Its first lines name what it needs; `packaging_build_gate`
holds them equal to `HIBR_VERSION`, `IME_VERSION` and
`tools/build-env/packages`. `packaging/check` is what the service runs on the
installed packages before it publishes them.

The service builds from the tag, with a revision of its own (`1~deb13`), so
its packages are not the bytes `build-release.sh` gates and signs: they reach
hosts through apt, under the repository's signature, and Blit's own update API
refuses them without a `.sig`. Because a tag is what publishes, a version is
tagged only after its gates have passed on that commit. Never publish both
builds of one version.

### Release signing

Hosts install only a signed release through the API (security review SR-2,
[ADR 0232](adr/0232-an-update-installs-blit-and-its-compositor-together.md)):
the update helper verifies an Ed25519 signature over each package's
`Version` and SHA-256 against the public keys the installed `blit` holds
(`/usr/lib/blit/release-keys`, from `packaging/release-keys/*.pub`).

- **The key.** Made once, by the owner, on the release host:
  `tools/release/keygen blit-release-1`. It writes the secret half to
  `~/.config/blit-release/ed25519.secret` (directory 0700, file 0600; set
  `BLIT_RELEASE_KEY` for another path, never inside a checkout) and the
  public half to `packaging/release-keys/blit-release-1.pub`, which is
  committed. It refuses to overwrite either. Keep an offline copy of the
  secret: without it no release can be signed that today's hosts take, and
  they then take updates only from root's own `dpkg`.
  `packaging/build-deb.sh` builds no package without a public key.
- **Signing.** `build-release.sh` checks the key first
  (`tools/release/sign-release.sh --check`: present, the caller's, 0600,
  outside the checkout, its public half in `packaging/release-keys`), and,
  after every gate has passed, signs on the host -- the key never enters
  the build environment -- writing `blit-release_X.Y.Z-1_amd64.sig` beside
  the packages and checking it verifies under the repository's keys and the
  ones the package installs. `tools/release/sign-release.sh BLIT_DEB` does
  the same by hand. `update-live.sh` sends the `.sig` and refuses to start
  without it. `BLIT_RELEASE_KEY` overrides the key path for both.
- **Rotation.** Make the next key with `BLIT_RELEASE_KEY=<new path>
  tools/release/keygen blit-release-2` and commit its `.pub`; that release
  is still signed with key 1, so hosts that only know key 1 take it. From
  the next release on, sign with key 2 (`BLIT_RELEASE_KEY=<new path>`).
  Removing `blit-release-1.pub` in a later release revokes key 1 on every
  host that installs it.
- **Rollback.** Down to 0.3.133 through the API with that release's own
  `.sig`; below it, root's own `dpkg` (the helper refuses an older `blit`
  even signed). See the runbook in the
  [security review](security-review-2026-11.md).

`releases/<version>.yaml` is generated from the package, not written by
hand, apart from a `notes:` line the operator may add. The
gate results are recorded from the runs' outputs (Gitea #27):
`record-gates.sh` writes `gates_<suite>: pass=N skip=N fail=0
source=<commit>` for each, and refuses a failed run or one whose
`run-gates: source=` line (printed since 0.3.125) is not the manifest's
`source_commit`, clean -- so the version is committed before the gates
run. `--check` refuses a recorded result that is not a pass of that
source. `update-live.sh` ends with a smoke check: at least as many
displays up, a surface in as many panes as before (the desktop came back)
or, when the restart signed the desktop out, the login screen up waiting
for the password, and frames advancing; a box that had no display passes
with its displays up and frames advancing. When the manifest is recorded in a later commit than the build,
`generate-manifest.sh` takes `BLIT_SOURCE_COMMIT=<build-commit>` and
`BLIT_DOCUMENTATION_COMMIT=<build-commit>`. `generate-manifest.sh --check PACKAGE MANIFEST` compares an
existing manifest with a package. The artifact gate and `update-live.sh`
both refuse a package whose SHA-256 differs from the manifest's;
`update-live.sh` also needs `BLIT_UPDATE_TOKEN` or `BLIT_UPDATE_TOKEN_FILE`
and, for a server with an API token (every packaged one), `BLIT_AUTH_TOKEN`
or `BLIT_AUTH_TOKEN_FILE`: the update route needs the bearer token too
(from 0.3.133), and so does the state the smoke check reads.

The generator owns package/version/checksum/hash/Hibr-pin facts. Measured
acceptance results are recorded in the verification ledger; the generator
never invents physical, GPU, Hibr, or refresh results. The
release identity decision is [ADR 0091](adr/0091-generated-release-identity.md).

Package documentation is compared with `package_documentation_commit`, not
whatever handoff notes have since been committed to HEAD. Rebuilding that
artifact uses `BLIT_PACKAGE_DOCUMENTATION_COMMIT=<recorded-commit>` so updated
verification notes do not silently change the package or force a checksum
rewrite. The installed documentation derives from that snapshot.

When evidence contradicts an assumption, stop repeating the same invocation.
Preserve the log, identify the boundary that produced the contradiction, and
fix or instrument that boundary before the next cycle.

## End-of-cycle checklist

- [ ] Source of truth and affected contract are identified.
- [ ] ADR added or existing ADR explicitly applies.
- [ ] Regression test and relevant end-to-end gate pass.
- [ ] Exact binary/package version is recorded and matches the source version.
- [ ] Logs, captures, process state, and resource cleanup were checked.
- [ ] Documentation and verification ledger match the evidence.
- [ ] Only intended files are committed.
- [ ] Commit is pushed and branch status is reported.

## Service-boundary regression

`ruby tools/tests/service_boundary_gate.rb --static` verifies the shipped
unit policy. Without `--static`, it uses the host's systemd in isolated
transient units, or, without one or without `sudo`, `systemd_guest.sh`: a QEMU
guest (no KVM, root or network) with systemd as PID 1, where the shipped unit
itself is started: real socket visibility and restart limiting.
`session_log_gate.rb` verifies private default log directories through API
sessions; both belong to the lifecycle suite. Neither test changes the live
display host or edits Hibr. See ADR 0167.
