# Phase 2b: Worker-side demux and roster

C-layer side of family support. Companion to the protocol note `phase2a-family-protocol.md`.

Each `lisp_worker` (C-layer sharing the process with one SBCL image) opens its own TCP connection and authenticates with the family key. Communication accepts any number of concurrent connections for that key. After login, routing is purely by `actor_id`.

## Roster

The worker C-layer that owns the TCP connection keeps the roster:

- `actor_id` → script / caste
- optional per-body cognitive handle

The C-layer knows which scripts (castes) are loaded in its SBCL image. Each script runs on its own Lisp thread. A script may pilot one or more bodies; the C-layer owns the set of `actor_id`s that belong to its scripts and demuxes incoming frames onto the correct roster entry.

Those `actor_id`s map to the corresponding `entity_id`s on the communication / simulation side. Communication does not care how the family is partitioned across workers or how many scripts live in each process. It only maintains the `entity_id` ↔ `actor_id` mapping, enqueues actions, and routes responses.

## Script loading

The same multi-script machinery from Phase 1 is reused. A caste is a kind of Lisp script with its own capabilities. The first time a body of a previously unseen caste appears for this worker, the C-layer loads the corresponding script (if not already present) via the ingress loop. Subsequent bodies of that caste become additional roster entries under the already-running script.

No `actor_id`s live in the database. The only persistent data is the family key (and, optionally, a static caste→script mapping read at host start).

## Singleton as degenerate case

A singleton agent is the one-connection, one-actor form of the same system. Login type 2 selects the single-identity path; login type 3 selects the family roster + demux-by-`actor_id` path. The mode is known at HELLO time.

## Done

- A family key is shared by any number of workers.
- Each worker opens one TCP connection with that key.
- Incoming frames are demuxed by `actor_id` onto the correct script and roster entry.
- Outgoing actions are stamped with the correct `actor_id`.
- Multiple caste scripts can share one worker process.
- The harvest loop still completes.

See `evolution.md` for the longer-term genome-driven script generation that builds on this roster.
