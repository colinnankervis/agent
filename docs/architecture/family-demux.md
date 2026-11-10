# Caste demux (agent)

Companion to protocol `docs/architecture/family-demux.md`.

## Worker demux

One `agentworker` has one TCP connection per loaded slot. The host chooses the lowest empty slot. The slot is a reusable grid cell and is not the routing id. `caste.id` selects the connection. The roster starts empty. One script may own several bodies, and those bodies share the slot's connection.

The slot publishes one view. The snapshot tail is the earliest admitted actor when the roster has one, otherwise the HELLO account. Affordances for every admitted unit are kept. A non-earliest affordance update is stored in the worker's per-actor table and does not replace the flat list. The earliest actor updates both. `send_actions` and the one cargo pack stay on `admitted[0]` when the caste has a body. Units have no ECS inventory pack, so a live unit's carrying count is 0. The script probes a body through the per-actor table and `agent_self_actor_slot`. It does not call `agent_self`.

The script sends at most one capability per published generation and round-robins which ready body gets it. The simulation applies one action from that session per tick. The session has one capability annex.

## Spawn and death

Birth and death arrive as `PROTO_VIEW_ROSTER` (type 16, 24 bytes) on the connection. Lisp attaches or drops cognitive state for that body. The script stays loaded when the last body is gone. Login does not create a body. `spawnunit <caste_id> <x> <y>` is action 20. It takes `caste.id`. See `agent-spawn.md`.

## Login

Script login is only type 2. A type 3 frame is refused. One agent key may have one live login per caste row. The same script may run in several slots under that key, each with its own ordinal and its own connection. There is no second worker program. After HELLO the worker sends `PROTO_VIEW_CASTE` (type 15, 8 bytes) with `caste.id`. `caste.id` is not inside `LGN1`.

On a caste socket a capability payload is a CAP1 header (16 bytes: magic, reserved 0, `actor_id`) followed by the s-expression. Anything else is rejected. The header actor must be admitted and non-zero. Communication stores the s-expression alone in the session annex. The harvest sexp puts that same body id in `:agent-id`. It has no `:actor-id` field. Communication does not parse the sexp. Echoes match the resume-token. The echo record does not carry `actor_id`, so the token includes the body id and must be unique per body.

## Inter-caste

Low-bandwidth messaging between co-located workers is not built.
