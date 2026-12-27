#!/usr/bin/env bash
set -euo pipefail

# Every ELF file Blit ships is linked by tools/tcc-link.sh: a stack that is
# not executable (PT_GNU_STACK read-write: tcc 0.9.27 writes none, and
# glibc 2.41 will not load such a shared object into a process whose stack
# is not; a program's threads' stacks were executable), and a program's
# relocations read-only after start (PT_GNU_RELRO).
elf_hardened() {
    headers=$(readelf -lW "$1")
    echo "$headers" | grep -E 'GNU_STACK( +0x[0-9a-f]+){5} +RW +' >/dev/null || {
        echo "PACKAGE_ARTIFACT_FAIL $1 has no read-write PT_GNU_STACK" >&2
        exit 1
    }
    case "$2" in
        program) echo "$headers" | grep GNU_RELRO >/dev/null || {
            echo "PACKAGE_ARTIFACT_FAIL $1 has no PT_GNU_RELRO" >&2
            exit 1
        } ;;
    esac
}

# With pipefail, `cmd | grep -q` fails whenever grep stops reading at its
# first match before cmd has written everything (SIGPIPE, status 141): the
# release build lost this gate that way, silently. Every pipe into grep
# here lets grep read to the end (>/dev/null), whatever the timing.

# Gitea #165: a package's libc6 floor covers the newest glibc symbol version
# its ELF files use, so it does not install on a system it cannot run on.
#   glibc_covered PACKAGE ELF...
glibc_covered() {
    pkg=$1
    shift
    need=$(for f in "$@"; do readelf -W --dyn-syms "$f"; done |
        grep -o '@GLIBC_[0-9][0-9.]*' | sed 's/@GLIBC_//' | sort -uV | tail -1)
    floor=$(dpkg-deb -f "$pkg" Depends | tr ',' '\n' | sed -n 's/^ *libc6 (>= \([^)]*\)).*/\1/p')
    [ -n "$need" ] || return 0
    if [ -z "$floor" ] || ! dpkg --compare-versions "$floor" ge "$need"; then
        echo "PACKAGE_ARTIFACT_FAIL $(basename "$pkg") needs glibc $need but declares libc6 (>= ${floor:-none})" >&2
        exit 1
    fi
}

package=${1:?usage: package_artifact_gate.sh PATH_TO_DEB}
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
command -v dpkg-deb >/dev/null 2>&1
test -f "$package"

version=$(dpkg-deb -f "$package" Version)
release=${version%-1}
expected=$(sed -n '1p' "$root/packaging/VERSION")
test "$release" = "$expected"

manifest="$root/releases/$release.yaml"
test -f "$manifest"
actual_hash=$(sha256sum "$package" | awk '{print $1}')
manifest_hash=$(sed -n 's/^package_sha256: //p' "$manifest")
test "$actual_hash" = "$manifest_hash"

# The machine-owned release identity must be reproducible from the package;
# human acceptance fields may remain in the same YAML record, but hashes and
# package provenance must not be hand-copied.
"$root/tools/release/generate-manifest.sh" --check "$package" "$manifest"

stage=$(mktemp -d "${TMPDIR:-/tmp}/blit-package-gate.XXXXXX")
cleanup() { rm -rf "$stage"; }
trap cleanup EXIT HUP INT TERM
dpkg-deb -x "$package" "$stage"
ruby "$root/tools/tests/service_boundary_gate.rb" --static "$stage/lib/systemd/system/blit.service"

# Every hash the manifest records must be the hash of what is inside this
# package.  0.1.432's manifest named a server binary that was never released:
# the value had been read from build/blit-desktop-current, a staging copy that
# the builder checks and never refreshes (issue #59).  package_sha256 was
# right, so the deployment itself was verified -- but a manifest that records
# a different artifact than it shipped cannot be used to answer what ran.
manifest_hash_matches() {
    name=$1
    file=$2
    recorded=$(sed -n "s/^$name: //p" "$manifest")
    if [ -z "$recorded" ]; then
        echo "PACKAGE_ARTIFACT_FAIL manifest has no $name" >&2
        exit 1
    fi
    actual=$(sha256sum "$file" | awk '{print $1}')
    if [ "$recorded" != "$actual" ]; then
        echo "PACKAGE_ARTIFACT_FAIL $name records $recorded but the package" \
             "carries $actual" >&2
        exit 1
    fi
}
manifest_hash_matches server_binary_sha256 \
    "$stage/usr/lib/blit/bin/blit-server"
manifest_hash_matches update_helper_sha256 \
    "$stage/usr/lib/blit/bin/blit-update-helper"
manifest_hash_matches hibr_adapter_sha256 \
    "$stage/usr/lib/blit/hibr/console-blit.so"

test -x "$stage/usr/lib/blit/bin/blit-server"
# blit-report is there and off: no unit of its own, and no maintainer script
# that switches it on; removing the package switches it off.
cmp "$root/packaging/blit-report" "$stage/usr/bin/blit-report"
test "$(stat -c %a "$stage/usr/bin/blit-report")" = 755
test -z "$(find "$stage" -name 'blit-report*.service' -o -name 'blit-report*.timer')"
scripts=$(mktemp -d "$stage/scripts.XXXXXX")
dpkg-deb -e "$package" "$scripts"
if grep -hE 'blit-report +(on|send)' "$scripts"/p*; then
    echo "PACKAGE_ARTIFACT_FAIL a maintainer script switches blit-report on" >&2
    exit 1
fi
grep -q 'blit-report off' "$scripts/prerm"
rm -rf "$scripts"
test -f "$stage/usr/lib/blit/hibr/console-blit.so"
elf_hardened "$stage/usr/lib/blit/bin/blit-server" program
elf_hardened "$stage/usr/lib/blit/bin/blit-update-helper" program
elf_hardened "$stage/usr/lib/blit/hibr/console-blit.so" shared
glibc_covered "$package" "$stage/usr/lib/blit/bin/blit-server" \
    "$stage/usr/lib/blit/bin/blit-update-helper" "$stage/usr/lib/blit/hibr/console-blit.so"
# Security review SR-2 (Gitea #184): the helper verifies every update
# against the release keys the package installs. Each of
# packaging/release-keys/*.pub is there, the same bytes, root's, 0644, and
# nothing else is; there is at least one (a package without one would take
# no update but root's own dpkg). No secret key is anywhere in the package:
# no *.secret file, no line of a secret key file.
release_keys_dir=$stage/usr/lib/blit/release-keys
shipped_keys=$(cd "$release_keys_dir" 2>/dev/null && find . -mindepth 1 | sed 's|^\./||' | sort | tr '\n' ' ' || true)
expected_keys=$(cd "$root/packaging/release-keys" && find . -maxdepth 1 -name '*.pub' -type f |
    sed 's|^\./||' | sort | tr '\n' ' ')
if [ -z "$expected_keys" ] || [ "$shipped_keys" != "$expected_keys" ]; then
    echo "PACKAGE_ARTIFACT_FAIL /usr/lib/blit/release-keys holds '$shipped_keys', packaging/release-keys '$expected_keys'" >&2
    exit 1
fi
for key in $expected_keys; do
    if ! cmp -s "$root/packaging/release-keys/$key" "$release_keys_dir/$key" ||
       ! grep -qxE 'blit-release-ed25519-public [0-9a-f]{64}' "$release_keys_dir/$key" ||
       [ "$(wc -l <"$release_keys_dir/$key")" != 1 ] ||
       [ "$(dpkg-deb -c "$package" | awk -v f="./usr/lib/blit/release-keys/$key" '$6 == f { print $1, $2 }')" != "-rw-r--r-- root/root" ]; then
        echo "PACKAGE_ARTIFACT_FAIL release key $key is not packaging/release-keys/$key, one key line, root's, 0644" >&2
        exit 1
    fi
done
secret_files=$(find "$stage" -name '*.secret' | sed "s|^$stage||")
secret_lines=$(grep -rlxE 'blit-release-ed25519-secret [0-9a-f]{64}' "$stage" | sed "s|^$stage||" || true)
if [ -n "$secret_files$secret_lines" ]; then
    echo "PACKAGE_ARTIFACT_FAIL the package carries a secret key: $secret_files $secret_lines" >&2
    exit 1
fi
test -f "$stage/usr/share/doc/blit/monocypher-LICENCE.md" || {
    echo "PACKAGE_ARTIFACT_FAIL Monocypher's licence is not installed beside the helper" >&2
    exit 1
}
# ADR 0227: Spleen is one text font of five masters.
for master in 6x12 8x16 12x24 16x32 32x64; do
    test -f "$stage/usr/lib/blit/fonts/text/spleen/spleen-$master.otf"
done
test -f "$stage/usr/lib/blit/fonts/text/3270-Regular.ttf"
test -f "$stage/usr/lib/blit/fonts/nerd-glyphnames-v3.4.0.json"
test -f "$stage/usr/lib/blit/fonts/licenses/IBM3270-LICENSE.txt"
# ADR 0243: Blit Arabic Modern is retired with its FreeMono notices, source
# offer and source archive; the font identity gate fails if any is shipped.
BLIT_GATE_FONT_ROOT="$stage/usr/lib/blit/fonts" \
    ruby "$root/tools/tests/font_assets_gate.rb"
if [ -e "$stage/usr/lib/blit/fonts/sources" ]; then
    echo "PACKAGE_ARTIFACT_FAIL font source archive shipped in the runtime package" >&2
    exit 1
fi
test -f "$stage/usr/lib/blit/fonts/licenses/Spleen-LICENSE.txt"
test -f "$stage/usr/lib/blit/fonts/licenses/Terminus-OFL.txt"
test -f "$stage/usr/lib/blit/fonts/licenses/DejaVu-notice.txt"
test -f "$stage/usr/lib/blit/fonts/licenses/Noto-notice.txt"
test -f "$stage/usr/lib/blit/fonts/licenses/Unicode-emoji-18.0-LICENSE.txt"
test -f "$stage/usr/lib/blit/fonts/emoji-names-18.0.json"
test -f "$stage/usr/lib/blit/fonts/licenses/Droid-notice.txt"
test -f "$stage/usr/lib/blit/fonts/licenses/Apache-2.0.txt"
test -x "$stage/usr/share/blit/hibr/blit-session.hibr"
test -x "$stage/usr/share/blit/hibr/blit-login.hibr"
test -x "$stage/usr/share/blit/hibr/blit-login-session.hibr"
test -x "$stage/usr/share/blit/hibr/blit-desktop-observe.hibr"
test -x "$stage/usr/share/blit/hibr/blit-desktop-place.hibr"
source_commit=$(sed -n 's/^source_commit: //p' "$manifest")
# ADR 0194: the font directory holds Blit's own fonts. The console fonts the
# old profiles named, a stale build copy among them, and the stray Hack copy
# must not come back, nor Iosevka Term, dropped in 0.2.37 for its size, nor
# the fixed 16 px Spleen, replaced by the Spleen masters (ADR 0227), nor the
# Arabic manifest, folded into fonts.source.json, the one registry (ADR 0243).
for gone in Uni2-Terminus16.psf Lat15-Terminus16.psf Hack-Regular.ttf Hack-LICENSE.txt \
        Blit-Hibr-Terminus16.psf Blit-Hibr-Spleen16.psf Blit-Hibr-Unifont16.psf \
        BlitModernNerd-Regular.ttf BlitRetroNerd-Regular.ttf BlitJetBrainlessNerd-Regular.ttf \
        BlitArabicRetro.ttf modern-fonts.source.json text/IosevkaTerm-Regular.ttf \
        Blit-Spleen16.psf Blit-Spleen16.source.json arabic-fonts.source.json; do
    if [ -e "$stage/usr/lib/blit/fonts/$gone" ]; then
        echo "PACKAGE_ARTIFACT_FAIL retired font shipped: $gone" >&2
        exit 1
    fi
done
for font_asset in Blit-Terminus16.psf Blit-Unifont16.psf licenses/Spleen-LICENSE.txt text/spleen/spleen-6x12.otf text/spleen/spleen-8x16.otf text/spleen/spleen-12x24.otf text/spleen/spleen-16x32.otf text/spleen/spleen-32x64.otf text/Hack-Regular.ttf text/3270-Regular.ttf text/JetBrainsMonoNL-Regular.ttf text/FiraCode-Regular.ttf text/IBMPlexMono-Regular.ttf licenses/Hack-LICENSE.md licenses/IBM3270-LICENSE.txt licenses/JetBrainsMono-OFL.txt licenses/FiraCode-OFL.txt licenses/IBMPlexMono-OFL.txt BlitIcons-Regular.ttf SymbolsNerdFontMono-Regular.ttf licenses/NerdFontsSymbolsOnly-LICENSE.txt NotoSansSymbols2-Regular.ttf NotoSansSymbols-Regular.ttf NotoSansMath-Regular.ttf Unifont-Regular.otf UnifontUpper-Regular.otf licenses/Unifont-LICENSE.txt NotoColorEmoji.ttf NotoEmojiText.ttf NotoEmojiText-LICENSE.txt licenses/NerdFonts-LICENSE.txt licenses/FontAwesome-LICENSE.txt NotoColorEmoji-LICENSE.txt fonts.source.json icons/catalogue.json icons/LICENSE.txt icons/blit.svg icons/hibr-pen.svg icons/wifi-bars.svg icons/bluetooth.svg icons/berkanan.svg icons/wired.svg icons/battery.svg icons/battery-charging.svg icons/battery-ac.svg icons/battery-wide.svg icons/battery-wide-charging.svg icons/battery-wide-ac.svg icons/volume.svg icons/volume-muted.svg icons/hui.svg icons/hui-mark.svg icons/wiretap.svg icons/wiretap-off.svg icons/wiretap-1.svg icons/wifi-signal.svg icons/wifi-off.svg icons/power.svg icons/phone-off.svg icons/phone-wait.svg icons/phone-on.svg icons/phone-ring.svg icons/phone-classic-off.svg icons/phone-classic-wait.svg icons/phone-classic-on.svg icons/phone-classic-ring.svg; do
    cmp -s <(git -C "$root" show "$source_commit:assets/fonts/$font_asset") \
        "$stage/usr/lib/blit/fonts/$font_asset" || {
        echo "PACKAGE_ARTIFACT_FAIL font differs from recorded source: $font_asset" >&2
        exit 1
    }
done
# Every icon source the release recorded is the one packaged: the icon set
# grows by families (ADR 0196, 0197), so it is read from the commit, not
# listed here by hand.
for icon_asset in $(git -C "$root" ls-tree --name-only "$source_commit" assets/fonts/icons/); do
    icon_asset=${icon_asset#assets/fonts/}
    [ -f "$stage/usr/lib/blit/fonts/$icon_asset" ] &&
    cmp -s <(git -C "$root" show "$source_commit:assets/fonts/$icon_asset") \
        "$stage/usr/lib/blit/fonts/$icon_asset" || {
        echo "PACKAGE_ARTIFACT_FAIL icon source differs from recorded source: $icon_asset" >&2
        exit 1
    }
done
for font_asset in NotoNaskhArabic-Regular.ttf licenses/NotoNaskhArabic-OFL.txt arabic-specimens.json; do
    cmp -s <(git -C "$root" show "$source_commit:assets/fonts/$font_asset") \
        "$stage/usr/lib/blit/fonts/$font_asset" || {
        echo "PACKAGE_ARTIFACT_FAIL Arabic asset differs from recorded source: $font_asset" >&2
        exit 1
    }
done
for entrypoint in blit-session.hibr blit-login-session.hibr blit-desktop-observe.hibr blit-desktop-place.hibr; do
    cmp -s <(git -C "$root" show "$source_commit:hibr/$entrypoint") \
        "$stage/usr/share/blit/hibr/$entrypoint" || {
        echo "PACKAGE_ARTIFACT_FAIL Hibr entrypoint differs from recorded source: $entrypoint" >&2
        exit 1
    }
done
test -f "$stage/usr/share/blit/hibr/blit-runtime-console.hibr"
# ADR 0233: the Arabizi data is hibr-ime-arabizi's, recommended, never
# shipped here (two packages must not own the same files); the engine's tag
# is recorded.
ime_version=$(git -C "$root" show "$source_commit:packaging/IME_VERSION")
[ ! -e "$stage/usr/share/blit/arabizi" ] || {
    echo "PACKAGE_ARTIFACT_FAIL blit ships Arabizi data hibr-ime-arabizi owns" >&2
    exit 1
}
[ "$(dpkg-deb -f "$package" Recommends)" = "hibr-ime-arabizi (>= 0.1.5)" ] || {
    echo "PACKAGE_ARTIFACT_FAIL blit does not recommend hibr-ime-arabizi" >&2
    exit 1
}
[ "$(sed -n '1p' "$stage/usr/share/doc/blit/IME_VERSION")" = "$ime_version" ] || {
    echo "PACKAGE_ARTIFACT_FAIL the recorded hibr-ime version is not $ime_version" >&2
    exit 1
}
grep -q 'mod load sys' "$stage/usr/share/blit/hibr/blit-login.hibr"
grep -q 'source "\$login"' "$stage/usr/share/blit/hibr/blit-login.hibr"
grep -q 'BLIT_HIBR_ADAPTER' "$stage/usr/share/blit/hibr/blit-runtime-console.hibr"
test ! -e "$stage/usr/lib/hibr/console-blit.so"
if command -v hibr >/dev/null 2>&1; then
    BLIT_GATE_RUNTIME_RC="$stage/usr/share/blit/hibr/blit-runtime-console.hibr" \
    BLIT_GATE_ADAPTER="$stage/usr/lib/blit/hibr/console-blit.so" \
        ruby "$root/tools/tests/native_child_provider_gate.rb"
fi
grep -q '^BLIT_DISPLAY_BACKEND=kms$' "$root/packaging/build-deb.sh"
grep -q 'console open' "$stage/usr/share/blit/hibr/blit-session.hibr"
grep -q 'export DT_BIDI=' "$stage/usr/share/blit/hibr/blit-session.hibr"
grep -q 'export HIBR_GFX=' "$stage/usr/share/blit/hibr/blit-session.hibr"
grep -q 'export COLORTERM=' "$stage/usr/share/blit/hibr/blit-session.hibr"
grep -q 'exec "\$HIBR" "\$desktop"' \
    "$stage/usr/share/blit/hibr/blit-session.hibr"
grep -q 'desktop=/usr/share/hibr/desktop/session.hibr' \
    "$stage/usr/share/blit/hibr/blit-session.hibr"
test ! -e "$stage/usr/share/blit/hibr/session.hibr"
test ! -e "$stage/usr/share/blit/hibr/system"
test -f "$stage/usr/lib/blit/openapi/blit-0.1.yaml"
strings "$stage/usr/lib/blit/bin/blit-server" | grep -Fx "$release" >/dev/null
# ADR 0205: the installed version a running Blit compares with its own.
test -f "$stage/usr/lib/blit/VERSION"
test "$(cat "$stage/usr/lib/blit/VERSION")" = "$release"
cmp -s "$root/build/blit/blit-server" "$stage/usr/lib/blit/bin/blit-server"
cmp -s "$root/openapi/blit-0.1.yaml" "$stage/usr/lib/blit/openapi/blit-0.1.yaml"
documentation_commit=$(sed -n 's/^package_documentation_commit: //p' "$manifest")
git -C "$root" rev-parse --verify "$documentation_commit^{commit}" >/dev/null || {
    echo "PACKAGE_ARTIFACT_FAIL recorded documentation commit unavailable" >&2
    exit 1
}
cmp -s <(git -C "$root" show "$documentation_commit:README.md") \
    "$stage/usr/share/doc/blit/README.md" || {
    echo "PACKAGE_ARTIFACT_FAIL root README differs from recorded documentation" >&2
    exit 1
}
for document in README.md features.md terminal.md roadmap.md diagnostic-capture.md; do
    cmp -s <(git -C "$root" show "$documentation_commit:docs/$document") \
        "$stage/usr/share/doc/blit/docs/$document" || {
        echo "PACKAGE_ARTIFACT_FAIL documentation differs from recorded commit: $document" >&2
        exit 1
    }
done
# ADR 0217: the documentation is installed once.
for ledger in verification-status.md history; do
    if [ -e "$stage/usr/share/doc/blit/docs/$ledger" ]; then
        echo "PACKAGE_ARTIFACT_FAIL docs/$ledger is the repository's, not the package's (#232)" >&2
        exit 1
    fi
done
if [ -e "$stage/usr/lib/blit/docs" ]; then
    echo "PACKAGE_ARTIFACT_FAIL second documentation copy /usr/lib/blit/docs present" >&2
    exit 1
fi
# The frame channel's version 5 is a flag day with Hibr (docs/api.md, "One
# grammar, version 5"): blit Breaks every Hibr before Hibr's version 5, the
# version packaging/build-deb.sh names, and every blit-compositor newer than
# itself (SR-13, Gitea #195). It Conflicts with and Replaces the packages
# retired in 0.3.75 with the gamescope path (ADR 0228), steamer before the
# blit-gamescope it depends on, so dpkg --install -- the update helper's --
# removes them (Gitea #209; a Breaks made it refuse the update).
hibr_frame_v5=$(sed -n 's/^HIBR_FRAME_V5=//p' "$root/packaging/build-deb.sh")
test -n "$hibr_frame_v5"
breaks="hibr (<< $hibr_frame_v5), blit-compositor (>> $version)"
retired="steamer, blit-gamescope"
for field in Breaks Conflicts Replaces; do
    case $field in Breaks) want=$breaks ;; *) want=$retired ;; esac
    test "$(dpkg-deb -f "$package" "$field")" = "$want" || {
        echo "PACKAGE_ARTIFACT_FAIL blit $field is '$(dpkg-deb -f "$package" "$field")'," \
             "not '$want'" >&2
        exit 1
    }
done
if dpkg-deb -f "$package" Suggests | grep -F blit-gamescope >/dev/null; then
    echo "PACKAGE_ARTIFACT_FAIL blit still suggests blit-gamescope" >&2
    exit 1
fi
# ADR 0243: blit-font-sources carried the retired face's source; blit no
# longer suggests it, and declares no relation to it: an installed copy is
# inert and stays until removed (a Breaks would make dpkg --install, the
# updater's, refuse the update; a Conflicts gains nothing, since an
# installed copy overlaps no file).
for field in Suggests Recommends Depends Breaks Conflicts Replaces; do
    if dpkg-deb -f "$package" "$field" | grep -F blit-font-sources >/dev/null; then
        echo "PACKAGE_ARTIFACT_FAIL blit $field names the retired blit-font-sources" >&2
        exit 1
    fi
done
# ADR 0245 phase 2a: the glyph store is made root:root 0700 by the
# postinst, beside the updates directory, and needs nothing new: no
# dependency (Ed25519 is the vendored Monocypher the updater uses; no gpgv,
# no OpenPGP), no system user (the only one is blit) and no key file
# (release-keys is pinned above).
glyph_control=$(mktemp -d "${TMPDIR:-/tmp}/blit-glyph-control.XXXXXX")
dpkg-deb -e "$package" "$glyph_control"
grep -Fx 'install -d -o root -g root -m 0700 /var/lib/blit/glyphs' "$glyph_control/postinst" >/dev/null || {
    echo "PACKAGE_ARTIFACT_FAIL the postinst does not make /var/lib/blit/glyphs root:root 0700" >&2
    rm -rf "$glyph_control"
    exit 1
}
# SR-9 (Gitea #191): a new install answers this machine alone, and an upgrade
# leaves an operator's choice as it is. The package's own postinst is run, its
# paths moved into a directory of the gate's and what needs root stood in for.
bind_work=$glyph_control/bind
mkdir -p "$bind_work/bin"
for name in addgroup adduser usermod chown systemctl logname; do
    printf '#!/bin/sh\nexit 0\n' > "$bind_work/bin/$name"
done
cat > "$bind_work/bin/install" <<'STUB'
#!/bin/sh
for last; do :; done
mkdir -p "$last"
STUB
chmod 0755 "$bind_work"/bin/*
bind_after() {   # CASE [the blit.env there before]: what blit.env binds after the postinst
    case_root=$bind_work/$1
    mkdir -p "$case_root/etc/blit" "$case_root/var/lib/blit/updates" "$case_root/run"
    [ "$#" -lt 2 ] || printf '%s\n' "$2" > "$case_root/etc/blit/blit.env"
    sed -e "s#/etc/blit#$case_root/etc/blit#g" -e "s#/var/lib/blit#$case_root/var/lib/blit#g" \
        -e "s#/run/#$case_root/run/#g" "$glyph_control/postinst" > "$case_root/postinst"
    env -u SUDO_USER PATH="$bind_work/bin:$PATH" sh "$case_root/postinst" configure >"$case_root/out" 2>&1 || {
        echo "PACKAGE_ARTIFACT_FAIL the postinst failed ($1): $(tail -2 "$case_root/out")" >&2
        exit 1
    }
    grep -q '^BLIT_AUTH_TOKEN=.' "$case_root/etc/blit/blit.env" || {
        echo "PACKAGE_ARTIFACT_FAIL the postinst left no API token ($1)" >&2
        exit 1
    }
    sed -n 's/^BLIT_BIND_ADDRESS=//p' "$case_root/etc/blit/blit.env" | tr '\n' ' '
}
bind_new=$(bind_after new)
bind_kept=$(bind_after upgrade 'BLIT_BIND_ADDRESS=0.0.0.0')
bind_unsaid=$(bind_after unsaid 'BLIT_DISPLAY_BACKEND=kms')
[ "$bind_new" = '127.0.0.1 ' ] && [ "$bind_kept" = '0.0.0.0 ' ] && [ -z "$bind_unsaid" ] || {
    echo "PACKAGE_ARTIFACT_FAIL blit.env binds '$bind_new' on a new install (not 127.0.0.1), '$bind_kept' after an upgrade from 0.0.0.0, '$bind_unsaid' after one that said nothing" >&2
    exit 1
}
users=$(grep -c 'adduser --system' "$glyph_control/postinst" || true)
grep -F -- '--disabled-password blit >' "$glyph_control/postinst" >/dev/null || users=0
rm -rf "$glyph_control"
[ "$users" = 1 ] || {
    echo "PACKAGE_ARTIFACT_FAIL the postinst makes a system user other than blit" >&2
    exit 1
}
for field in Depends Recommends Pre-Depends; do
    if dpkg-deb -f "$package" "$field" | grep -Ei 'gpgv|gnupg|sequoia|monocypher|libsodium|libssl' >/dev/null; then
        echo "PACKAGE_ARTIFACT_FAIL blit $field names a signature dependency: $(dpkg-deb -f "$package" "$field")" >&2
        exit 1
    fi
done
dpkg-deb -f "$package" Suggests | grep -F blit-compositor >/dev/null || {
    echo "PACKAGE_ARTIFACT_FAIL blit does not suggest blit-compositor" >&2
    exit 1
}
# ADR 0228: the Wayland compositor's package, checked when it sits beside
# the main one. Running it needs libwayland-server.so.0, libxkbcommon.so.0
# and libxcb with its composite, xfixes, res and randr extensions (the X window
# manager), which building it needed too. Its binary records no build path
# (tools/build-tcc.sh compiles it without tcc's -g); the X display's own
# paths, /tmp/.X11-unix/X<n> and /tmp/.X<n>-lock, are X's convention and
# not one.
compositor_package=$(dirname "$package")/blit-compositor_${version}_amd64.deb
compositor=absent
if [ -f "$compositor_package" ]; then
    test "$(dpkg-deb -f "$compositor_package" Package)" = blit-compositor
    test "$(dpkg-deb -f "$compositor_package" Architecture)" = amd64
    test "$(dpkg-deb -f "$compositor_package" Version)" = "$version"
    # blit at exactly this version first, then each library, with the floors
    # dpkg-shlibdeps found (Gitea #165; glibc_covered checks libc6's).
    cdeps=$(dpkg-deb -f "$compositor_package" Depends)
    case "$cdeps" in "blit (= $version), "*) ;; *) cdeps_bad=1 ;; esac
    for lib in libc6 libwayland-server0 libxkbcommon0 libxcb1 libxcb-composite0 \
               libxcb-xfixes0 libxcb-res0 libxcb-randr0; do
        printf '%s\n' "$cdeps" | tr ',' '\n' | grep -E "^ *$lib( |\$)" >/dev/null || cdeps_bad=1
    done
    [ -z "${cdeps_bad:-}" ] || {
        echo "PACKAGE_ARTIFACT_FAIL blit-compositor Depends is $cdeps" >&2
        exit 1
    }
    test "$(dpkg-deb -f "$compositor_package" Recommends)" = xwayland || {
        echo "PACKAGE_ARTIFACT_FAIL blit-compositor Recommends is" \
             "$(dpkg-deb -f "$compositor_package" Recommends)" >&2
        exit 1
    }
    dpkg-deb -f "$compositor_package" Description | grep -F 'ADR 0228' >/dev/null
    cstage=$(mktemp -d "${TMPDIR:-/tmp}/blit-compositor-gate.XXXXXX")
    trap 'rm -rf "$stage" "${sstage:-}" "${gstage:-}" "$cstage"' EXIT HUP INT TERM
    dpkg-deb -x "$compositor_package" "$cstage"
    files=$(cd "$cstage" && find . -type f | sort | tr '\n' ' ')
    test "$files" = "./usr/bin/blit-compositor ./usr/share/doc/blit-compositor/README ./usr/share/doc/blit-compositor/copyright " || {
        echo "PACKAGE_ARTIFACT_FAIL blit-compositor carries: $files" >&2
        exit 1
    }
    test -x "$cstage/usr/bin/blit-compositor"
    test "$(stat -c %a "$cstage/usr/bin/blit-compositor")" = 755
    elf_hardened "$cstage/usr/bin/blit-compositor" program
    glibc_covered "$compositor_package" "$cstage/usr/bin/blit-compositor"
    "$cstage/usr/bin/blit-compositor" --help | grep '^usage: blit-compositor ' >/dev/null || {
        echo "PACKAGE_ARTIFACT_FAIL /usr/bin/blit-compositor is not the compositor" >&2
        exit 1
    }
    test "$("$cstage/usr/bin/blit-compositor" --version)" = "blit-compositor $release" || {
        echo "PACKAGE_ARTIFACT_FAIL blit-compositor is not version $release" >&2
        exit 1
    }
    if strings "$cstage/usr/bin/blit-compositor" |
            sed -E 's#/tmp/\.X(11-unix(/X%d)?|%d-lock|<n>-lock)##g' |
            grep -E -e "(^|[^[:alnum:]_./-])$root(/|\$)" -e /tmp/ >/dev/null; then
        # The checkout's root as a path of its own: /blit/src/... in the
        # build environment, but not /usr/share/blit, which ends in it.
        echo "PACKAGE_ARTIFACT_FAIL blit-compositor records a build path" >&2
        exit 1
    fi
    grep -Fq 'ADR 0228' "$cstage/usr/share/doc/blit-compositor/README"
    grep -Fq 'blit-compositor [--display name] [--log path]' "$cstage/usr/share/doc/blit-compositor/README"
    grep -Fq 'GNU General Public License' "$cstage/usr/share/doc/blit-compositor/copyright"
    grep -Fq 'either version 3 of the License, or (at your' "$cstage/usr/share/doc/blit-compositor/copyright"
    if dpkg-deb --contents "$compositor_package" | grep -E -f "$root/tools/release/runtime-entrypoints.pattern" >/dev/null; then
        echo "PACKAGE_ARTIFACT_FAIL shell implementation or launcher in blit-compositor" >&2
        exit 1
    fi
    compositor=checked
fi
# The manual pages are the repository's, with the package's version in
# their title line.
for page in blit.8 blit.env.5 blit-update-helper.8 blit-report.8; do
    installed="$stage/usr/share/man/man${page##*.}/$page.gz"
    cmp -s <(git -C "$root" show "$documentation_commit:man/$page" | sed "s/@VERSION@/$release/") \
        <(gzip -dc "$installed" 2>/dev/null) || {
        echo "PACKAGE_ARTIFACT_FAIL manual page missing or differs from recorded commit: $page" >&2
        exit 1
    }
done
if dpkg-deb --contents "$package" | grep -E -f "$root/tools/release/runtime-entrypoints.pattern" >/dev/null; then
    echo "PACKAGE_ARTIFACT_FAIL shell implementation or launcher present" >&2
    exit 1
fi

# A release manifest records package_sha256 as evidence, which is only
# evidence if the package can be rebuilt and checked.  It could not be until
# packaging/build-deb.sh pinned SOURCE_DATE_EPOCH: dpkg-deb stamped the ar
# container with the build time, so two builds of an identical tree differed.
# The rebuild is off by default because it costs a full package build; the
# release ritual runs it once.
reproducible=skipped
if [ "${BLIT_GATE_REBUILD:-0}" = 1 ]; then
    negative=$(mktemp "${TMPDIR:-/tmp}/blit-package-negative.XXXXXX")
    if BLIT_HIBR_ROOT= "$root/packaging/build-deb.sh" \
           "$(dirname "$negative")" >"$negative" 2>&1; then
        echo "PACKAGE_ARTIFACT_FAIL package build accepted missing BLIT_HIBR_ROOT" >&2
        rm -f "$negative"
        exit 1
    fi
    grep -q 'BLIT_HIBR_ROOT is required for a package build' "$negative" || {
        echo "PACKAGE_ARTIFACT_FAIL missing-Hibr rejection was not explicit" >&2
        rm -f "$negative"
        exit 1
    }
    rm -f "$negative"
    rebuild=$(mktemp -d "${TMPDIR:-/tmp}/blit-package-rebuild.XXXXXX")
    if BLIT_HIBR_ROOT=${BLIT_HIBR_ROOT:-} \
       BLIT_PACKAGE_DOCUMENTATION_COMMIT="$documentation_commit" \
       "$root/packaging/build-deb.sh" \
           "$rebuild" >/dev/null 2>&1 &&
       [ -f "$rebuild/$(basename "$package")" ]; then
        rebuilt_hash=$(sha256sum "$rebuild/$(basename "$package")" |
                       awk '{print $1}')
        if [ "$rebuilt_hash" != "$actual_hash" ]; then
            echo "PACKAGE_ARTIFACT_FAIL a rebuild of the same tree produced" \
                 "$rebuilt_hash, not $actual_hash" >&2
            rm -rf "$rebuild"
            exit 1
        fi
        if [ "$compositor" = checked ] &&
           ! cmp -s "$compositor_package" "$rebuild/$(basename "$compositor_package")"; then
            echo "PACKAGE_ARTIFACT_FAIL a rebuild of the same tree produced" \
                 "a different $(basename "$compositor_package")" >&2
            rm -rf "$rebuild"
            exit 1
        fi
        reproducible=yes
    else
        echo "PACKAGE_ARTIFACT_FAIL the rebuild did not produce a package" >&2
        rm -rf "$rebuild"
        exit 1
    fi
    rm -rf "$rebuild"
fi

printf 'PACKAGE_ARTIFACT_PASS version=%s sha256=%s reproducible=%s compositor=%s breaks=hibr<<%s,blit-compositor>>self conflicts+replaces=steamer,blit-gamescope elf=stack-RW,relro release_keys=%s\n' \
    "$version" "$actual_hash" "$reproducible" "$compositor" "$hibr_frame_v5" "$(echo $expected_keys | wc -w)"
