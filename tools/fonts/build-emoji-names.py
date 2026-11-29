#!/usr/bin/env python3
"""Gitea #214: the `emoji` glyph set's names file, generated from Unicode's
emoji-test.txt by the emoji name rule (docs/protocols/glyph-sets.md, 3.3).

    tools/fonts/build-emoji-names.py           write assets/fonts/emoji-names-<version>.json
    tools/fonts/build-emoji-names.py --check   fail unless the file is what this writes

Entries marked fully-qualified or component, each a name and its codepoint
sequence. A line's name (the text after the emoji and its version) becomes
a name: `#` becomes ` number sign ` and `*` ` asterisk `; NFKD, then
everything outside ASCII dropped; lowercased; every run of characters that
are not a-z or 0-9 one `-`, none at either end. Two lines that make one name
fail the generator rather than one being chosen (the rule's MUST).

The file is the runtime's: {"format": "blit-emoji-names", "version": "18.0",
"names": {"<name>": "<hex> <hex> ...", ...}} with names in bytewise order,
read once at start by src/blit_glyph_sets.h."""
import json
import pathlib
import re
import sys
import unicodedata

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'assets/unicode/emoji-18.0/emoji-test.txt'
STATUSES = ('fully-qualified', 'component')
NAME = re.compile(r'[a-z0-9][a-z0-9_-]{0,95}')


def emoji_name(text):
    text = text.replace('#', ' number sign ').replace('*', ' asterisk ')
    text = unicodedata.normalize('NFKD', text).encode('ascii', 'ignore').decode('ascii').lower()
    return re.sub(r'[^a-z0-9]+', '-', text).strip('-')


def build():
    version, names = None, {}
    for number, line in enumerate(SOURCE.read_text(encoding='utf-8').splitlines(), 1):
        if line.startswith('# Version:'):
            version = line.split(':', 1)[1].strip()
        if not line or line.startswith('#'):
            continue
        points, rest = line.split(';', 1)
        status, comment = rest.split('#', 1)
        if status.strip() not in STATUSES:
            continue
        # "# 😀 E1.0 grinning face": the emoji, its version, the name.
        words = comment.strip().split(' ', 2)
        if len(words) != 3 or not re.fullmatch(r'E\d+\.\d+', words[1]):
            raise SystemExit(f'{SOURCE}:{number}: no name after the emoji and its version')
        name = emoji_name(words[2])
        if not NAME.fullmatch(name):
            raise SystemExit(f'{SOURCE}:{number}: {words[2]!r} makes {name!r}, outside the name grammar')
        sequence = ' '.join(format(int(p, 16), 'x') for p in points.split())
        if len(points.split()) > 32:
            raise SystemExit(f'{SOURCE}:{number}: a sequence over 32 codepoints')
        if name in names:
            raise SystemExit(f'{SOURCE}:{number}: {name!r} is also {names[name]}: two lines make one name')
        names[name] = sequence
    if not version or not re.fullmatch(r'\d+\.\d+', version):
        raise SystemExit(f'{SOURCE}: no Version line')
    return version, dict(sorted(names.items(), key=lambda item: item[0].encode()))


def main():
    version, names = build()
    out = ROOT / f'assets/fonts/emoji-names-{version}.json'
    text = json.dumps({'format': 'blit-emoji-names', 'version': version, 'names': names},
                      ensure_ascii=True, separators=(',', ':')) + '\n'
    if sys.argv[1:] == ['--check']:
        if not out.exists() or out.read_text() != text:
            raise SystemExit(f'{out.relative_to(ROOT)} is not what tools/fonts/build-emoji-names.py writes; run it')
        print(f'EMOJI_NAMES_CHECK_PASS version={version} names={len(names)}')
        return
    out.write_text(text)
    longest = max(names, key=len)
    print(f'{out.relative_to(ROOT)}: {len(names)} names, the longest {len(longest)} characters, '
          f'the longest sequence {max(len(s.split()) for s in names.values())} codepoints')


main()
