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
load testagent1 harvest new
load testagent1 harvest 1
unload testagent1 harvest-1
```

The host takes the lowest empty slot. It does not take a worker name on `load`. `<script>` is `scripts/<script>.lisp`, and that file loads the sibling `<script>.fasl`. Both files are in the game's `agent/scripts/` directory. `make fasl SCRIPT=<name>` builds the fasl in the source tree. Copy both files into that directory before loading them into a running game. Every ready connection stays open to births. The roster starts empty. The reply names the placement, `caste.id`, and the display name.

`spawnunit <caste_id> <x> <y>` is a view command, not this channel. It is action 20. It goes to the simulation. `<caste_id>` is `caste.id`. `spawnunit <display_name>` is the same action after the client resolves that stored name and the game master confirms the cursor cell. See `agent-spawn.md`.

## Behavior

- `slots` prints every grid row, including empty ones.
- `load` is login type 2. A load of a script that is already placed is another connection and another caste.
- A bare `load <key> <script>` inserts when that script has no unplaced `caste` row, and reattaches the row when it is the only unplaced one. Two or more unplaced rows are status 4 `ambiguous`. The host does not pick an ordinal. `load ... <ordinal>` reattaches that unplaced display. `load ... new` always inserts the next ordinal.
- Ordinal is one more than the maximum ordinal still stored for that agent and `caste_type`. Unload keeps those rows, so a restart does not clear an ambiguous bare load.
- The display split is the last `-` whose suffix is a decimal integer >= 1 with no leading zero.
- Login does not `ENTER`. The roster starts at zero. `spawnunit` is what creates a body.
- Unload clears the slot and closes that connection. It keeps the `caste` row. `drop` deletes the row. The grid row stays. The unit roster is not a MySQL delete. Bodies keep their `caste_id` across unload, and a reload of that id re-admits them.
- An empty roster does not unload the script.
- `workers` is 1..16 and `slots` is 1..8. Eight slots is per worker process. One host holds 128 castes. The 129th load is status 4 `grid-full`.

## Running client

The client parses `slots <worker>`, `load`, `load ... <ordinal>`, `load ... new`, `unload <key> <caste_type>-<ordinal>`, `drop`, `spawnunit <caste_id> <x> <y>`, and `spawnunit <display_name>`. Unload and drop name the stored display. A fourth load token other than `new` or a decimal ordinal sends nothing. The old five-token `load <worker> <slot> <selector> <caste_id>` sends nothing. Load does not `ENTER`. `spawnunit <caste_id> <x> <y>` is queued at once. `spawnunit <display_name>` opens the cursor and sends `caste.id` when the game master confirms the cell.

## Path

Load and unload travel the GM admin frame to the agenthost. `proto_gm_admin` stays 108 bytes. `kind` is 0. The host writes `worker_slot` and `caste`, then `PLANE_OP_LOAD` or `PLANE_OP_CLEAR`. Simulation is not on this path.
