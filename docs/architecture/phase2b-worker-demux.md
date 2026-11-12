# Phase 2b: One worker, placement, caste memory

C-layer and agenthost side. Companion to protocol `phase2a-family-protocol.md`.

One `agentworker` binary serves agent keys. There is no second worker program. The host starts the grid from `workers` and `slots` in `agenthost.conf`. A loaded slot owns one TCP connection. Unload closes that connection. The socket thread is created before the SBCL image and is not replaced. Eight slots means at most eight connections from that process. `workers` is 1..16 and `slots` is 1..8. One host holds 128 castes.

There is not one Lisp thread per caste. The same script may run in more than one slot. Those slots do not share a roster. The pool the worker already has is the think scheduler.

## What the host stores

The host is the only writer. `gamed_agent` gains `INSERT`, `UPDATE`, and `DELETE` on these tables. `gameweb` may `SELECT` them for a later card and does not write them. `gamed_comm` does not read them at login. There is no `family` table and no `family_actor`. There is no migration script. The operator cleans the live database, or adds the generated column by hand:

```sql
ALTER TABLE caste
  ADD COLUMN display_name VARCHAR(64) CHARACTER SET ascii COLLATE ascii_bin
    GENERATED ALWAYS AS (CONCAT(caste_type, '-', ordinal)) STORED;
```

`caste` is one loaded script of an agent. One row is one caste, not one body. How many rows is how many times `load` runs. There is no `many` column and no one-caste enforcement.

```sql
CREATE TABLE caste (
  id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  agent_id    BIGINT UNSIGNED NOT NULL,
  caste_type  VARCHAR(32) NOT NULL,
  ordinal     INT UNSIGNED NOT NULL,
  display_name VARCHAR(64) CHARACTER SET ascii COLLATE ascii_bin
    GENERATED ALWAYS AS (CONCAT(caste_type, '-', ordinal)) STORED,
  created_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  updated_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                         ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  UNIQUE KEY caste_ordinal (agent_id, caste_type, ordinal),
  CONSTRAINT caste_agent FOREIGN KEY (agent_id) REFERENCES agent (id)
    ON DELETE CASCADE
)
```

`ordinal` is one more than the maximum `ordinal` still stored for that agent and `caste_type`. The first is 1. The same script twice is two ordinals, for example `harvest-1` and `harvest-2`. `display_name` is that string, stored by MariaDB as `CONCAT(caste_type, '-', ordinal)`. The host reads it on insert, reattach, and restore. It does not write the column, and a reattach does not recompute it. The unload split is the last `-` whose suffix is a decimal integer >= 1 with no leading zero. Deleting the agent cascades the rows, and the host still drops those sockets.

`caste.id` is the only routing id. The worker slot is a reusable grid cell and is not that id. `agent.id` and `caste.id` can numerically collide. That collision does not select a socket.

`worker_slot` is the grid, including empty slots. It has no `kind`, no `agent_id`, no `roster_mode`, and no `id`. An occupied row is `caste_id` plus `script`.

```sql
CREATE TABLE worker_slot (
  worker_name VARCHAR(32) NOT NULL,
  slot        TINYINT UNSIGNED NOT NULL,
  caste_id    BIGINT UNSIGNED NULL,
  script      VARCHAR(32) NULL,
  created_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  updated_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                         ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (worker_name, slot),
  CONSTRAINT worker_slot_slot CHECK (slot <= 7)
)
```

An empty row leaves `caste_id` and `script` null. Conf remains what spawns the processes. At start the host inserts any missing empty row for that grid. A restart reads occupied rows and loads those scripts back into the same slots. The key is the agent that owns the caste. A stored slot past the new conf is reported and not loaded.

## Load and unload

```
load <key> <script>
load <key> <script> <ordinal>
load <key> <script> new
unload <key> <caste_type>-<ordinal>
drop <key> <caste_type>-<ordinal>
```

`loadagent`, `loadfamily`, `unloadagent`, and `unloadfamily` are not commands.

The host resolves the key and takes the lowest empty slot. A bare load inserts when that script has no unplaced row, and reattaches the row when it is the only unplaced one. Two or more unplaced rows are status 4 `ambiguous`. `new` always inserts. An ordinal reattaches that unplaced display. The worker opens `scripts/<script>.lisp`, which loads the sibling fasl, and logs in type 2. A type 3 frame is refused. After HELLO the worker sends the caste id as type 15. The reply reports placement, routing id, and display name.

A failed load deletes a caste row only when that load inserted it. A reattach that fails keeps the row and clears the placement. A second load of a script that is already live is another caste and another socket when nothing of that script is unplaced. Sockets of that key share `PROTO_AGENT_ACTOR_BASE` plus `agent.id`.

`unload` clears the slot and closes that connection. It keeps the caste row. `drop` deletes the row. The grid row stays, empty. An empty unit roster does not unload the script. A reload of the same script reuses that `caste.id`, and communication re-admits bodies that still carry it.

A full grid inserts nothing and opens no socket. The 129th load is status 4 `grid-full`.

Loading is not in the tick. The evolution task, when it exists, writes a file under `scripts/` and sends this same control message. It does not insert.

`proto_gm_admin` stays 108 bytes. `kind` is 0.

## What a slot carries

The C layer owns the connection and the live unit roster. The roster is the unit `actor_id`s admitted by type 16 frames. Its size starts at zero. Login does not `ENTER`. A ready connection stays open to births. `spawnunit` is what creates a body.

Birth and death are type 16. The observation is that actor's centered 9×9. The published world image stays in the simulation. Commands, results, affordances, and cargo for a unit stay on the socket that admitted that actor. Demux inside the connection is the unit `actor_id`. Type 15 is 8 bytes. Type 16 is 24 bytes.

A unit birth delivers `actor_id` and this slot's routing id. The C layer adds the roster entry before the first entity view of that body. Death drops that entry. The script stays loaded at zero. `spawnunit` is action 20 and takes `caste.id`. See `agent-spawn.md`.

The per-slot package work is not in this tree. `harvest.lisp` loads a fasl compiled outside the worker and registers `*agent-think*`. Login does not `ENTER` and does not create a body. The script pilots the actors that type 16 admits.

## Done

- One process. One TCP connection per loaded script. The host places the slot.
- `caste` and `worker_slot` are the host's memory. Unit `actor_id`s are not in them.
- Login leaves the roster empty. Every ready connection stays open to births.
- Spawn updates the roster before the first entity view. Death updates it and leaves the connection up.
- No Lisp thread per caste, and no second worker binary.

Type 15 is 8 bytes and type 16 is 24 bytes. A caste capability is CAP1 plus the s-expression. Those layouts are `view/view.h` and `phase2a-family-protocol.md`.
