# Phase 3: Dynamic roster

The desire bus, the message service, and family UDS in the sections below are withdrawn. They are not this cut. Do not implement them.

## Spawn and death

Birth and death stay on the published body until the body is gone. `caste_id` is the `uint32` at offset 28 of the 40-byte object. Communication tracks the object ids it has admitted on each registered socket and emits `PROTO_VIEW_ROSTER` (type 16) from that generation diff, before the snapshot or delta. The worker updates its roster only from those frames. A loaded caste starts with zero bodies. A script login does not `ENTER`.

The unit `actor_id` is `PROTO_UNIT_ACTOR_BASE` (`1<<33`) plus the object id. It is not the session account and it is not written into the player account arrays. The owner agent account is the ECS column `owner_account`. The system frame is delivered to the socket registered for that `caste_id`. The C layer attaches the body before its first entity view. Every ready connection stays open to births. Death of a unit leaves the connection up.

`spawnunit <caste_id> <x> <y>` is `PROTO_ACTION_SPAWNUNIT` (20). It is a game-master view command into the simulation, not an agenthost command. Details are `agent-spawn.md`.

## Scaling

Any number of UNIX hosts may run agents. The public face is one TCP connection per loaded script. `caste.id` selects that connection. The connection publishes one view. A caste capability's CAP1 header selects the body. Family UDS is withdrawn.

## UDS

Withdrawn. Do not add a UDS desire path or a message service. The paragraphs under this heading are the withdrawn sketch. They are not the worker. A family is not an account. Castes of one agent already share that worker.

Only workers of the same family use UDS. An agentworker hosting a multi-agent family belongs to that family. Singletons do not use UDS. Different families (folk, nations, teams) interact only through the simulation.

Naming and discovery remain open. Options:

- well-known filesystem paths under a family-specific directory,
- abstract-namespace sockets,
- a small registry file or memfd written by the agenthost.

Isolation: only processes that can prove family membership (or that the agenthost spawned) may connect.

## Player interaction

Withdrawn. Player commands stay on the player socket. There is no desire push and no inspection channel in this cut.

## Open

- Culture and genome clocks are not this cut. Extra log fields for them are not in `agent_log`.

## Done

- Bodies appear and disappear via type 16 frames. Communication writes those frames from the published object. MySQL is not on that path.
- `spawnunit` is action 20. The simulation assigns the object id and the unit `actor_id` and publishes `caste_id`. It does not emit the roster frame.
- The worker attaches a body only from a type 16 birth, before the snapshot that follows.
- Family UDS, the desire bus, and the message service are withdrawn. They are not done.
