# ADR 0247: the event loop sleeps until something is due

- Status: accepted
- Date: 2026-12-22
- Scope: the server's event loop, its signals and worker threads, the loop gap diagnostics
- Tracking: Gitea #226

## Context

The loop never slept longer than 10 ms, so a server with a still screen woke
98 times a second and took 0.9% of a core. The deadlines that matter
(animation, pointer, panel, settings, held input, frame barriers) already set
the wait themselves; four things had only the tick: a console switch and a
shutdown whose signal came between the check and select(), a program that
ended, and the answer to a settings request once its save was on disk. The
device opener and the glyph importer each had a pipe of its own.

## Options considered

1. A longer tick and nothing else. Every one of the four is late by up to the
   tick.
2. signalfd and eventfd per source. One descriptor and one drain each.
3. One wake-up for all of them; the pass that follows looks at everything, as
   every pass already does.

## Decision

Option 3. `loop_wake()` writes a byte to the one pipe select() reads. It is
async-signal-safe. SIGINT, SIGTERM, SIGCHLD, the console's SIGUSR1 and SIGUSR2
(through `blit_vt_set_wake`), the settings writer, the device opener and the
glyph importer call it. The opener's and importer's own pipes are gone.

The wait is `BLIT_IDLE_WAIT_MS`, 250 ms, less whatever deadline is sooner.
What must happen sooner than that is a descriptor, a wake or a deadline. What
is only looked at in passing, every timeout of a second or more, may be up to
250 ms late.

The loop gap (`last_loop_gap_ms` and its maxima, the panel's figure) is the
time a pass was busy. It used to include the sleep, which 10 ms hid.

## Consequences

- A new worker or signal calls `loop_wake()`; a new deadline under 250 ms goes
  in the wait. One that does neither is late by up to a quarter of a second,
  not lost.
- Display hotplug, scanned by its own thread, is taken up within 250 ms.

## Evidence

- `performance_floor_gate`: at most 6 wake-ups a second, with and without
  silent sessions.
- The console, session lifecycle, settings, device-opening and glyph import
  gates.
