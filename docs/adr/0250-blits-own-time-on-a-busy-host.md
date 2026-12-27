# ADR 0250: Blit's own time, on a busy host

- Status: accepted
- Date: 2026-12-27
- Scope: `src/blit_own_time.h`, `performance.own` in `GET
  /v1/diagnostics/runtime`, the gates that judge Blit by a time limit

## Context

Blit's gates move to a test box on a shared server. A limit in wall time
fails there when the host is busy: `frame_rate_gate` did about once in five
runs at a load of 7 on 4 processors ("30.968 > 20.000 ms", where 3 to 9 is
usual). Such a failure sends good work back and nobody knows why. A limit made
larger would let a slow Blit through.

## Options considered

1. **CPU time.** It does not wait for a processor, but it also leaves out
   every lock, sleep, fsync and blocking call, the faults several of these
   gates were written for.
2. **One good window of several.** A stall once a second is in every other
   half-second window: it would pass always. One window, as it was, missed it
   about every second time.
3. **A calibration loop beside it.** It runs at another moment, adds load, and
   loosens the limit most when the host is busiest.
4. **Counting work.** It does not notice slower work, nor any stall.
5. **Wall time without the waiting for a processor.** The kernel counts, per
   thread, how long it was ready to run and did not
   (`/proc/<pid>/task/<tid>/schedstat`, the second field).

## Decision

Option 5, which an independent review proposed over the first four. No limit
changes. Blit reads its main thread's count around a render, a scan of the
input devices, the panel's update and the loop's working part, and reports
the same figures without the waiting in `performance.own`; the wall figures
stay. A gate judges `own`, in every window it measured, and says both. Where
the kernel does not count, `own` is null and the gate judges wall time: it is
never less strict than before.

The loop's gap leaves out the time asleep in `select()` already. The waiting
of a thread that is waking falls into that sleep, so it is not taken off a
second time.

## Consequences

- A window counts for the frame rate only while the test's program writes
  often enough; too few such windows is "not measured", a failure.
- Not seen as the host's: a helper thread of Blit's that waits for a processor
  while the main one waits for it, a busy disk, processor caches shared with
  others, and, in a virtual machine, what its host takes from all of it.
- Gates of a cadence (a flip in time for its refresh) judge real time by
  design. They need processors of the box's own.
