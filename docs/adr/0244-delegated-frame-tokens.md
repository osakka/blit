# ADR 0244: delegated frame tokens (DRAFT, paused)

- Status: paused (draft; no decision)
- Note: paused 2026-11-22 before any decision was written: Hibr found a
  route that may need no Blit protocol (app processes hand frames to Hibr's
  hold server, which already forwards them to Blit on its own client's
  connection). Committed 2026-11-30 so the reading done so far exists once,
  in the repository; the owner decides whether it is resumed or withdrawn.
- Date: 2026-11-22
- Scope: the frame channel (ADR 0202, 0223, 0228's version 5 grammar)

## Context

Hibr ADR 0050 runs every app in a process of its own. Its pictures reach
Blit today through the desktop (`frames serve`, then the console, then,
held, hold's server and each display's hold client). The question was
whether an app process should send its frames to Blit directly, with a
child token the desktop obtains for one window.

## Facts gathered (src/blit_frames.h, docs/api.md at cce73b0f)

- Authority is per Blit session: the hello's token names one session
  (`frame_hello`, blit_frames.h:908-966) and every frame on the connection
  reaches only that session's images (`graphics_image_find(session, ...)`,
  :677). A held desktop on N displays is N Blit sessions, each hold client
  with its own `BLIT_FRAME_TOKEN` (ADR 0202, "Through hold"), so a window
  on two displays is two sessions' images.
- The frame table is server-wide: 32 connections in all
  (`BLIT_FRAME_CLIENTS`, :37), 16 sessions (`BLIT_MAX_SESSIONS`,
  blit_server.c:95). A connection per app would need that raised.
- The session token is 40 hex characters from `getrandom`
  (blit_server.c:18304-18307), compared with `blit_token_equal`
  (blit_token.h:14, SR-11).

## Options considered

Not reached.

## Decision

Not reached.

## Consequences

Not reached.

## Evidence

None: design paused before a gate plan was written.
