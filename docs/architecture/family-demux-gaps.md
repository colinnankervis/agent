# Family demux — locked points

Companion to `docs/architecture/family-demux.md`. These points are
decided. A build session must not invent alternatives. The older
"one TCP connection per family" end state is withdrawn.

## 1. Where actor_id must appear

`actor_id` is 1:1 with an entity body. On entity frames it must be
present on:

- snapshot and delta (the observing body)
- command and capability-request (the acting body)
- RESULT and REJECT (the acting body)
- desire and inspect envelopes that are about a body

A frame with no `actor_id` is the system frame of that connection.
Every slot has a system frame, including a slot whose roster is
empty and including a type 2 slot. It is the script's channel for
spawn, death, desires, and inspection. It does not mean "this
connection is a singleton."

## 2. View filtering

Communication delivers entity views for the `actor_id`s on the
connection that `caste_id` selected. The worker receives that
slot's stream and demuxes by `actor_id`. Communication does not
pre-filter a family down to a single body before choosing a
connection. A slot with one body still uses the same frames. An
over-mind is one type 3 load per family. It receives the system
frame and no entity views.

## 3. Roster mapping

The worker holds, per slot, the `actor_id`s that share that slot's
`caste_id`, and the entity each maps to. That set is the roster.
Its size is 0..N. Login does not insert `actor_id` rows. Spawn
and death do. `family_actor` is not the live roster. One script
may own several `actor_id`s. The demux key inside the connection
is `actor_id`, not the connection and not `caste_type`.

## 4. Connections

One `agentworker`, one TCP connection per slot, at most the
compiled slot count (8). Units controlled by that slot's script
share the connection. A type 2 key has one live connection in the
game. A type 3 key has one connection per loaded copy, and those
copies may sit on several workers. `caste_id` is unique in the
family and selects the connection. The same script in two slots
is two `caste_id`s.

Phase 1 is the halfway step already built: empty slots, one
connection per slot, GM `load` / `unload`, login forced to type 2,
no entity fan-out. Phase 2 adds type 3 logins and the system frame
plus entity frames. It does not add a family-worker binary.

## 5. Return path

RESULT and REJECT for a body carry the `actor_id` of the body that
sent the request. The worker matches the inbound result to the
outstanding request of that `actor_id` (resume-token plus
`actor_id`). A result for an `actor_id` the worker does not own
is ignored.

## 6. Capability-request identity

`:agent-id` is the authenticated identity (the agent account or
the family). It is not the body.

`:actor-id` is the body this request is for, when the request is
about a body. The system frame omits it. Do not overload
`:agent-id` to mean the body. The script selects the `actor_id`
from the roster it was given.
