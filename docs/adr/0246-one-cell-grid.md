# ADR 0246: one cell grid, its rows reached through a table

- Status: accepted
- Date: 2026-12-22
- Scope: terminal and API cell storage, scrolling, scrollback, the renderers' view of a surface
- Tracking: Gitea #224, #225

## Context

A surface kept nine arrays, one per cell field, at the largest grid (512 x
160), the same nine again for the alternate screen, and a third shape for a
scrollback line. Twenty-four functions cleared or copied all nine by hand, so
a new field had to be added in each. One of the nine, `cells`, was a `char`
shadow of `codepoints` that nothing displayed.

A scroll copied every row's full 512 columns at 88 bytes a cell: 2.9 MB a line
at 65 rows. On the build host scrolling text ran at 0.18 MB/s against 13.7 for
the same text on a page that did not scroll, whatever the compiler, and
`cat` of 2.2 MB took 12.1 s of a whole core.

## Options considered

1. Copy only the surface's width. Smaller, but still a copy of the screen for
   every line, and the nine arrays stay.
2. A ring over whole-screen storage. A full-screen scroll is free; a scroll
   region, insert or delete line still copies.
3. One cell record in rows reached through a table. Any whole-width row move
   is a move of table entries.

## Decision

Option 3, in `src/blit_grid.h`:

- `BlitCell` (24 bytes) is every field of a cell. `BlitRow` points at a row's
  cells and at its combining marks, which are allocated only for a row that
  has one. Clear, copy, add a mark and rotate are functions there, once.
- A surface has two row tables, the screen shown and the one put aside, over
  one block of cells. Changing screens exchanges the tables. A scrollback line
  is a `BlitRow` of its own.
- Index, reverse index, SU, SD, IL and DL are `terminal_move_rows`. The whole
  width moves by the table; a part of it, between left and right margins,
  cell by cell.
- `BlitKmsSurfaceView.grid` is the surface's own rows, not a copy or a second
  layout. Both compositors read cells from it.

Cells outside a surface's width and height are always clear.

## Consequences

- Scrolling runs at 6.6 MB/s on the same host, half the speed of a still page,
  and the same `cat` takes 0.7 s.
- A surface is 4.0 MB of address space instead of 14.5; a scrollback line is
  24 bytes a column instead of 88.
- A row's marks can fail to allocate. The cell then keeps its base character
  and has no marks.
- A pointer to a cell is good until the next row move, not for the surface's
  life. Nothing keeps one across parsing.
- No API, terminal or pixel change.

## Evidence

- `performance_floor_gate`: scrolling at no less than 0.3 of a still page.
- 300 random streams of 400 steps (margins, insert and delete, both screens,
  DECCRA, DECFRA, combining marks, wide cells, scrollback views, resizes, API
  cells) gave the same cells, marks, cursor, damage, scrollback and snapshot
  JSON at every step as the server at 0c977300; 60 of them under
  AddressSanitizer and UBSan.
- `kms_compose_gate`, `gles_compose_gate`, `rectangle_copy_gate`,
  `emoji_layout_gate`, `surface_damage_gate` and the Arabic and font gates.
