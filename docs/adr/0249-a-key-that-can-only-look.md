# ADR 0249: a key that can only look

- Status: accepted
- Date: 2026-12-26
- Scope: the HTTP API's authentication; `src/blit_routes.h`, `openapi/blit-0.1.yaml`

## Context

Blit has one API key and it opens everything: it starts any program, types,
reads the screen and stops the server. The owner wants others to be able to
see whether their desktop runs, through a tool that holds a key. That key must
not be this one.

## Options considered

1. **A list in a proxy in front of Blit.** No change here, but the list is
   away from the calls it is about, a call added to Blit is not weighed
   against it, and the full key is still what the proxy holds.
2. **Keys with roles or scopes.** General, and nobody needs it: more rules to
   get wrong in the one place where a mistake is remote code execution.
3. **One second key, and a mark on each route it opens.** The list is the
   route table itself.

## Decision

Option 3. `BLIT_LOOK_TOKEN` sets the key; unset, there is none. A route it
opens is marked `ROUTE_LOOK` in `blit_routes[]` and `x-look-only-key` in the
API description: `GET /v1/version` and `GET /v1/health`. Every other request
with it is refused with 403, whatever it asks for; a route added later is
closed to it until someone marks it.

- **What may be marked:** a GET whose answer says nothing of what is on the
  screen, what is typed or when, what runs, or whether someone is there.
  Counts of frames and input events are out: asked often, they show when
  someone is typing. So `/v1/diagnostics/runtime` is not marked, nor
  `/v1/displays`, whose power, brightness and revision move with a hand at the
  machine. `/v1/health` was made instead: status, uptime, and the connector
  and size of each display seen since the start, with whether it has failed. A
  display that is switched off or unplugged stays listed without a fault: many
  monitors leave the cable when switched off, so its going would say someone
  went.
- **It is not the full key to any other check.** Admission of a request's body
  (SR-17), uploads and the update route ask for the full key as before, so a
  request with this one is answered from its header block alone.
- **Calls with it are logged:** from where, which route, answered or refused,
  at most 20 lines a second with the rest counted. The route is named from the
  table and the key never.
- **A key that could be more, or guessed, is none:** without `BLIT_AUTH_TOKEN`,
  shorter than 32 characters, or equal to another key, it stays off and the log
  says why. Blit still starts: the display must come up.
- It is not in any session's environment. A session that runs as the server's
  own user can read the server's, and the full key with it, as before.

## Consequences

It is sent in the clear, as the full key is; an encrypted way in is a proxy or
a tunnel on the host itself. Behind a proxy the log's address is the proxy's.
Withdrawing it takes `systemctl restart blit`: the API's restart keeps the
environment. `tools/openapi-look.rb` prints the description of only these calls
as JSON.

## Evidence

`look_only_key_gate` tries every path of the API description with seven methods,
malformed paths, an update, a glyph upload, the stream, a screenshot, a second
request on the connection, two keys at once and half a body: exactly the two
answer. It also checks that their answers do not change when keys are pressed,
the pointer moves and a program prints, the log's lines, the ways the key stays
off, and that no session is given it. `api_schema_gate` holds the marks equal.
