#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUNDLE=$ROOT/build/blit-desktop-current
RUNTIME_BINARY=$ROOT/build/blit/blit-server
UPDATE_HELPER=$ROOT/build/blit/blit-update-helper
HIBR_ENTRYPOINT=$ROOT/hibr/blit-session.hibr
HIBR_LOGIN_WRAPPER=$ROOT/hibr/blit-login.hibr
HIBR_LOGIN_ENTRYPOINT=$ROOT/hibr/blit-login-session.hibr
HIBR_RUNTIME_RC=$ROOT/hibr/blit-runtime-console.hibr
HIBR_VERSION_FILE=$ROOT/packaging/HIBR_VERSION
HIBR_ABI_FILE=$ROOT/packaging/HIBR_ABI
OUT=${1:-$ROOT}
VERSION_FILE=$ROOT/packaging/VERSION
HIBR_ROOT=${BLIT_HIBR_ROOT:-}
# The frame channel speaks version 5 only, one grammar with no compatibility
# forms (docs/api.md, "One grammar, version 5"): a Hibr from before its own
# version 5 cannot reach this Blit's channel, so the two never install
# together. Hibr's packages carry the matching Breaks on Blit.
HIBR_FRAME_V5=0.99.482
# Removed in 0.3.75 with the gamescope path (ADR 0228): blit Conflicts with
# and Replaces them, so installing blit removes them rather than leaving a
# bridge Blit no longer serves. Not Breaks (Gitea #209): dpkg --install, the
# update helper's, refuses a Breaks on an installed package ("deconfiguration
# is not permitted"), so a host that still had one could take no update
# through the API -- it is still on 0.3.74 or earlier, whose server takes
# blit alone (X-Blit-SHA256: an update-live.sh from before 0.3.97, ADR 0232's
# bootstrap). With Conflicts and Replaces dpkg removes them in the same run. A package that depends on another retired one comes first: dpkg weighs
# them in this order, and refuses to remove blit-gamescope while steamer,
# which depends on it, is still there. apt treats both relations alike:
# `apt upgrade` keeps blit back while they are installed (blit-gamescope
# pins blit's version anyway), `apt full-upgrade` removes them.
RETIRED_PACKAGES='steamer, blit-gamescope'

# Gitea #165: a package's library dependencies, with the floors its binaries
# actually need. dpkg-shlibdeps reads them from the binaries' versioned
# symbols and the build system's shlibs (Debian 13 for a release: glibc 2.38,
# libxkbcommon's V_0.5.0 ...); the floors stated here -- the build minimums of
# docs/toolchain.md -- are kept where they are higher, and packages with no
# library of their own (xkb-data) are added as they are. One line out.
#   package_depends "STATED, LIST" BINARY...
package_depends() {
	stated=$1
	shift
	work=$(mktemp -d "${TMPDIR:-/tmp}/blit-shlibdeps.XXXXXX")
	mkdir "$work/debian"
	printf 'Source: blit\n\nPackage: blit\nArchitecture: any\n' >"$work/debian/control"
	found=$(cd "$work" && dpkg-shlibdeps -O "$@" 2>/dev/null) || {
		rm -rf "$work"
		echo "blit: dpkg-shlibdeps failed for $*" >&2
		return 1
	}
	rm -rf "$work"
	found=${found#shlibs:Depends=}
	printf '%s\n%s\n' "$stated" "$found" | tr ',' '\n' | sed 's/^ *//; s/ *$//' | grep -v '^$' |
	awk '
		# A stated constraint other than a floor (blit (= version)) is kept
		# as written; floors keep the higher of the two.
		{ name = $1; floor = ""; other = ""
		  if (match($0, /\(>= [^)]*\)/)) floor = substr($0, RSTART + 4, RLENGTH - 5)
		  else if (match($0, /\(.*\)/)) other = substr($0, RSTART, RLENGTH)
		  if (!(name in seen)) { seen[name] = 1; order[++n] = name; best[name] = floor; fixed[name] = other; next }
		  if (fixed[name] != "" || floor == "") next
		  if (best[name] == "") { best[name] = floor; next }
		  cmd = "dpkg --compare-versions \"" floor "\" gt \"" best[name] "\""
		  if (system(cmd) == 0) best[name] = floor }
		END { for (i = 1; i <= n; ++i) { d = order[i]
		                                if (fixed[d] != "") d = d " " fixed[d]; else if (best[d] != "") d = d " (>= " best[d] ")"
		                                printf "%s%s", (i > 1 ? ", " : ""), d } print "" }'
}

# The adapter is part of the package's ABI boundary. Reusing a .so from the
# ignored build directory made its Hibr provenance unknowable: a package
# could carry an adapter compiled against a different checkout while the
# source and HIBR_VERSION file looked correct. Require the exact checkout and
# compile the adapter into this package's staging tree below.
if [ -z "$HIBR_ROOT" ]; then
	echo "blit: BLIT_HIBR_ROOT is required for a package build" >&2
	exit 1
fi
if [ ! -d "$HIBR_ROOT/include" ] || [ ! -d "$HIBR_ROOT/mods" ]; then
	echo "blit: Hibr headers/modules not found under $HIBR_ROOT" >&2
	exit 1
fi

if [ ! -x "$RUNTIME_BINARY" ] || [ ! -x "$UPDATE_HELPER" ] ||
   [ ! -f "$VERSION_FILE" ] || [ ! -f "$HIBR_ENTRYPOINT" ] ||
   [ ! -f "$HIBR_LOGIN_WRAPPER" ] ||
   [ ! -f "$HIBR_LOGIN_ENTRYPOINT" ] ||
   [ ! -f "$HIBR_VERSION_FILE" ] || [ ! -f "$HIBR_ABI_FILE" ]; then
	echo "blit: canonical build outputs are incomplete" >&2
	exit 1
fi
if ! strings "$RUNTIME_BINARY" | grep -q '/v1/version'; then
	echo "blit: canonical runtime lacks the version endpoint" >&2
	exit 1
fi
# The staging copy beside the bundle's libraries is refreshed from the binary
# this build actually ships.  It used to be checked for existence and never
# updated, so it could be an arbitrarily old build -- and
# tools/tests/network_auth_gate.sh defaulted to it, which meant the gate
# covering authentication, the command allowlist and BLIT_API_TOKEN injection
# was testing a binary nobody was releasing (issue #59).  The gate now takes
# the canonical binary; this keeps the staging directory from being a second,
# stale answer to "which server is this".
mkdir -p "$BUNDLE/bin"
cp -a "$RUNTIME_BINARY" "$BUNDLE/bin/blit-server"

# The updater is a separate root-owned service.  Reject the historical failure
# mode where the output-path argument caused the server to be copied twice.
if cmp -s "$RUNTIME_BINARY" "$UPDATE_HELPER" ||
   strings "$UPDATE_HELPER" | grep -q '/v1/version' ||
   strings "$UPDATE_HELPER" | grep -q 'blit gateway listening'; then
	echo "blit: updater output is the server binary" >&2
	exit 1
fi

# The ignored build directory is also used by historical tarball workflows,
# so do not silently accept a stale launcher alongside the native runtime.
# Hibr owns startup/session orchestration; this package owns only blit-server.
for runtime_file in "$BUNDLE"/bin/* "$BUNDLE"/lib/*; do
	[ -e "$runtime_file" ] || continue
	case "$runtime_file" in
		"$BUNDLE/bin/blit-server") ;;
		*)
			echo "blit: non-runtime artifact in build bundle: $runtime_file" >&2
			exit 1
			;;
	esac
done

version=$(sed -n '1p' "$VERSION_FILE")
if [ -z "$version" ]; then
	echo "blit: cannot determine version from $VERSION_FILE" >&2
	exit 1
fi
case "$version" in
	[0-9]*.[0-9]*.[0-9]*) ;;
	*) echo "blit: invalid version in $VERSION_FILE" >&2; exit 1 ;;
esac
if ! strings "$RUNTIME_BINARY" | grep -F -q "$version"; then
	echo "blit: runtime binary version does not match $VERSION_FILE ($version)" >&2
	exit 1
fi

# The package's own revision; the distributor builds one for each release of
# Debian (packaging/build), and names it for that.
pkgver=${version}-${BLIT_DEB_REVISION:-1}
stage=$(mktemp -d "${TMPDIR:-/tmp}/blit-deb.XXXXXX")
trap 'rm -rf "$stage"' EXIT HUP INT TERM

mkdir -p "$stage/usr/lib/blit" "$stage/usr/bin" \
	"$stage/usr/share/doc/blit"
# Install only the runtime boundary.  Shell launchers are test/deployment
# conveniences, not part of the server runtime; Hibr remains an external
# executable and session/orchestration layer.
mkdir -p "$stage/usr/lib/blit/bin" \
    "$stage/usr/lib/blit/hibr" \
    "$stage/usr/share/blit/probes" \
    "$stage/usr/lib/blit/fonts" "$stage/usr/share/blit/hibr" \
    "$stage/lib/systemd/system"
cp -a "$RUNTIME_BINARY" "$stage/usr/lib/blit/bin/blit-server"
cp -a "$UPDATE_HELPER" "$stage/usr/lib/blit/bin/blit-update-helper"
# The adapter is Blit-owned code compiled against the selected external Hibr
# ABI. Keep it outside Hibr's module search directory: the stock desktop's
# `need display` must continue to select Hibr's native console provider. The
# explicit Blit entrypoint loads this optional provider by absolute path.
BLIT_HIBR_ROOT="$HIBR_ROOT" "$ROOT/tools/build-tcc.sh" \
	"$stage/usr/lib/blit/hibr/console-blit.so" adapter >/dev/null
cp -a "$HIBR_ENTRYPOINT" "$stage/usr/share/blit/hibr/blit-session.hibr"
cp -a "$HIBR_LOGIN_WRAPPER" "$stage/usr/share/blit/hibr/blit-login.hibr"
cp -a "$HIBR_LOGIN_ENTRYPOINT" \
    "$stage/usr/share/blit/hibr/blit-login-session.hibr"
cp -a "$HIBR_RUNTIME_RC" "$stage/usr/share/blit/hibr/blit-runtime-console.hibr"
cp -a "$ROOT/hibr/blit-desktop-observe.hibr" "$stage/usr/share/blit/hibr/blit-desktop-observe.hibr"
chmod 0755 "$stage/usr/share/blit/hibr/blit-desktop-observe.hibr"
cp -a "$ROOT/hibr/blit-desktop-place.hibr" "$stage/usr/share/blit/hibr/blit-desktop-place.hibr"
chmod 0755 "$stage/usr/share/blit/hibr/blit-desktop-place.hibr"
cp -a "$ROOT/hibr/blit-live-image-probe.hibr" \
    "$stage/usr/share/blit/probes/blit-live-image-probe.hibr"
chmod 0755 "$stage/usr/share/blit/hibr/blit-session.hibr"
chmod 0755 "$stage/usr/share/blit/hibr/blit-login.hibr"
chmod 0755 "$stage/usr/share/blit/hibr/blit-login-session.hibr"
chmod 0644 "$stage/usr/share/blit/hibr/blit-runtime-console.hibr"
chmod 0755 "$stage/usr/share/blit/probes/blit-live-image-probe.hibr"
# The packaged launcher sources Hibr's installed session directly. Hibr's
# session resolves its own sibling tree from that source path, so a second
# integration tree of symlinks would be both unnecessary and a second path
# model that can silently omit a desktop component. QEMU fixtures may still
# set BLIT_HIBR_DESKTOP_SESSION to their complete staged Hibr tree.
chmod 0755 "$stage/usr/lib/blit/bin/blit-update-helper"
# Security review SR-2 (Gitea #184): the public halves of Blit's release
# keys, against which the helper verifies every update's signature. A
# package without one would leave its host taking no update but root's own
# dpkg, so there is no package without one. The secret halves never come
# near this tree (tools/release/keygen, docs/development-workflow.md).
install -d -m 0755 "$stage/usr/lib/blit/release-keys"
release_keys=0
for key in "$ROOT"/packaging/release-keys/*.pub; do
	[ -f "$key" ] || continue
	if [ "$(wc -l <"$key")" != 1 ] ||
	   ! grep -qx 'blit-release-ed25519-public [0-9a-f]\{64\}' "$key"; then
		echo "blit: $key is not a release public key (blit-release-ed25519-public <64 hex>)" >&2
		exit 1
	fi
	install -m 0644 "$key" "$stage/usr/lib/blit/release-keys/"
	release_keys=$((release_keys + 1))
done
if [ "$release_keys" = 0 ]; then
	echo "blit: no release key in packaging/release-keys: the owner makes one with tools/release/keygen (docs/development-workflow.md, \"Release signing\")" >&2
	exit 1
fi
cp -a "$ROOT/packaging/blit-update-helper.service" \
    "$stage/lib/systemd/system/"
cp -a "$ROOT/packaging/blit.service" "$stage/lib/systemd/system/"
# ADR 0065: the unprivileged profile, shipped as a drop-in an operator
# installs rather than as the default. It is not enabled here because whether
# the blit user can reach this host's DRM device cannot be known from inside
# the package, and a gateway that comes up unable to present has no way back
# in on an API-only deployment.
install -d -m 0755 "$stage/usr/share/doc/blit/examples"
cp -a "$ROOT/packaging/blit-unprivileged.conf" \
    "$stage/usr/share/doc/blit/examples/"
# The Arabizi method's rules and word lists (ADR 0233) are hibr-ime's own
# package's, hibr-ime-arabizi, in /usr/share/hibr-ime/arabizi: recommended,
# and the keyboard offered only while they are installed. The engine's tag
# is recorded beside the licence.
install -m 0644 "$ROOT/packaging/IME_VERSION" "$stage/usr/share/doc/blit/IME_VERSION"
# The fonts are Blit's own, from assets/fonts alone (ADR 0194). The build
# bundle's fonts directory held a stale console font and a duplicate.
if [ -d "$ROOT/assets/fonts" ]; then
	cp -a "$ROOT/assets/fonts/." "$stage/usr/lib/blit/fonts/"
fi
# The repository documentation and OpenAPI schema are authoritative.  The
# bundle is an installable runtime artifact, not a second documentation tree.
if [ -d "$ROOT/openapi" ]; then
	cp -a "$ROOT/openapi" "$stage/usr/lib/blit/openapi"
fi
ln -s /usr/lib/blit/bin/blit-server "$stage/usr/bin/blit"
# Off until an administrator runs `blit-report on`; no unit of it is shipped.
install -m 0755 "$ROOT/packaging/blit-report" "$stage/usr/bin/blit-report"
# The manual pages carry the package's own version in their title line.
for page in "$ROOT"/man/*.[1-9]; do
    section=${page##*.}
    mkdir -p "$stage/usr/share/man/man$section"
    sed "s/@VERSION@/$version/" "$page" | gzip -9n \
        > "$stage/usr/share/man/man$section/${page##*/}.gz"
done
cp -a "$ROOT/README.md" "$stage/usr/share/doc/blit/"
cat > "$stage/usr/share/doc/blit/copyright" <<EOF
Blit
Copyright (C) 2026 Omar Sakka

Blit is free software: you can redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. On Debian systems the licence text is in
/usr/share/common-licenses/GPL-3.

Bundled third-party material keeps its own licence, installed beside it:
the fonts under /usr/lib/blit/fonts/ (licenses/, the *-LICENSE.txt files,
README.md) and the icon artwork (MIT, /usr/lib/blit/fonts/icons/LICENSE.txt). The input
methods built into blit-server and blit-compositor are hibr-ime's
(Copyright (C) 2026 Omar Sakka, GNU Lesser General Public License, version 3
or later; the version in /usr/share/doc/blit/IME_VERSION). The Arabizi data
they read is not part of this package: hibr-ime-arabizi installs it, with
its own licence and credits, in /usr/share/hibr-ime/arabizi/.
The Hibr adapter, /usr/lib/blit/hibr/console-blit.so, is built from Hibr's
source and is distributed under the GNU Lesser General Public License,
version 3 or later (/usr/share/common-licenses/LGPL-3).
The update helper, /usr/lib/blit/bin/blit-update-helper, includes
Monocypher 4.0.3 (Copyright (c) 2017-2023 Loup Vaillant, Michael Savage and
Fabio Scotoni), under the 2-clause BSD licence or CC0 1.0, at the user's
choice; the text is in /usr/share/doc/blit/monocypher-LICENCE.md.
EOF
chmod 0644 "$stage/usr/share/doc/blit/copyright"
install -m 0644 "$ROOT/vendor/monocypher/LICENCE.md" \
	"$stage/usr/share/doc/blit/monocypher-LICENCE.md"
cp -a "$VERSION_FILE" "$stage/usr/share/doc/blit/VERSION"
# What a running Blit reads to notice it was updated under it (ADR 0205).
printf '%s\n' "$version" > "$stage/usr/lib/blit/VERSION"
chmod 0644 "$stage/usr/lib/blit/VERSION"
cp -a "$HIBR_VERSION_FILE" "$stage/usr/share/doc/blit/HIBR_VERSION"
cp -a "$HIBR_ABI_FILE" "$stage/usr/share/doc/blit/HIBR_ABI"
if [ -n "${BLIT_PACKAGE_DOCUMENTATION_COMMIT:-}" ]; then
    documentation_commit=$(git -C "$ROOT" rev-parse --verify \
        "$BLIT_PACKAGE_DOCUMENTATION_COMMIT^{commit}")
    git -C "$ROOT" archive "$documentation_commit" README.md | \
        tar -x -C "$stage/usr/share/doc/blit"
    git -C "$ROOT" archive "$documentation_commit" docs | \
        tar -x -C "$stage/usr/share/doc/blit"
elif [ -d "$ROOT/docs" ]; then
	cp -a "$ROOT/docs" "$stage/usr/share/doc/blit/"
else
	cp -a "$BUNDLE/docs" "$stage/usr/share/doc/blit/"
fi
# The engineering ledger and the old plans are the repository's (#232).
rm -rf "$stage/usr/share/doc/blit/docs/verification-status.md" \
    "$stage/usr/share/doc/blit/docs/history"
# ADR 0217: one copy. It used to be copied a second time to
# /usr/lib/blit/docs, which nothing read.

mkdir -p "$stage/DEBIAN"
cat > "$stage/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -eu
if command -v addgroup >/dev/null 2>&1; then
    addgroup --system blit >/dev/null 2>&1 || true
fi
if command -v adduser >/dev/null 2>&1 &&
   ! id blit >/dev/null 2>&1; then
    adduser --system --ingroup blit --no-create-home --disabled-login \
        --disabled-password blit >/dev/null 2>&1 || true
fi
runtime_user="${SUDO_USER:-}"
if [ -z "$runtime_user" ] && command -v logname >/dev/null 2>&1; then
    runtime_user=$(logname 2>/dev/null || true)
fi
if [ -n "$runtime_user" ] && id "$runtime_user" >/dev/null 2>&1 &&
   command -v usermod >/dev/null 2>&1; then
    usermod -a -G blit "$runtime_user" >/dev/null 2>&1 || true
fi

# A package install is a complete, runnable deployment. Preserve an operator's
# existing configuration and token on upgrades; generate them only once.
if [ ! -f /etc/blit/blit.env ]; then
    install -d -o root -g blit -m 0750 /etc/blit
    umask 077
    cat > /etc/blit/blit.env <<'CONFIG'
# Who can reach the API: this machine alone (SR-9, Gitea #191). Hibr and its
# Control Panel run here and need no more. The API's token starts programs as
# any user, and the listener is plain HTTP: 0.0.0.0 opens it to every network
# this machine is on, so only where you trust all of them. An upgrade never
# changes this line.
BLIT_BIND_ADDRESS=127.0.0.1
# Native KMS is the only presentation backend (ADR 0184); any other value is
# diagnosed as invalid.
BLIT_DISPLAY_BACKEND=kms
BLIT_UPDATE_TOKEN_FILE=/etc/blit/update.token
# Issue #55. This package exists to present a desktop, so an output with
# nothing on it is a fault a monitor should see rather than a warning it has
# to interpret. Blit reports the warning either way; this turns it into an
# error after a grace window long enough for a desktop to start. On a host
# that deliberately runs Blit with no session, set it to 0 (an upgrade adds
# back a line that is missing, and keeps one that is set; Gitea #180).
BLIT_EXPECT_DESKTOP=1
# Issue #83. Keep one root-owned Hibr login manager on the primary pane. Hibr
# authenticates and drops the selected desktop or shell; Blit retains KMS and
# evdev ownership and recreates the login screen after logout.
BLIT_LOGIN_AUTOSTART=1
LANG=C.UTF-8
LC_ALL=C.UTF-8
CONFIG
    chown root:blit /etc/blit/blit.env
    chmod 0640 /etc/blit/blit.env
fi
# ADR 0065. The session API execve's a client-supplied command, so a network
# listener without authentication is remote code execution, and on this machine
# alone it would still be any local user's way to root. So the install supplies
# a token: a generated one, the same way the update token is generated, rather
# than a default value or an unauthenticated deployment.
#
# On an upgrade of a deployment that has none, the token is appended rather
# than left absent -- the server refuses a network bind without one, and a
# host that will not start is worse than a client that has to be told the new
# token. It is in /etc/blit/blit.env, readable by root and the blit group.
if ! grep -q '^BLIT_AUTH_TOKEN=' /etc/blit/blit.env; then
    umask 077
    printf 'BLIT_AUTH_TOKEN=%s\n' \
        "$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')" \
        >> /etc/blit/blit.env
    chown root:blit /etc/blit/blit.env
    chmod 0640 /etc/blit/blit.env
fi
if ! grep -q '^BLIT_EXPECT_DESKTOP=' /etc/blit/blit.env; then
    printf '%s\n' 'BLIT_EXPECT_DESKTOP=1' >> /etc/blit/blit.env
fi
if ! grep -q '^BLIT_LOGIN_AUTOSTART=' /etc/blit/blit.env; then
    printf '%s\n' 'BLIT_LOGIN_AUTOSTART=1' >> /etc/blit/blit.env
fi
if ! grep -q '^BLIT_DISPLAY_BACKEND=' /etc/blit/blit.env; then
    printf '%s\n' 'BLIT_DISPLAY_BACKEND=kms' >> /etc/blit/blit.env
fi
if ! grep -q '^LANG=' /etc/blit/blit.env; then
    printf '%s\n' 'LANG=C.UTF-8' >> /etc/blit/blit.env
fi
if ! grep -q '^LC_ALL=' /etc/blit/blit.env; then
    printf '%s\n' 'LC_ALL=C.UTF-8' >> /etc/blit/blit.env
fi
if [ ! -s /etc/blit/update.token ]; then
    install -d -o root -g blit -m 0750 /etc/blit
    umask 077
    od -An -N32 -tx1 /dev/urandom | tr -d ' \n' > /etc/blit/update.token
    chown root:blit /etc/blit/update.token
    chmod 0640 /etc/blit/update.token
fi
install -d -o root -g blit -m 0770 /var/lib/blit/updates
# ADR 0245: the glyph store, root's alone; never under updates (SR-3, SR-10).
install -d -o root -g root -m 0700 /var/lib/blit/glyphs
# A staged update package is the helper's to remove once it has answered
# (ADR 0232). Releases before 0.3.97 left every one behind; by the time
# this runs, dpkg has unpacked the ones it is installing.
find /var/lib/blit/updates -maxdepth 1 -type f -name 'blit-update-*' -delete
if command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload || true
    # Unit enablement is safe during an API-driven upgrade.  Starting either
    # unit here is not: blit is deliberately restarted by the API only after
    # dpkg has returned its result, and the helper must not restart itself from
    # inside its own dpkg child.
    systemctl enable blit-update-helper.service || true
    systemctl enable blit.service || true
    # Gitea #208: a blit that crash-looped past its start limit
    # (StartLimitBurst=3 in 60 s) stays failed, and nothing else starts it:
    # installing a pair that works must bring the display back, not wait for
    # a manual restart. Only a failed unit is started here. A running one is
    # the API's to restart after dpkg has answered (above), and one an
    # administrator stopped stays stopped.
    if systemctl is-enabled --quiet blit.service 2>/dev/null &&
       systemctl is-failed --quiet blit.service 2>/dev/null; then
        systemctl reset-failed blit.service || true
        systemctl start blit.service || true
    fi
    # Security review SR-2: a helper that is running stays the old program
    # until it restarts, and an old one verifies nothing (and refuses the
    # signed request a new server sends). Installed through the API, the
    # helper is this postinst's own parent, and it exits after answering, so
    # systemd starts the new one; restarting it here would kill this very
    # dpkg. Installed any other way (apt, root's dpkg), restart it now.
    if ! grep -q 'blit-update-helper\.service' /proc/self/cgroup 2>/dev/null; then
        systemctl try-restart blit-update-helper.service || true
    fi
fi
exit 0
EOF
chmod 0755 "$stage/DEBIAN/postinst"
# A report switched on goes with the package; an upgrade leaves it.
cat > "$stage/DEBIAN/prerm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] && [ -e /etc/systemd/system/blit-report.timer ]; then
    blit-report off || true
fi
exit 0
EOF
chmod 0755 "$stage/DEBIAN/prerm"
# Gitea #205: the update helper keeps the installed pair, and the one an
# upgrade replaced while it watches, in its private directory. A purge
# takes them, and the watch, with it; a remove keeps them, as it keeps
# the settings.
cat > "$stage/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = purge ]; then
    rm -rf /var/lib/blit-update-helper
    rm -f /run/blit/update-watch
fi
exit 0
EOF
chmod 0755 "$stage/DEBIAN/postrm"
# adduser: the postinst makes the blit user and group with it, and a minimal
# Debian 13 has none.
blit_depends=$(package_depends "libc6, libdrm2, zlib1g, libfreetype6 (>= 2.12.1), libharfbuzz0b (>= 6.0.0), libxkbcommon0 (>= 1.5.0), xkb-data, libx11-data, adduser" \
	"$stage/usr/lib/blit/bin/blit-server" "$stage/usr/lib/blit/bin/blit-update-helper" \
	"$stage/usr/lib/blit/hibr/console-blit.so") || exit 1
# Security review SR-13 (Gitea #195): blit Breaks every blit-compositor newer
# than itself, so dpkg refuses to roll blit back alone under a compositor
# that pins the newer blit. Only newer: an older one in the Breaks would make
# the helper that installs this release -- the one already installed, which
# unpacks blit first -- leave the compositor unpacked and blit refused. So a
# rollback unpacks the compositor first (the helper does; the runbook in
# docs/security-review-2026-11.md says so for root's own dpkg).
cat > "$stage/DEBIAN/control" <<EOF
Package: blit
Version: $pkgver
Section: misc
Priority: optional
Architecture: amd64
Maintainer: ITD Labs <itdlabs@localhost>
Depends: $blit_depends
Recommends: hibr-ime-arabizi (>= 0.1.5)
Suggests: hibr, blit-compositor, python3
Breaks: hibr (<< $HIBR_FRAME_V5), blit-compositor (>> $pkgver)
Conflicts: $RETIRED_PACKAGES
Replaces: $RETIRED_PACKAGES
Description: API-driven native KMS text display server
 Blit provides a text-first display server with one terminal surface per
 physical display or pane, HTTP control, streaming, and Hibr integration.
 Hibr is kept as an explicit external integration because its package and
 desktop session are maintained separately.
EOF

mkdir -p "$OUT"
output=$OUT/blit_${pkgver}_amd64.deb
# Build the archive deterministically.  Without this, dpkg-deb stamps the ar
# container with the build time and the tar entries with each staged file's
# mtime, so two builds of an identical tree produce different bytes -- which
# makes the package_sha256 a release manifest records unverifiable the moment
# the artifact is gone.  The release ritual depends on being able to rebuild
# and check, and a package's timestamps carry no information worth keeping:
# SOURCE_DATE_EPOCH clamps every mtime to one value and fixes the container's.
# It is overridable, but the default is a constant rather than anything
# derived from git, because the release build happens before the commit that
# records it and a commit-derived epoch would change under its own manifest.
SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1577836800}
export SOURCE_DATE_EPOCH
# Every staged path's mode and time from the package's rule, not from the
# checkout it was copied from: git keeps only the executable bit, so a file
# written under another umask (0664) or dated before the epoch (which
# dpkg-deb only clamps from above) made the same commit two packages in two
# checkouts. Directories 0755, files 0755 when executable else 0644, all at
# SOURCE_DATE_EPOCH. (The stage's own root, from mktemp, was 0700.)
normalize_stage() {
	find "$1" -type d -exec chmod 0755 {} +
	find "$1" -type f -perm -u+x -exec chmod 0755 {} +
	find "$1" -type f ! -perm -u+x -exec chmod 0644 {} +
	find "$1" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
}
normalize_stage "$stage"
dpkg-deb --build --root-owner-group "$stage" "$output" >/dev/null
# Reject shell implementations and retired runtime launchers. The shared
# policy distinguishes runtime entrypoints from non-executable font artwork;
# a file named fonts/icons/hibr-pen.svg is not a Hibr launcher. Consume the
# whole listing rather than grep -q closing dpkg-deb's pipe early.
if dpkg-deb --contents "$output" | grep -E -f "$ROOT/tools/release/runtime-entrypoints.pattern" >/dev/null; then
	rm -f "$output"
	echo "blit: runtime package contains a shell implementation or Hibr launcher" >&2
	exit 1
fi
echo "$output"

# ADR 0228: Blit's Wayland compositor for programs, its own package at
# Blit's version, suggested by blit. It is the only part of Blit that links
# libwayland-server, libxkbcommon and libxcb (the X window manager of its
# Xwayland, with the composite, xfixes and res extensions), so blit itself
# gains none of them. Built by tools/build-tcc.sh from the system's
# protocol XML (libwayland-bin, wayland-protocols), into a protocol
# directory of its own in the staging area. Xwayland is Recommended, as
# the ADR decided: without it the compositor serves Wayland programs only
# and says so.
cstage=$(mktemp -d "${TMPDIR:-/tmp}/blit-compositor-deb.XXXXXX")
trap 'rm -rf "$stage" "$cstage"' EXIT HUP INT TERM
cdoc=$cstage/pkg/usr/share/doc/blit-compositor
mkdir -p "$cstage/pkg/usr/bin" "$cdoc" "$cstage/pkg/DEBIAN"
BLIT_PROTOCOL_DIR="$cstage/protocol" "$ROOT/tools/build-tcc.sh" \
	"$cstage/pkg/usr/bin/blit-compositor" compositor >/dev/null
chmod 0755 "$cstage/pkg/usr/bin/blit-compositor"
cat > "$cdoc/README" <<EOF
blit-compositor: Blit's Wayland compositor for programs

  blit-compositor [--display name] [--log path]

One per desktop session, started by the desktop with the BLIT_FRAME_SOCKET
and BLIT_FRAME_TOKEN of the frame channel it serves. It listens on
\$XDG_RUNTIME_DIR/<name> (--display's, refused with status 2 when in use or
invalid; else blit-<n>, the first free n), says that name to the desktop,
and the desktop puts it in its programs' environment as WAYLAND_DISPLAY.
Its programs survive a desktop restart: when the channel closes it keeps
them and reconnects to the same socket for up to 60 seconds. It composites
nothing: each Wayland window is one picture by descriptor on Blit's frame
channel (wl_shm copied, dmabuf by its own planes), placed and sized by the
desktop, and its keyboard and mouse come straight from Blit, with the
keymap and key repeat of Blit's own keyboard settings. With Xwayland 23.1
or later installed (recommended) it runs it for X11 programs, on the
first free X display, and is its window manager: each X window is a
picture as a Wayland one is, and the desktop exports DISPLAY beside
WAYLAND_DISPLAY.

The design is ADR 0228, "Blit is the compositor for programs"
(docs/adr/0228-blit-is-the-compositor-for-programs.md), and the wire is
docs/api.md, "Program windows", both installed by the blit package under
/usr/share/doc/blit/docs/.
EOF
cat > "$cdoc/copyright" <<EOF
blit-compositor is part of Blit, Copyright (C) 2026 Omar Sakka, built from
src/blit_compositor.c, src/blit_compositor_wire.h and src/blit_pointer_names.h
in the Blit source tree, with hibr-ime's input methods (LGPL-3.0-or-later,
the version in /usr/share/doc/blit/IME_VERSION) built in. It is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free
Software Foundation, either version 3 of the License, or (at your option)
any later version. On Debian systems the licence text is in
/usr/share/common-licenses/GPL-3.

Its protocol code is generated at build time by wayland-scanner from the
Wayland protocol descriptions of Debian's wayland-protocols (xdg-shell,
xdg-decoration, linux-dmabuf, presentation-time, relative-pointer,
pointer-constraints, xwayland-shell, xdg-output; Expat/MIT licence, see
/usr/share/doc/wayland-protocols/copyright on a system that has it). It
links libwayland-server.so.0, libxkbcommon.so.0, libxcb.so.1,
libxcb-composite.so.0, libxcb-xfixes.so.0, libxcb-res.so.0 and
libxcb-randr.so.0 at run time
(MIT licences; their own copyright files are under /usr/share/doc/).
EOF
chmod 0644 "$cdoc/README" "$cdoc/copyright"
compositor_depends=$(package_depends "blit (= $pkgver), libc6, libwayland-server0, libxkbcommon0, libxcb1, libxcb-composite0, libxcb-xfixes0, libxcb-res0, libxcb-randr0" \
	"$cstage/pkg/usr/bin/blit-compositor") || exit 1
cat > "$cstage/pkg/DEBIAN/control" <<EOF
Package: blit-compositor
Version: $pkgver
Section: x11
Priority: optional
Architecture: amd64
Maintainer: ITD Labs <itdlabs@localhost>
Depends: $compositor_depends
Recommends: xwayland
Description: Blit's Wayland compositor for programs in Hibr windows
 blit-compositor is the Wayland compositor for the programs of one Blit
 desktop session: each window is a picture on Blit's frame channel, placed
 and sized by the desktop, with keyboard and mouse straight from Blit and
 Blit's keymap (ADR 0228). With Xwayland, recommended, it runs X11
 programs too, as their window manager.
EOF
coutput=$OUT/blit-compositor_${pkgver}_amd64.deb
normalize_stage "$cstage/pkg"
dpkg-deb --build --root-owner-group "$cstage/pkg" "$coutput" >/dev/null
if dpkg-deb --contents "$coutput" | grep -E -f "$ROOT/tools/release/runtime-entrypoints.pattern" >/dev/null; then
	rm -f "$coutput"
	echo "blit: blit-compositor package contains a shell implementation or Hibr launcher" >&2
	exit 1
fi
echo "$coutput"
