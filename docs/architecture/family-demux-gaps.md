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

`caste.id` selects the connection. That connection publishes one
view. The snapshot tail is `admitted[0]` when the roster is not
empty, otherwise the HELLO account. Communication keeps
affordances for every admitted unit. A non-earliest update is
recorded in the worker's per-actor table only. The earliest actor
updates the flat list and the table. The legal-action observer
and the one cargo pack stay on `admitted[0]`. That frame is the
earliest body's pack. Other admitted packs stay on the worker's
per-actor rows. Carrying for a body is that row's count. A ready
connection stays open to births.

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
Birth and death are type 16. Type 15 is 8 bytes. Type 16 is 24
bytes. `caste.id` is not inside `LGN1`. A bare load with two or
more unplaced rows of that script is status 4 `ambiguous`. The
worker opens `scripts/<script>.lisp`, and that file loads the
sibling fasl. Both files are required.

## 5. Return path

RESULT and REJECT echo the resume-token. The worker matches that
token. The echo record does not store `actor_id`. Harvest puts
the body id in the token. A token has to be unique per body.

## 6. Capability-request identity

On a caste socket the payload is a CAP1 header (magic, reserved
0, `actor_id`, 16 bytes) and then the s-expression.
Communication rejects any other shape on that socket. The header
actor must be admitted and non-zero. The annex given to the
simulation is the s-expression alone. The simulation applies the
action as the header actor.

The harvest s-expression stores that body id in `:agent-id`. It
has no `:actor-id` field. Communication does not parse the
s-expression. `proto_comp_identity.family_id` stays 0.
`caste_id` on that record is `caste.id`. Script login does not
`ENTER`.

One session has one capability annex. The simulation applies one
action from that session per tick. The script sends one
capability per published generation and round-robins the ready
bodies.
