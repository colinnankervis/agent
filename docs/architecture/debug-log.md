# Worker debug log

A one-way debug log from Lisp to MySQL, inside one `agentworker`. It matches the map rule: Lisp calls C, a dedicated C thread does the slow work, and a pool thread never waits on the network.

The log is not a `plane_msg`. It does not cross the ring to the supervisor. Each worker has its own logger thread and its own MySQL connection.

## Goal

A pool thread can record a debug line and return at once. A slow or dead database does not stall a decision and does not pin a Lisp thread inside a client library.

## Decisions

- The alien copies bytes into a bounded ring and returns. The logger thread, a pthread SBCL did not create, is the only thread that calls MySQL. Lisp never sees a database handle, a socket, or a database error.
- The ring has 256 fixed slots. `log_mu` is held only while a slot is pushed or popped. A condition variable wakes the logger. The mutex makes head and tail exclusive. The condition variable is only the wakeup. Many pool threads produce. One thread consumes.
- A slot is `sim_tick`, `generation`, `target_kind`, `len`, `text[240]` (always NUL-terminated), and the seven narrating fields when the caller supplied them: `sketch_id` (64), `cursor` (32), `revision`, `resume_token` (255), `reject_reason` (32), `affordance_id` (32), and `request_seq`. Each string is cut to that width and owned by the slot. A null or empty string is SQL NULL. `revision` and `request_seq` are SQL NULL unless the caller sets the corresponding flag, because 0 is a legal value. 256 slots stay a fixed ring. Past that, the new line is dropped. The producer does not overwrite the oldest line and does not wait.
- The calling thread copies `sim_tick` and `generation` from the published view into the slot before it takes `log_mu`. Both are 0 when no view has been published. When the target word is an unsigned object id in the published objects or cargo, and that record's designation is non-zero, the same copy stores the designation as `target_kind`. Otherwise `target_kind` is NULL. The logger does not read the view and does not take `map_mu`.
- `agent_log` copies into the slot before it returns. A pointer saved for later is a use after free. At most 239 bytes are kept. An embedded NUL cuts a `c-string`. A byte-accurate blob would pass a pointer and a length. Ordinary messages do not.
- Return 0 if queued, 1 if dropped. The caller may ignore it. A dropped debug line is not a failed decision.
- Signal the condition variable only after the slot is visible. The logger re-checks the ring after it wakes.
- The logger copies the slot onto the stack, advances head, unlocks, then `INSERT`s. Once head moves, the slot belongs to producers again.
- Log text is a bound parameter, never concatenated into the statement.
- Connection loss is the logger's problem. It closes, waits, and connects again. Rows stay in the ring up to the cap. Errors are not returned to Lisp. One stderr line when a connection attempt is given up.
- On stop, the logger leaves an insert retry and discards the rest. A failed statement does not hold the process for the long connect retry. The stop flag is checked with the empty-ring test and again inside a retry. Setting the flag signals the condition variable.
- The decision statement is `INSERT INTO agent_log (sim_tick, generation, event_kind, agent_id, action, command, target, target_kind, comment, outcome, sketch_id, `cursor`, revision, resume_token, reject_reason, affordance_id, request_seq, world_version, agent_version, caste_id, actor_id, entity_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`. `event_kind` is `think`. The first word of the text, cut to 32 characters, is `action`. A second word that is an unsigned integer fitting in `SMALLINT UNSIGNED` is `command`, and the next word, cut to 32 characters, is `target`. The remainder is `comment`. When the second word is not that integer, `command` and `target` are NULL and the remainder is `comment`. `target_kind` is the designation copied with the counters, or NULL. `outcome` is `ok`. `agent_id` is the id from the script lookup, or NULL before that lookup. `created_at` is the column default at insert. There is no `task` column and no `level` column. `level` is still an argument and is not stored. The `generation` column is the published frame. The text does not repeat it. `actor_id` is the mind and `entity_id` is the body. Both are NULL unless the caller sets the matching flag and the id is non-zero. `agent_log` stores NULL in the seven narrating columns and in `actor_id` and `entity_id`. `agent_log_narrate` copies the caller's values into the slot first. The word split does not read those fields. A non-decision row uses `agent_log_error` and inserts `agent_error_log` instead.
- A dropped line is one `agent_error_log` row when the drop ring has room: `event_kind` `log_drop`, `action` `drop`, `target` NULL, `comment` NULL, `outcome` `dropped`, with the `sim_tick`, `generation`, versions, agent, caste, mind, and body copied at the drop. The drop ring has 256 marks. Past that, the new drop is not queued and does not wait. The first dropped line prints `agent_log dropped` once on stderr. Later drops do not print again.
- With no database the logger prints `agent_log: no database, inserts skipped` once, then pops without inserting. That pop is not a drop. A think line is the MySQL row. stderr carries a drop, a missing database, and a failed insert. Those lines, and the other worker stderr lines, carry the `worker` timestamp prefix. The inserted columns do not.
- `agent_log` runs when the pool thread holds neither `map_mu` nor `send_mu`. It takes `map_mu` only long enough to copy the two counters and, when the line names an object, that object's designation. It releases that mutex before `log_mu`. The narrating fields are arguments, copied on that same calling thread before `log_mu`, not under `map_mu`. The logger never takes `map_mu` or `send_mu`. The log hold stays a copy of 240 bytes plus the counters, the designation, and the seven narrating fields.
- Two workers do not share this ring or this connection.
- The seven narrating columns are specified in `docs/architecture/regression-floor.md` and in the historian `docs/architecture/agent-log-regression.md`. The calling thread copies them into the slot. The logger thread still never reads the view or the sketch. The host insert omits the seven columns, so a host row stores NULL there.

## Constraints

- A pool thread blocked in the database client holds a Lisp thread. A stop-the-world collection cannot finish until every Lisp thread reaches a safe point. The logger thread never enters Lisp, so a slow `INSERT` does not pause the image.
- `agent_log`, `agent_log_narrate`, and `agent_log_error` are exported from the worker binary. A dropped object file is an undefined alien at the call. `harvest.lisp` defines `agent_log_narrate` and `agent_log_error`. `image.lisp` still calls `agent_log` only. An old harvest fasl does not match the new narrate arguments.
- The supervisor ring is not the log path. The host has its own compact logger for host and worker start and stop lines. It inserts into the same `agent_log` table with a NULL `agent_id`, `sim_tick` 0, `generation` 0, and NULL `target_kind`. It does not share the worker ring, and it never calls `plane_try_send` or `plane_try_recv`. The worker logger is the only insert thread inside the image. `lisp-main` does not call `agent_log`.
- Credentials stay in the MariaDB option file named by `--cnf`. The worker is given `--database` as a name. The password is not copied into the environment. The master writes `core.operator_audit` for `supervise` and for host start and stop. The plane host does not. That audit is not this ring.

## Rejected

- [rejected] A pool thread calling the MySQL client.
- [rejected] A counting semaphore as the whole protocol. It wakes. It does not make head and tail exclusive across many producers.
- [rejected] Overwriting the oldest line. The logger may already have copied that index.
- [rejected] Waiting when the ring is full. That couples the decision tree to MySQL.
- [rejected] Copying `sim_tick`, `generation`, `target_kind`, or the narrating fields on the logger thread. The calling thread copies them. `created_at` is the column default at insert.
- [rejected] A callback into the image to report a database error.
- [rejected] Preparing the statement on a Lisp thread, or leaving a `MYSQL` pointer where the pool can touch it.
- [rejected] A `SELECT` path back into the image.
- [rejected] Formatting the line in SQL.
- [rejected] An unbounded ring.
- [rejected] Copying each think line to stderr. The decision is the MySQL row.

## Interfaces

- `agent_log(level, text)` copies and returns. 0 queued, 1 dropped. The seven narrating columns are NULL. `actor_id` and `entity_id` are NULL.
- `agent_log_narrate(level, text, sketch_id, cursor, revision, have_revision, resume_token, reject_reason, affordance_id, request_seq, have_request_seq, actor_id, have_actor, entity_id, have_entity)` is the same copy. A null or empty string stores SQL NULL. `have_revision`, `have_request_seq`, `have_actor`, and `have_entity` are 0 to store SQL NULL. 0 queued, 1 dropped.
- `agent_log_error(text)` queues one `agent_error_log` row. 0 queued, 1 dropped. The public alien stores no mind. The socket reject path stores a mind and a body when the sent token still holds them. `request-full` is an `agent_error_log` row with both ids null, and it is not printed. The same word split fills `action`, `target`, and `comment`. `outcome` is NULL.
- Slot: `sim_tick`, `generation`, `target_kind` when the target is a published object, length, truncated text, and the narrating fields the caller supplied. Both counters are 0 when no view is published.
- Capacity 256. Overflow drops the new line. A drop that fits in the drop ring becomes one `agent_error_log` row with `event_kind` `log_drop`. The drop count is not written into a later think row.
- The first drop is one stderr line, `agent_log dropped`.
- Shutdown drain does not block the reap forever on a dead server.

## Out of scope

- A query path.
- Preserving every line under load.
- A shared log ring across workers.
- Using this ring for socket-thread failures unless that call takes the same mutex and stays a short push. `lisp-main` does not log.
