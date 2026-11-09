# Phase 3: Dynamic roster and desire bus

## Spawn and death

Spawn and death are frame payloads: simulation → communication → worker. The message ring is reserved for player–agent interaction.

Simulation assigns fresh `actor_id`s on birth (1:1 with `entity_id`). A frame is enqueued to the family’s communication thread, transmitted on the wire, and the agentworker C-layer attaches the body to the correct script before it receives its first view. Errors are back-propagated.

To exercise this path before full dynamic population, a GM-only command is useful. A user with the game-master role executes it. It does not assign `actor_id` (the simulation does). The command takes a `caste_id` argument so the resulting body is routed to the right script, opens the client cursor, and receives coordinates for the entity body. The simulation then emits the normal create frame.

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
