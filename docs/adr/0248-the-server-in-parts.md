# ADR 0248: the server's source is divided by subject

- Status: accepted
- Date: 2026-12-22
- Scope: `src/blit_server.c` and the headers it includes
- Tracking: Gitea #228

## Context

`blit_server.c` had grown to 36,222 lines, two fifths of the source: the
terminal, sessions, settings, input, sound, HTTP, updates and the loop. New
work already went into headers it includes (`blit_frames.h`, `blit_hud.h`).

## Options considered

1. Separate objects with declared interfaces. Hides each part's state, and
   needs an interface for some 700 functions that share `BlitRuntime`, all at
   once.
2. Parts of one compilation unit, cut where the subjects already changed.
   Nothing is hidden, and nothing about the program changes.

## Decision

Option 2. Each part is a header whose first comment names its subject and
says "Part of blit_server.c". The server includes each once, where its text
stood. `blit_state.h` is the types; `blit_server.c` keeps start and stop, the
event loop and what joins the parts. A part may use what is included before
it, or declares it first, as before.

A part that comes to need few of the others' functions is a candidate for
option 1, one at a time.

## Consequences

- `blit_server.c` is 2,877 lines; the largest part is `blit_sessions.h`.
- History before this follows a line with `git log -S` or `git blame -C`.
- Line numbers in older records are of the file as it was then.
- `main` and `blit_kms_present` are still long; this moved text only.

## Evidence

- The preprocessed source and TCC's object file are the same bytes before and
  after the division.
- `dead_code_gate` covers the parts as it does the sources.
