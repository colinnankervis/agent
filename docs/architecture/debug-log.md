# Worker debug log

A one-way debug log from Lisp to MySQL, inside one `lisp_worker`. It matches the map rule: Lisp calls C, a dedicated C thread does the slow work, and a pool thread never waits on the network.

The log is not a `plane_msg`. It does not cross the ring to the supervisor. Each worker has its own logger thread and its own MySQL connection.

## Goal

A pool thread can record a debug line and return at once. A slow or dead database does not stall a decision and does not pin a Lisp thread inside a client library.

## Decisions

- The alien copies bytes into a bounded ring and returns. The logger thread, a pthread SBCL did not create, is the only thread that calls MySQL. Lisp never sees a database handle, a socket, or a database error.
- The ring has 256 fixed slots. `log_mu` is held only while a slot is pushed or popped. A condition variable wakes the logger. The mutex makes head and tail exclusive. The condition variable is only the wakeup. Many pool threads produce. One thread consumes.
- A slot is `ns`, `level`, `len`, and `text[240]`, always NUL-terminated. 256 slots is about 64 KB. Past that, the new line is dropped. The producer does not overwrite the oldest line and does not wait.
- `ns` is taken in `agent_log`, under the mutex, when the slot is reserved. The logger must not stamp the row at `INSERT` time.
- `agent_log` copies into the slot before it returns. A pointer saved for later is a use after free. At most 239 bytes are kept. An embedded NUL cuts a `c-string`. A byte-accurate blob would pass a pointer and a length. Ordinary messages do not.
- Return 0 if queued, 1 if dropped. The caller may ignore it. A dropped debug line is not a failed decision.
- Signal the condition variable only after the slot is visible. The logger re-checks the ring after it wakes.
- The logger copies the slot onto the stack, advances head, unlocks, then `INSERT`s. Once head moves, the slot belongs to producers again.
- The statement is prepared once and reused. Log text is a bound parameter, never concatenated into the statement.
- Connection loss is the logger's problem. It closes, waits, and connects again. Rows stay in the ring up to the cap. Errors are not returned to Lisp. One stderr line when a connection attempt is given up.
- On `PLANE_STATE_STOP`, the logger drains what the server will accept, then exits. A drain that cannot reach MySQL discards the remainder. A short deadline, a couple of seconds, bounds the reap. The stop flag is checked with the empty-ring test. Setting the flag signals the condition variable.
- `agent_log` runs when the pool thread holds neither `map_mu` nor `send_mu`. The logger never takes those mutexes. The log hold stays a copy of 240 bytes.
- Two workers do not share this ring or this connection.

## Constraints

- A pool thread blocked in the database client holds a Lisp thread. A stop-the-world collection cannot finish until every Lisp thread reaches a safe point. The logger thread never enters Lisp, so a slow `INSERT` does not pause the image.
- `agent_log` stays live the way `agent_add` stays live.
- The supervisor ring is not the log path. The wire thread does not talk to MySQL for every worker.
- Credentials for this connection stay in the worker's logger, not in the supervisor environ copied to every image. The daemon's log socket is a different channel.

## Rejected

- [rejected] A pool thread calling the MySQL client.
- [rejected] A counting semaphore as the whole protocol. It wakes. It does not make head and tail exclusive across many producers.
- [rejected] Overwriting the oldest line. The logger may already have copied that index.
- [rejected] Waiting when the ring is full. That couples the decision tree to MySQL.
- [rejected] Stamping the row at `INSERT` time.
- [rejected] A callback into the image to report a database error.
- [rejected] Preparing the statement on a Lisp thread, or leaving a `MYSQL` pointer where the pool can touch it.
- [rejected] A `SELECT` path back into the image.
- [rejected] Formatting the line in SQL.
- [rejected] An unbounded ring.

## Interfaces

- `agent_log(level, text)` copies and returns. 0 queued, 1 dropped.
- Slot: timestamp at push, level, length, truncated text.
- Capacity 256. Overflow drops the new line and increments `dropped`.
- `dropped` may be included in a later row, or written to stderr when the logger next succeeds.
- Shutdown drain does not block the reap forever on a dead server.

## Out of scope

- A query path.
- Preserving every line under load.
- A shared log ring across workers.
- Using this ring for socket-thread failures unless that call takes the same mutex and stays a short push. `lisp-main` does not log.
