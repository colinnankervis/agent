# GM load / unload / slots

Commands a game master uses to load and unload caste scripts. They stand in for the evolution task. They do not spawn units. Companion to protocol `phase2a-family-protocol.md` and agent `phase2b-worker-demux.md`.

## Syntax

```
slots <worker>
load <key> <script>
load <key> <script> <ordinal>
load <key> <script> new
unload <key> <caste_type>-<ordinal>
drop <key> <caste_type>-<ordinal>
```

`loadagent`, `loadfamily`, `unloadagent`, and `unloadfamily` are not commands.

Examples:

```
slots worker1
load testagent1 harvest
load testagent1 harvest
unload testagent1 harvest-1
```

The second load is `harvest-2`. The host chooses the worker and the slot. `<script>` is the file `scripts/<script>.lisp`. Every ready connection stays open to births. The roster starts empty. The system frame is always present. The reply names the placement, `caste.id`, and the display name.

`spawnunit <caste_id> <x> <y>` is a view command, not this channel. It is action 20. It goes to the simulation. `<caste_id>` is `caste.id`. See `agent-spawn.md`.

## Behavior

- `slots` prints every grid row, including empty ones.
- `load` is login type 2. Each load is another connection on that agent key and another caste.
- The same script twice is two ordinals. Ordinal is one more than the maximum ordinal still stored for that agent and `caste_type`.
- The display split is the last `-` whose suffix is a decimal integer >= 1 with no leading zero.
- Login does not `ENTER`. The roster starts at zero. `spawnunit` is what creates a body.
- Unload clears the slot and closes that connection. It keeps the `caste` row. `drop` deletes the row. The grid row stays. The unit roster is not a MySQL delete. Bodies keep their `caste_id` across unload, and a reload of that id re-admits them.
- An empty roster does not unload the script.
- `workers` is 1..16 and `slots` is 1..8. Eight slots is per worker process. One host holds 128 castes. The 129th load is status 4 `grid-full`.

## Running client

The client parses `slots <worker>`, `load`, `load ... <ordinal>`, `load ... new`, `unload <key> <caste_type>-<ordinal>`, `drop`, and `spawnunit <caste_id> <x> <y>`. A fourth load token other than `new` or a decimal ordinal sends nothing. The old five-token `load <worker> <slot> <selector> <caste_id>` sends nothing. Load does not `ENTER`. `spawnunit` is queued as a play command on the entered game-master session.

## Path

Load and unload travel the GM admin frame to the agenthost. `proto_gm_admin` stays 108 bytes. `kind` is 0. The host writes `worker_slot` and `caste`, then `PLANE_OP_LOAD` or `PLANE_OP_CLEAR`. Simulation is not on this path.
