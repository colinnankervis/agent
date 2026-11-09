# Phase 2b: One worker, one connection per slot

C-layer side of family support. Companion to protocol `phase2a-family-protocol.md`.

## Process

One `agentworker` binary serves agent keys and family keys. There is no family-worker program. The host starts workers with empty slots. A loaded slot owns one TCP connection. Unload closes that connection. The socket thread is created before the SBCL image and is not replaced. Eight slots means at most eight connections from that process. That is the per-worker cap. It is not a cap on how many units one script controls, and it is not a requirement that the process have only one connection.

## Login

The slot presents the key for the script being loaded.

- Type `PROTO_LOGIN_AGENT` (2): this script exists once in the game. Communication accepts one live login of that key.
- Type `PROTO_LOGIN_AGENT_FAMILY` (3): this script may be loaded many times. Each copy is its own slot and its own connection, all presenting the family key. The copy presents the `caste_id` from the GM load. That integer is unique among live connections of the family. An over-mind is this login type: each family has one, so it is not a type 2 key.

Phase 1 load forces type 2. A slot that logs in as type 3 is this cut. The same script file on two slots is legal. Those copies use type 3 and two `caste_id`s. Two type 2 keys for one file are two unique agents, which is the wrong tool for running a script twice.

A family load is `load <worker> <slot> <caste_type> <caste_id>`. Example: `load worker1 0 soldier 1`. `caste_type` is the script file `scripts/soldier.lisp`. `caste_id` is this instantiation. The display name is `soldier-1`, the `caste_type`, a hyphen, and the `caste_id`. The third token is not `<caste_type>.key`. Which family key the slot presents is still open. Communication refuses the connection if that family already has a live connection with that `caste_id`. The first connection stays up. The slot does not become ready.

## What a slot carries

The C layer of the slot owns the connection and the roster. The roster is the `actor_id`s with this slot's `caste_id`. Zero is a valid size. The script stays loaded when the roster is empty.

- The system frame is always present. It is script control: spawn, death, desires, and inspection. An over-mind is one type 3 load per family. It uses only this frame, and its roster stays 0. A leader uses it while the body is absent (roster 0 or 1). A multi-unit script uses it for spawn, death, and desires from a leader or the over-mind.
- Entity frames exist for the `actor_id`s in the roster. Demux inside the connection is `actor_id`. `:agent-id` is the authenticated agent or family. `:actor-id` is the body. `:agent-id` is not the body.

A birth delivers `actor_id`, `caste_id`, and `caste_type`. `caste_id` must be this slot's id. `caste_type` names the script. It does not select a thread and it does not select the connection. There is not one Lisp thread per caste, and the same script may run in more than one slot. Those slots do not share a roster. The pool the worker already has is the think scheduler.

The Lisp that implements an over-mind, a king, or a soldier is out of this cut. So is the per-slot package work.

## Load failure

If the script does not load, bodies already attached to the slot receive LEAVE and the connection drops. The error is propagated back to the simulation. An empty roster has no bodies to LEAVE. Unload of the script is still a GM action. An empty roster does not unload it.

## Done

- One process. One TCP connection per slot. Type 2 or type 3 chosen per slot.
- The roster is the `actor_id`s with that `caste_id`, including zero.
- A system frame always. Entity frames for the roster.
- Spawn updates the roster before the first entity view.
- No Lisp thread per caste, and no second worker binary.

Wire layouts stay in phase 2a and are TBD.
