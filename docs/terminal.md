# Terminal reference

What Blit's terminal emulator understands, taken from the code
(`src/blit_terminal_parser.h`: parser `terminal_consume_chunk`, CSI
`terminal_apply_csi`, SGR `terminal_apply_sgr`, OSC `terminal_apply_osc`,
DCS `terminal_apply_string`, Kitty graphics `terminal_apply_kitty`, the Glyph
Protocol `terminal_apply_glyph_protocol`). Where
this page and the code disagree, the code is right and this page is a bug.

Programs started in a session get `TERM=xterm-kitty` and
`COLORTERM=truecolor`. Blit ships no terminfo of its own: install
`kitty-terminfo` (or `ncurses-term`) for programs that look it up.

## At a glance

| Area | Supported |
| --- | --- |
| Colour | 16, 256 and 24-bit truecolour; underline colour (SGR 58/59) |
| Attributes | bold, dim, italic, underline, blink (drawn steady), reverse, hidden, strikethrough, framed (top and bottom only), drop shadow (Blit's SGR 66), icon pen (Blit's SGR 68) |
| Screens | main screen with 1,000 lines of scrollback; alternate screen (47, 1047, 1049) |
| Editing | insert/delete characters and lines, erase, repeat, scroll regions, left/right margins, VT400 rectangle operations including copy (DECCRA) |
| Mouse | X10/normal/button/any-motion tracking; legacy, SGR and SGR-pixel encodings; wheel and horizontal wheel |
| Keyboard | xterm modifier encoding, application cursor and keypad modes, Kitty keyboard protocol flags 1, 2, 4, 8 and 16 |
| Graphics | Kitty graphics protocol (direct transmission, RGB/RGBA/PNG, zlib, placements, in-place edits); Sixel |
| Text | Unicode 15.1 widths, combining marks (16 per cell), colour emoji with Emoji 18.0 sequences, Arabic shaping, Nerd Fonts, Blit icons; the Glyph Protocol's support check and coverage query (no registrations) |
| Other | hyperlinks (OSC 8), notifications (OSC 9, 777), clipboard write (OSC 52), pointer shapes (OSC 22), synchronized output (2026), bracketed paste, focus events, pointer lock (7701) |

## Control characters

| Code | Effect |
| --- | --- |
| BS, HT, CR | As usual; HT stops at the right margin. |
| LF, VT, FF | Line feed; also a carriage return when LNM (mode 20) is set. |
| SO, SI | Invoke G1 / G0. |
| CAN, SUB | Cancel a sequence in progress: a CSI, an ESC sequence, or a control string (OSC, DCS, APC, SOS, PM), which ends without being acted on ([ADR 0239](adr/0239-control-strings-read-by-character.md)). |
| BEL, ENQ, NUL, DEL | Ignored: no bell, no answerback. |
| 8-bit C1 | IND, NEL, HTS, RI, SS2, SS3, DCS, SOS, CSI, ST, OSC, PM, APC, raw or UTF-8 encoded alike; inside a control string a 0x9C that is part of a UTF-8 character is text, not ST (ADR 0239). SOS and PM are read and discarded. |

## Escape sequences

| Sequence | Effect |
| --- | --- |
| `ESC ( 0`, `ESC ) 0`, `ESC * 0`, `ESC + 0` | DEC Special Graphics (line drawing) into G0, G1, G2 or G3; any other final selects ASCII. `ESC -`, `.`, `/` (96-character sets) designate ASCII. |
| `ESC N`, `ESC O` | Single shift: G2 or G3 for the next character. |
| `ESC n`, `ESC o` | Locking shift: G2 or G3 until shifted again. |
| `ESC =`, `ESC >` | Application / normal keypad. |
| `ESC 7`, `ESC 8` | Save / restore cursor, attributes, character sets, origin and wrap mode (per screen). |
| `ESC D`, `ESC M`, `ESC E` | Index, reverse index, next line. |
| `ESC H` | Set a tab stop. |
| `ESC # 8` | Fill the screen with E (alignment test). |
| `ESC c` | Full reset, including keyboard flags, mouse modes, pointer lock, scrollback and the sixel palette. |
| `ESC Z` | Identify (answers as DA1). |

## CSI sequences

| Sequence | Name |
| --- | --- |
| `CSI n @`, `CSI n P` | Insert / delete characters (within left/right margins) |
| `CSI n A` `B` `C` `D` | Cursor up / down / forward / back (`CSI n SP A` .. `D`, ECMA-48's SR, GSM, GSS and FNT, are not: they are ignored) |
| `CSI n E`, `CSI n F` | Cursor next / previous line |
| `CSI n G`, `` CSI n ` `` | Column absolute |
| `CSI r;c H`, `CSI r;c f` | Cursor position (origin-relative under DECOM) |
| `CSI n I`, `CSI n Z` | Tab forward / back |
| `CSI n J`, `CSI ? n J` | Erase in display: below, above, all; 3 erases the scrollback only (the plain form; `CSI ? 3 J` does nothing) |
| `CSI n K`, `CSI ? n K` | Erase in line, 0–2 |
| `CSI n L`, `CSI n M` | Insert / delete lines (within margins) |
| `CSI n S`, `CSI n T` | Scroll up / down (within margins) |
| `LF`, `IND`, `NEL`, `RI`, wrapping | Scroll within the left/right margins when they are set |
| `CSI n X` | Erase characters |
| `CSI n a`, `CSI n e` | Column / row relative |
| `CSI n b` | Repeat the last character (or emoji) |
| `CSI n d` | Row absolute |
| `CSI n g` | Clear tab stop (0) / all (3) |
| `CSI 4 h/l`, `CSI 20 h/l` | Insert mode, new-line mode |
| `CSI ? n h/l` | DEC private modes (below) |
| `CSI … m` | SGR (below) |
| `CSI 5 n`, `CSI 6 n` | Status report, cursor position report |
| `CSI t;b r` | Scroll region |
| `CSI l;r s` | Left/right margins when DECLRMM is set; otherwise save cursor |
| `CSI u` | Restore cursor |
| `CSI 14 t`, `CSI 16 t`, `CSI 18 t`, `CSI 19 t` | Report the text area in pixels, a cell in pixels, the text area in cells, the screen in cells |
| `CSI n SP q` | Cursor style 0–6 (blinking styles are drawn steady, and reported as set) |
| `CSI ! p` | Soft reset |
| `CSI n $ p`, `CSI ? n $ p` | Report a mode's state |
| `CSI n " q` | Character protection |
| `CSI … $ x`, `$ z`, `$ {`, `$ v`, `$ r`, `$ t`, `* x` | Fill, erase, selective erase, copy, change and reverse attributes in a rectangle, attribute change extent |
| `CSI c`, `CSI > c`, `CSI = c`, `CSI > q` | Device attributes (`?62;4;22;28c`), secondary attributes (`>1;10;0c`), unit id (`DCS ! \| 00000000`), version (`Blit(<version>)`) |
| `CSI ? 1;… S` | Sixel graphics attributes (256 registers, 4096×4096) |

### SGR

| Code | Effect |
| --- | --- |
| 0 | Reset |
| 1, 2, 3, 4, 5, 7, 8, 9 | Bold, dim, italic, underline, blink, reverse, hidden, strikethrough |
| 22, 23, 24, 25, 27, 28, 29 | Turn the above off |
| 10, 11–19 | The cell's face (ECMA-48; Gitea #212, ADR 0243 step 4): 11–19 select the face FNT bound to alternative font 1–9 for the cells written after it; with the slot unbound they change nothing (the Linux console's SGR 11 means something else, and programs written for it send it); 10, and 0, go back to the primary text font. The face decides a cell's text glyph only: box drawing, blocks, braille, Powerline, window chrome, Blit's and Nerd's icons and installed glyph sets ignore it, and a glyph the face lacks is drawn by Blit's stack as before. Ask XTGETTCAP `Fnt` before sending it |
| 4:0 – 4:5 | No underline; single, double, curly, dotted, dashed (all drawn as one underline) |
| 30–37, 40–47, 90–97, 100–107 | 16 colours, xterm's: `000000 cd0000 00cd00 cdcd00 0000ee cd00cd 00cdcd e5e5e5`, bright `7f7f7f ff0000 00ff00 ffff00 5c5cff ff00ff 00ffff ffffff` |
| 38, 48, 58 with `;5;n`, `;2;r;g;b`, `:5:n`, `:2:r:g:b` or `:2:CS:r:g:b` | 256 colours and truecolour for text, background and underline |
| 39, 49, 59 | Default text, background and underline colour |
| 51, 51:3, 54 | Framed: a line along the cell's top and bottom edges, 1 px (51) or 3 px (51:3, a Blit extension for a default button's ring), in the underline colour if set, else the foreground; 54 ends it |
| 51:2 | Blit extension: a Slate title bar's top and bottom rows (frame line and highlight, shade and rule) in the cell's pens: foreground, underline colour (white if unset) and half foreground half background, so a title's text cells match the bar glyphs beside them (ADR 0210, 0211) |
| 51:6, 51:7 | Blit extension: a key's bevel across its icon cells (ADR 0237): 51:6 raised, 2 px (1 px in cells under 16 px tall) of the foreground on top and as much of the underline colour (else the foreground) below; 51:7 pressed, the reverse, with the cell's glyph 1 px lower. The key's ends are the `key-left`/`key-right` glyphs in the same pens; the face is the cell's background |
| 51:5 | Blit extension: a rule along the cell's bottom edge only, 1 px, in the underline colour if set, else the foreground: the line under a note's strip (ADR 0210) |
| 66:kind:width:inset, 67 | Blit extension: a drop shadow drawn under the cell's glyph, in the underline colour if set, else the foreground; 67 (or 66:0) ends it. kind 1 right, 2 right from 2 px down (a window's first row), 3 under, 4 under from the 2 px offset (its first cell), 5 the corner; width 1 or 2 px, 2 if left out; inset 1 (default: 1 px in, just outside a Blit frame glyph's line) or 0 (at the cell's edge: the cells beyond a frame that fills its own, a box-drawing border or the outer-edge frame cells of ADR 0214, whose line is on the cell's outermost edge). Colon form only (ADR 0211) |
| 68:v, 69 | Blit extension: the icon pen, the pen Blit's colour icons (U+101000 and up that carry colour) are drawn in, in this cell. v 1 auto (the icon's monochrome shape in the cell's foreground, the background showing through its knockouts), 2 black, 3 white; 69 (or 68:0, or 68 alone) ends it, and an unknown v leaves it alone. Without it an icon is in its own colours. Every other glyph ignores it, and a change redraws the cell only. Colon form only (ADR 0221) |

**A client detects these extensions** from `GET /v1/server`'s `capabilities`:
`sgr-framed` (51, 51:3, 51:5, 51:6, 51:7, 54), `sgr-framed-bar` (51:2, and 51:4 as its
alias), `sgr-shadow` (66, 67) and `sgr-icon-pen` (68, 69), not from the
version.

**SGR 66 to 69 are Blit's own,** in a gap the references we read leave
unassigned (ADR 0211 lists them, ADR 0221 adds 68 and 69); that is not a
survey of every terminal. `66;1;2` is three SGRs, not a shadow, and `68;2`
is two, not a pen. SGR 69 is not DEC private mode 69 (DECLRMM, `CSI ? 69 h`,
below).

**SGR 51 deviates from ECMA-48.** The standard's *framed* draws a frame on
all four sides; Blit draws the top and bottom only. It is for a button's
label and a window's title, whose ends are Blit's cap and stripe glyphs
(ADR 0210); vertical lines round every cell would cut between the
letters. The lines are as
wide as those glyphs' at every cell size: 1 px, and 3 px for 51:3.

### DEC private modes

| Mode | Meaning |
| --- | --- |
| 1 | Application cursor keys |
| 6 | Origin mode |
| 7 | Auto-wrap |
| 9, 1000, 1002, 1003 | Mouse tracking: X10 (presses only, no modifiers), normal, button-event, any-event |
| 1004 | Focus in/out events |
| 1006, 1016 | SGR and SGR-pixel mouse encoding |
| 25 | Show cursor |
| 47, 1047, 1049 | Alternate screen (1049 also saves the cursor and clears) |
| 1048 | Save / restore cursor |
| 66 | Application keypad |
| 69 | Left/right margin mode |
| 80 | Sixel display mode |
| 8452 | Sixel leaves the cursor to the right of the image |
| 2004 | Bracketed paste |
| 2026 | Synchronized output: the pane is not redrawn until the update ends (reported by DECRQM) |
| 7701 | Blit pointer lock (below) |

## OSC

| OSC | Effect |
| --- | --- |
| 0, 1, 2 | Window title (up to 127 bytes) |
| 4 | Query palette colours: each `n;?` pair (n 0–255) is answered with the colour index n paints, as `rgb:rrrr/gggg/bbbb` ended by ST; a set is ignored (below) |
| 8 | Hyperlinks (up to 32 per session) |
| 9, 777 | Desktop notifications |
| 10, 11 | Set or query the default text and background colour |
| 22 | Pointer shape: set, push, pop, query; `none` hides it |
| 52 | Write the clipboard (up to 4 KiB, read through the API); reading is not offered |

## DCS

| Request | Effect |
| --- | --- |
| `DCS … q` | Sixel image |
| `DCS $ q` | Request a setting (DECRQSS): margins, cursor style, SGR with its colours, protection, conformance and others |
| `DCS + q` | Terminal capabilities (XTGETTCAP): name, colours, RGB, size, `Tc`, `bce`, and Blit's `sgr-framed`, `sgr-framed-bar`, `sgr-shadow`, `sgr-icon-pen` (booleans: `DCS 1 + r <hex name> ST` when present, `DCS 0 + r <hex name> ST` otherwise); `Fnt`, a boolean, present where FNT and SGR 10-19 are honoured, and `Fnts`, the faces FNT may bind, `<number>:<id>,...` by number (Gitea #212) |
| `CSI Ps1 ; Ps2 SP D` | FNT (ECMA-48 8.3.53, Gitea #212): alternative font Ps1 (1–9) is the registry face numbered Ps2 (`GET /v1/fonts`, `registry[].number`), if it is one `Fnts` lists; any other number leaves the slot unbound. Both parameters always (kitty reads one-parameter `CSI n SP D` as cursor-back; Blit ignores it). The bindings are the session's; RIS and DECSTR unbind them all |

## APC

An APC whose body begins `25a1;` is the Glyph Protocol (below); any other
APC is Kitty graphics, as it always was.

### Glyph Protocol

The [Glyph Protocol](https://github.com/raphamorim/rio/blob/main/specs/glyph-protocol.md)
(Rio's; also in Ghostty and kitty), v1.18 of 2026-11-19 (SHA-256
`68cc90ed…cda37`, as pinned in [glyph sets](protocols/glyph-sets.md#appendix-c-sources)),
adopted as its specification defines it ([ADR 0243](adr/0243-glyph-multiplexing.md) step 2,
from 0.3.133): a program asks whether the terminal speaks it, and whether a
codepoint will draw, before it prints. Blit answers the support check and
the coverage query; it accepts no glyph registrations. Section numbers are
the specification's.

| Request | Blit's answer |
| --- | --- |
| `ESC _ 25a1;s ESC \` | `ESC _ 25a1;s;fmt= ESC \`: Glyph Protocol, no payload format (§3.3), so no registration is accepted; no `cap` (no `grapheme`). Parameters are ignored. |
| `ESC _ 25a1;q;cp=<hex> ESC \` | `ESC _ 25a1;q;cp=<hex>;status=system ESC \` when a cell holding that character alone draws a glyph of its own in the regular face, and `status=` (empty) when it would draw the replacement glyph or nothing (§5.2). It is the drawing path's own answer, for the current font: the text font, Blit's icons, Nerd symbols, the symbol and maths faces, emoji, the Arabic word face, Unifont, and the PSF (pixel fonts draw their own glyphs first). |
| `q` for the registration block, U+100000-U+1003FF | `status=` empty: no program can register a glyph in Blit, and nothing else draws there (§4). |
| `q` for an installed set's codepoint, U+102000-U+10FFFD | `status=system` in a session whose view holds the set that draws it -- the system's sets and those of the uid the session runs as -- and `status=` empty in any other: another uid's set's codepoints draw exactly what a codepoint never allocated draws ([ADR 0245](adr/0245-installable-glyph-sets.md) §1; [api.md](api.md#installed-glyph-sets)). |
| `q` for Blit's old icon range, U+100000-U+100494 | `status=` empty, though those codepoints still draw the icons that moved to U+101000 ([ADR 0243](adr/0243-glyph-multiplexing.md)): that drawing is for text old programs printed, not coverage to rely on ([glyph sets §9](protocols/glyph-sets.md#9-the-registration-block-and-blits-move)). Use the new codepoints, old + 0x1000 (U+101000-U+101494). |
| `q` for a control, a variation selector or a joiner | `status=` empty: no glyph of its own (§5.3). |
| `ESC _ 25a1;q;grapheme=<hex>,... ESC \` | `ESC _ 25a1;q;grapheme=<hex>,...;reason=unsupported ESC \` (§5.4): Blit does not list `grapheme`; the cluster is echoed only when it parsed (1-32 scalars). |
| `q` with neither or both of `cp` and `grapheme`, two `cp`, a `cp` that is not hex, a surrogate or past U+10FFFF | `ESC _ 25a1;q;reason=malformed_query ESC \`, with `cp=` echoed only for a surrogate (§5.4). |
| More than 256 lookups by one session in a second | `ESC _ 25a1;q;cp=<hex>;reason=unknown ESC \` for the rest of that second (§5.4: a lookup may draw the glyph, so the work is bounded). |
| `ESC _ 25a1;r;cp=<hex>;... ESC \` | Rejected (§6.2), as an empty `fmt=` says: `status=1;reason=unsupported_format` in the block, `reason=out_of_namespace` outside it. `reply=0` sends nothing. |
| `ESC _ 25a1;c[;cp=<hex>] ESC \` | `status=0`: the glossary is always empty (§7.2); `reason=out_of_namespace` for a `cp` outside the block. `reply=0` sends nothing; `reply=2`, only a failure. |

- **Detection.** Send `s` then DA1 (`CSI c`); replies come in request
  order, so `s`'s arrives before DA1's (§3.4, §5.5). DA1 and XTGETTCAP are
  unchanged.
- **Framing.** `ESC _` or C1 APC, ended by `ESC \` or C1 ST (raw or UTF-8
  encoded, as every control string); BEL does not end an APC. Replies are
  7-bit, and `cp` is echoed as lowercase hex with no leading zeros, however
  it was sent (uppercase hex and leading zeros are read).
- **Never echoed (SR-4).** A reply holds the framing, the specification's
  key and reason names and hex printed from a parsed number, nothing a
  program sent. A message holding any byte outside printable ASCII (CR, LF,
  NUL, BEL, ...), an unknown verb, or an `s`, `q` or `c` over 1024 bytes is
  dropped with no reply; an `r` over the 16 KiB APC buffer is rejected from
  the keys before its payload. Unknown keys are ignored (§11).

## Mouse, paste, focus and keyboard

- **Mouse:** button presses, releases, motion and the wheel (64/65, and
  66/67 for horizontal) with Shift, Alt and Ctrl. With no tracking mode the
  wheel scrolls back through history and a click focuses the pane. In
  pixel mode, motion is reported at most once a frame (16.7 ms).
- **Bracketed paste:** text pasted through the API in `paste` mode arrives
  wrapped in `CSI 200~ … CSI 201~`.
- **Focus:** `CSI I` / `CSI O` when the focused pane changes (mode 1004).
  Input leaving Blit counts too: when Blit hands physical input to another
  VT, the focused session gets `CSI O` after the releases of the keys and
  buttons it held, and `CSI I` when Blit takes input back.
- **Keyboard:** xterm encoding of modified keys (`CSI 1;5A` and so on),
  F1–F20, application cursor and keypad modes. The Kitty keyboard protocol
  is supported with flags 1 (disambiguate), 2 (report event types), 4
  (report alternate keys), 8 (report all keys as escape codes) and 16
  (report associated text), with its push/pop/query stack per screen. With flag 4 a key sent as an escape code
  is `CSI key:shifted:base ; modifiers u`: the shifted key only while Shift
  is held, and the base-layout key, the key at the same physical position
  on a US PC-101 layout (Blit reads evdev codes, which name positions); each
  is left out when it equals the key, with an empty shifted field kept
  before a base (`CSI 122::121;1u`). Functional keys have no alternates;
  text typed without modifiers stays text unless flag 8 is set. With flags
  8 and 16 a press or repeat that types text carries it as a third field of
  code points, `CSI key ; modifiers ; text u` (`CSI 223;1;92u`: the ß key
  with AltGr typing a backslash): the text the key types on the device's
  layout, with Shift, AltGr and CapsLock, and a keypad key's operator, or
  its digit with NumLock on. A release, a chord with Ctrl, Alt or Super, a
  functional key and control characters carry no text.
- **Pointer lock (mode 7701, [ADR 0198](adr/0198-pointer-lock.md)):** a game
  or emulator in the focused pane can capture the mouse and receive raw
  movement as `CSI < b;dx;dy M`. Blit releases it when the pane loses focus,
  the program exits or resets, or input goes unread for 2 seconds, and
  says so with `CSI ? 7701;2 $ y`.

## Kitty graphics

| Item | Supported |
| --- | --- |
| Actions | `a=t` transmit, `a=T` transmit and show, `a=p` place, `a=d` delete, `a=q` query (PNG too), `a=f` with `r=1` edit the image in place ([ADR 0200](adr/0200-kitty-images-change-in-place.md)); `a=p`, `a=d` and `a=q` need no data section |
| Transmission | Direct (`t=d`), in chunks (`m=1`) |
| Formats | `f=24` RGB, `f=32` RGBA, `f=100` PNG; `o=z` zlib compression |
| Placement | source rectangle `x y w h`, cell offset `X Y`, size in cells `c r` or, a Blit extension from 0.3.127, in pixels `W T` (width and height together, 1–16384, never with `c` or `r`: a picture at an exact size, such as a program's scaled video), layer `z`, placement id `p`, `C=1` to keep the cursor |
| Replacing | transmitting to an existing id replaces its pixels and keeps its placements |
| Delete | `a i z c p q x y`, and their capitals to free the image too. Each is counted by letter in the session's `graphics_diagnostics.deletes`, with the images capitals freed in `delete_freed`, and traced as `kitty_delete`; an image freed any other way (eviction, a failed upload) is traced as `image_freed` with its reason |
| Replies | `OK`, or an error for every failure (`EINVAL`, `ENOENT`, `ENOSPC`, `EFBIG`, `ENOMEM`); only to a request with `i=`; `q=1` hides OK, `q=2` hides everything |
| Frames by descriptor | A program in a session can send an image's pixels as a sealed memfd over `BLIT_FRAME_SOCKET` instead of base64, and place and delete it with Kitty escapes ([ADR 0202](adr/0202-local-frames-by-descriptor.md)). Local only: over ssh, pictures stay Kitty escapes |
| Held by synchronized output | An image deleted by capital letter (`d=I`, `d=A`, ...) inside a `CSI ? 2026 h` update stays drawn, though the program can no longer find it, until the update ends ([ADR 0213](adr/0213-graphics-ledger-blink-counters-and-held-pictures.md)); a whole-output redraw mid-update then shows the held picture, not a hole |
| Observing | Every transmit, place, delete and free goes in the graphics ledger (`GET /v1/diagnostics/graphics-ledger`), and a picture that vanishes from presented frames and returns is counted as a blink in `graphics_blink_events` and `graphics_blink_frames` |
| Limits | 4096 pictures and 16384 placements per session (shared with Sixel), bounded by picture memory -- 256 MiB per session and a quarter of RAM, at most 2 GiB, across sessions (ADR 0226); 4096×4096 pixels, 64 MiB per image |

Images scroll with their text and are clipped at the edge of the pane.

## Sixel

Sixel images with HLS and RGB colour, 256 colour registers per session
(VT340 colours for the first 16), raster attributes, repeat, transparent
background (`P2=1`), display mode (80) and cursor placement (8452).

## Text

- Character widths follow Unicode 15.1, shared with Hibr.
- Combining marks, variation selectors and zero-width joiners attach to the
  previous cell (up to 16 per cell).
- Colour emoji: sessions created with `text_layout: "emoji"` get the full
  Emoji 18.0 sequence set (5,244 sequences: ZWJ families, flags, skin tones)
  laid out as two-cell clusters. The default `scalar` layout keeps the
  classic one-character-per-cell behaviour.
- Arabic letters are shaped with HarfBuzz and drawn from the Arabic
  companion fonts, with Arabic-Indic digits. Bidirectional ordering is the
  application's job; Blit sets `DT_BIDI=on` so Hibr does it.
- Invalid UTF-8 becomes U+FFFD.
- Glyphs come from the selected font and the glyph stack around it --
  Blit's own icons and colour emoji ahead of it, Nerd Font symbols, Arabic
  and Unifont after -- in the order the
  [font reference](font-reference.md#families-and-sizing) gives.

## Limits

| Item | Limit |
| --- | --- |
| Grid | 512 columns × 160 rows |
| Scrollback | 1,000 lines, main screen only |
| OSC, APC (one Kitty chunk) | 16 KiB |
| A Glyph Protocol `s`, `q` or `c` | 1024 bytes; 256 coverage lookups a second per session |
| DCS (a sixel image) | 8 MiB; a larger one is refused whole |

## Known gaps

What Blit does not do, and why:

- **No bell.** There is nothing to ring; a desktop that wants one can watch
  its own output.
- **No OSC 4 / 104 palette changes.** OSC 4 queries are answered; a set
  (`OSC 4 ; n ; spec`) and OSC 104 are ignored. Colours are resolved when
  text is written, so there is no per-session palette to change: a change
  could only affect new text, and doing it properly means keeping palette
  indices per cell.
- **OSC 52 writes the clipboard but never reads it**, so a program cannot
  read what another one copied. Only the `selection;base64` form is kept
  (the selection zero or more of `c p q s 0-7`, the data base64, at most
  4095 bytes in all): a set that is not, or is cut short, is not stored and
  the clipboard stays as it was (security review SR-23).
- **Kitty:** only direct transmission (`t=d`). File, temporary-file and
  shared-memory transmission would let a program make Blit, which runs as
  root, read a path of its choosing; frames by descriptor (above) are the
  local fast path instead. No animation, no Unicode placeholders.
- **Underline styles** (double, curly, dotted, dashed) are understood and
  drawn as a single underline.
