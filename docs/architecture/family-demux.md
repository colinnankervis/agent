# Caste demux (agent)

Companion to protocol `docs/architecture/family-demux.md`.

## Worker demux

One `agentworker` has one TCP connection per loaded slot. The host chooses the lowest empty slot. The slot is a reusable grid cell and is not the routing id. `caste.id` selects the connection. The roster starts empty. One script may own several bodies, and those bodies share the slot's connection.

Each generation on that socket is one view bundle. Roster birth and death are stored before the bundle. The bundle has one entry per admitted actor, addressed by `actor_id`. Each entry carries that body's agent version, afford row, and cargo. The worker keeps one front buffer per roster slot. Two bodies do not share a view. Cells and objects in an entry may still be the whole image.

The script reads each body's front and keeps a private sketch per actor. Every ready body may send, at most one capability for that actor in that generation. Communication accepts one unacknowledged command per actor. The simulation applies every command already queued for the session, and drops a second command for an actor already applied in that drain. The session has sixteen capability annexes, one per actor.

## Spawn and death

Birth and death arrive as `PROTO_VIEW_ROSTER` (type 16, 24 bytes) on the connection. Lisp attaches or drops cognitive state for that body. The script stays loaded when the last body is gone. Login does not create a body. `spawnunit <caste_id> <x> <y>` is action 20. It takes `caste.id`. See `agent-spawn.md`.

## Login

Script login is only type 2. A type 3 frame is refused. One agent key may have one live login per caste row. The same script may run in several slots under that key, each with its own ordinal and its own connection. There is no second worker program. After HELLO the worker sends `PROTO_VIEW_CASTE` (type 15, 8 bytes) with `caste.id`. `caste.id` is not inside `LGN1`.

On a caste socket a capability payload is a CAP1 header (16 bytes: magic, reserved 0, `actor_id`) followed by the s-expression. Anything else is rejected. The header actor must be admitted and non-zero. Communication stores the s-expression alone in that actor's annex. The harvest sexp puts that same body id in `:agent-id`. It has no `:actor-id` field. Communication does not parse the sexp. Echoes match the resume-token. The echo record does not carry `actor_id`, so the token includes the body id and must be unique per body.

## Inter-caste

Low-bandwidth messaging between co-located workers is not built.
