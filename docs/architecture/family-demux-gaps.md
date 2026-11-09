# Caste demux — locked points

Companion to `docs/architecture/family-demux.md`. These points are
decided. A build session must not invent alternatives.

## 1. Where actor_id must appear

A unit `actor_id` is 1:1 with an entity body. It is not the
session account. On entity frames it is present on snapshot,
delta, command, capability-request, RESULT, REJECT, and on
desire and inspect envelopes that are about a body.

A frame with no `actor_id` is the system frame of that
connection. Spawn, death, desires, and inspection use it. It
does not mean the connection is a one-body agent.

## 2. View filtering

Communication delivers entity views for the unit `actor_id`s on
the connection that `caste.id` selected. The worker demuxes by
`actor_id`. Every connection receives the system frame. Entity
views are one per live unit. A ready connection stays open to
births.

## 3. Roster mapping

The worker holds, per slot, the unit `actor_id`s of that caste.
That set is the roster. It starts empty. Login does not `ENTER`
and does not insert `actor_id` rows. `spawnunit` and unit death
change it. `spawnunit` is action 20 and takes `caste.id`. The
worker updates the roster only from type 16 frames.
`caste` and `worker_slot` do not store the roster.
There is no `family` table and no `family_actor`.

## 4. Connections

One `agentworker`, one TCP connection per loaded slot, at most
the compiled slot count (8). The host picks the lowest empty
slot. Units of that script share the connection. Script login
is only type 2. A type 3 frame is refused. One agent key has
one connection per caste row. A second socket is accepted.
`caste.id` selects the connection. The slot does not.
`agent.id` and `caste.id` can numerically collide, and that
collision does not select a socket. The same script in two
slots is two ordinals.

The load line is `load <key> <script>`, `load <key> <script>
<ordinal>`, or `load <key> <script> new`. Unload is
`unload <key> <caste_type>-<ordinal>` and keeps the caste row.
`drop <key> <caste_type>-<ordinal>` deletes it. Type 2 does not
`ENTER`. A type 3 frame is refused. There is one worker binary.
After HELLO the worker sends type 15 (`caste_id`, reserved 0).
Birth and death are type 16. `caste.id` is not inside `LGN1`.

## 5. Return path

RESULT and REJECT for a body carry the unit `actor_id`. The
worker matches the inbound result to the outstanding request of
that `actor_id` (resume-token plus `actor_id`). A result for an
`actor_id` the worker does not own is ignored.

## 6. Capability-request identity

`:agent-id` is the authenticated agent account. It is not the
body.

`:actor-id` is the body this request is for, when the request is
about a body. The system frame omits it. Do not overload
`:agent-id` to mean the body. `proto_comp_identity.family_id`
stays 0. `caste_id` on that record is `caste.id`. Script login
does not `ENTER`.
