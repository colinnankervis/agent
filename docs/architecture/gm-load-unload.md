# GM load / unload / slots

Commands a game master uses to load and unload caste scripts. They stand in for the evolution task. They do not spawn units. Companion to protocol `phase2a-family-protocol.md` and agent `phase2b-worker-demux.md`.

## Syntax

```
slots <worker>
loadagent  <key> <script> <none|single|multi>
loadfamily <family> <script> <none|single|multi>
unloadagent <key>
unloadfamily <caste_type>-<ordinal>
```

Examples:

```
slots worker1
loadagent  testagent1  harvest  multi
loadfamily testfamily1 soldier  multi
loadfamily testfamily1 overmind none
unloadfamily soldier-1
```

The host chooses the worker and the slot. `<script>` is the file `scripts/<script>.lisp`. The last token is the entity cap: `none` accepts no body, `single` accepts one, `multi` accepts N. The reply names the placement, `caste.id` when a family row was inserted, and the display name.

`spawnunit <caste_id> <x> <y>` is a different command. It goes to the simulation. See `agent-spawn.md`.

## Behavior

- `slots` prints every grid row, including empty ones.
- `loadagent` is login type 2. One live login of that key. `multi` is the entity cap, not a second connection.
- `loadfamily` is login type 3. Each load is another connection on that family key and, for a new ordinal, another army.
- Login does not `ENTER`. The roster starts at zero.
- Unload clears the slot and closes that connection. A family unload then deletes the `caste` row. The grid row stays. The unit roster is not a MySQL delete.
- An empty roster does not unload the script.

## Running client

The parser still accepts only `load <worker> <slot> <selector> <caste_id>`, `unload <worker> <slot>`, and `slots <worker>`. A load still `ENTER`s. This file is the command those binaries change to.

## Path

Load and unload travel the GM admin frame to the agenthost. The host writes `worker_slot` and, for a family, `caste`, then `PLANE_OP_LOAD` or `PLANE_OP_CLEAR`. Simulation is not on this path.
