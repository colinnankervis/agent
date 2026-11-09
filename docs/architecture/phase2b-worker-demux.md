# Phase 2b: One worker, placement, caste memory

C-layer and agenthost side. Companion to protocol `phase2a-family-protocol.md`.

One `agentworker` binary serves agent keys and family keys. There is no family-worker program. The host starts the grid from `workers` and `slots` in `agenthost.conf`. A loaded slot owns one TCP connection. Unload closes that connection. The socket thread is created before the SBCL image and is not replaced. Eight slots means at most eight connections from that process.

There is not one Lisp thread per caste. The same script may run in more than one slot. Those slots do not share a roster. The pool the worker already has is the think scheduler.

## What the host stores

The host is the only writer. `gamed_agent` gains `INSERT`, `UPDATE`, and `DELETE` on these tables. `gameweb` may `SELECT` them for a later card and does not write them. `gamed_comm` does not read them at login. `family_actor` is removed. Bootstrap creates these tables instead.

`caste` is a family species. One row is one army, not one soldier.

```sql
CREATE TABLE caste (
  id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  family_id   BIGINT UNSIGNED NOT NULL,
  caste_type  VARCHAR(32) NOT NULL,
  ordinal     INT UNSIGNED NOT NULL,
  created_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  updated_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                         ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  UNIQUE KEY caste_ordinal (family_id, caste_type, ordinal),
  CONSTRAINT caste_family FOREIGN KEY (family_id) REFERENCES family (id)
    ON DELETE CASCADE
)
```

`ordinal` starts at 1 for each family and `caste_type` and is not reused. The display name is `<caste_type>-<ordinal>`. It is not stored and it is not parsed. Deleting the family cascades the rows, and the host still drops those sockets.

`worker_slot` is the grid, including empty slots. `kind` is null when empty, 2 for an agent, 3 for a family. `roster_mode` is 0 for `none`, 1 for `single`, 2 for `multi`.

```sql
CREATE TABLE worker_slot (
  worker_name VARCHAR(32) NOT NULL,
  slot        TINYINT UNSIGNED NOT NULL,
  kind        TINYINT UNSIGNED NULL,
  agent_id    BIGINT UNSIGNED NULL,
  caste_id    BIGINT UNSIGNED NULL,
  script      VARCHAR(32) NULL,
  roster_mode TINYINT(1) NULL,
  created_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  updated_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                         ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (worker_name, slot),
  CONSTRAINT worker_slot_slot CHECK (slot <= 7),
  CONSTRAINT worker_slot_mode CHECK (roster_mode IS NULL OR roster_mode IN (0, 1, 2))
)
```

An empty row has the placement columns null. An agent row sets `agent_id` and leaves `caste_id` null. A family row sets `caste_id` and leaves `agent_id` null. Conf remains what spawns the processes. At start the host inserts any missing empty row for that grid. A restart reads occupied rows and loads those scripts back into the same slots. A stored slot past the new conf is reported and not loaded.

## Load and unload

```
loadagent  <key> <script> <none|single|multi>
loadfamily <family> <script> <none|single|multi>
```

The host resolves the key, takes the lowest empty slot, and for a family inserts `caste` with the next ordinal. It then loads `scripts/<script>.lisp` on that slot and logs in type 2 or type 3. The slot presents `caste.id` after login. The reply reports placement, routing id, and display name.

A failed load deletes a caste row it just inserted and clears the slot row. `multi` on an agent key is the entity cap. It does not open a second connection. A second `loadagent` of a key that is already live is refused before a dial.

`unloadagent <key>` and `unloadfamily <caste_type>-<ordinal>` clear the slot, close that connection, then delete the caste row when there is one. The grid row stays, empty. An empty unit roster does not unload the script.

Loading is not in the tick. The evolution task, when it exists, writes a file under `scripts/` and sends this same control message. It does not insert.

## What a slot carries

The C layer owns the connection and the live unit roster. The roster is the unit `actor_id`s of this caste. Its size starts at zero. Login does not `ENTER`. The cap is the `roster_mode` stored on the slot.

The system frame is always present. Spawn, death, desires, and inspection travel on it. Entity frames exist for the `actor_id`s in the roster. Demux inside the connection is `actor_id`.

A unit birth delivers `actor_id` and this slot's routing id. The C layer adds the roster entry before the first entity view of that body. Death drops that entry. The script stays loaded at zero. `none` accepts no birth. `single` accepts one. `multi` accepts more.

Lisp for a particular genome is out of this cut. So is the per-slot package work. `harvest.lisp` as it stands expects the body that today's `ENTER` creates. A successful load is not that script finding a self.

## Done

- One process. One TCP connection per loaded script. The host places the slot.
- `caste` and `worker_slot` are the host's memory. Unit `actor_id`s are not in them.
- Login leaves the roster empty. The cap is `none`, `single`, or `multi`.
- Spawn updates the roster before the first entity view. Death updates it and leaves the connection up.
- No Lisp thread per caste, and no second worker binary.

Wire layouts stay in phase 2a and are TBD.
