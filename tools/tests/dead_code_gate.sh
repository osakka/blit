#!/bin/sh
# No function, table or prototype in a source file that nothing uses (#229).
# TCC does not say so; the host compiler does, as analysis only (ADR 0001).
# The server's own parts are headers (ADR 0248: "Part of blit_server.c") and
# count as it does. Any other header may serve another source.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
command -v gcc >/dev/null 2>&1 || { echo "DEAD_CODE_SKIP needs gcc"; exit 77; }
cflags=$(tools/build-flags.sh --cflags server)
parts=$(grep -l 'Part of blit_server\.c' src/*.h | sed 's/\./\\./g' | paste -sd'|')
[ -n "$parts" ] || { echo "DEAD_CODE_FAIL no part of blit_server.c found: this check is stale" >&2; exit 1; }
found=
for source in blit_server blit_kms blit_raster blit_font blit_vt blit_update_helper; do
    # -O0 without -fsyntax-only: unused functions are found after parsing.
    # shellcheck disable=SC2086
    said=$(LC_ALL=C gcc -O0 -c -std=gnu99 -Wunused-function -Wunused-const-variable \
        -DBLIT_BUILD_VERSION='"0"' -DBLIT_HIBR_VERSION='"0"' -DBLIT_HIBR_ABI=1 \
        $cflags -o /dev/null "src/$source.c" 2>&1) || { echo "$said" >&2; echo "DEAD_CODE_FAIL $source does not compile" >&2; exit 1; }
    found="$found$(echo "$said" | grep -E "^(src/[a-z_]+\.c|$parts):.*(defined but not used|never defined)" || true)"
done
if [ -n "$found" ]; then
    echo "$found" >&2
    echo "DEAD_CODE_FAIL" >&2
    exit 1
fi
echo "DEAD_CODE_PASS sources=6 parts=$(echo "$parts" | tr '|' '\n' | wc -l)"
