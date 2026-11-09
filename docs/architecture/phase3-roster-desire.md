# Phase 3: Dynamic roster and desire bus

## Spawn and death

Spawn and death are frame payloads: simulation → communication → worker. The message ring is reserved for player–agent interaction. A loaded caste starts with zero bodies. Login does not `ENTER` for an agent or a family.

Simulation assigns fresh unit `actor_id`s on birth (1:1 with `entity_id`). Those ids are not the session account. The system frame is delivered to the connection `caste.id` selects, and the C layer attaches the body before its first entity view. Every ready connection stays open to births. Death of a unit notifies that same system frame and leaves the connection up.

The GM command that emulates this before the simulation drives it is `spawnunit <caste_id> <x> <y>`. `<caste_id>` is `caste.id`. The simulation assigns the unit id. Details and the acceptance checks are `agent-spawn.md`.

## Scaling

Any number of UNIX hosts may run agents. Each family lives on exactly one host. The public face is one TCP connection per loaded script. `caste_id` selects that connection, and `actor_id` selects the entity on it. The private back-end is UDS.

## UDS

UDS for agent-to-agent communication does not depend on the message passing facility. The message service is for player–agent interaction and the shared map.

Only workers of the same family use UDS. An agentworker hosting a multi-agent family belongs to that family. Singletons do not use UDS. Different families (folk, nations, teams) interact only through the simulation.

Naming and discovery remain open. Options:

- well-known filesystem paths under a family-specific directory,
- abstract-namespace sockets,
- a small registry file or memfd written by the agenthost.

Isolation: only processes that can prove family membership (or that the agenthost spawned) may connect.

## Player interaction

Players may inspect thoughts of actors. Desire pushes are supervisory: only a defined over-mind family agent receives desires from the player. Both travel the message service (see message repository) then the wire.

## Open

- UDS naming/discovery choice.
- Ordering and loss semantics on UDS and on the message ring.
- Exact extra log fields (if any) beyond `agent_log` + `simulation_log` for the culture and genome clocks.

## Done

- Bodies appear and disappear via frame payloads with no MySQL in the loop.
- A GM command can request creation by `caste_id` + coordinates; simulation assigns `actor_id` and emits the frame.
- C-layer attaches before first view; errors propagate back.
- Family-only UDS exists for agent-to-agent desires/beliefs (independent of the message service).
- Player inspection and supervisory desire pushes reach the correct script via the message service.
