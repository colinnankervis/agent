# Phase 3: Dynamic roster and desire bus

Simulation is ground truth for the existence of entity bodies. Lisp only attaches or drops cognitive state.

## Born / died events

On birth the simulation emits a spawn message carrying `family_id`, `caste_id` (or genome id), and location. The worker C-layer that has claimed that family/caste adds the new `actor_id` to its roster and notifies Lisp (via an alien or a queued message on the ingress loop). Lisp reads the roster (or receives the event) and adds a mind to its loop.

Death is the reverse: the C-layer drops the roster entry; Lisp drops the cognitive state. No MySQL query occurs on either path.

The first body of a new caste may also trigger a script load (see Phase 2b and `evolution.md`). Later bodies of the same caste simply join the existing script.

## Desire bus

Inter-caste messages are low-bandwidth (raise or lower a desire, broadcast a constraint, send a belief summary). Two local mechanisms are available; both stay off the public wire.

### UNIX-domain sockets

Workers of the same family that share a UNIX host can open UDS channels. The receiving worker’s C-layer injects the message into the Lisp mailbox or a desire table. This keeps a family on one host when tighter coordination is wanted.

### Message service

A new child of master (the `message` repository) provides shared-memory rings for passing protocol messages. The desire bus can ride that service instead of (or in addition to) raw UDS. Because the rings are local to one UNIX host, a family still does not span hosts unless the higher-level message service is later extended. The message service is also the path the player will use to inspect or interact with the folk.

Either mechanism is sufficient for the low-bandwidth case. The choice can stay open; the C-layer interface is the same (a small “desire perturbation” or “constraint” record keyed by `actor_id` or caste).

## Done

- Simulation emits born/died events with `family_id` + `caste_id` + location.
- Worker C-layer updates its roster and notifies Lisp.
- Lisp attaches or drops cognitive state only.
- Desire perturbations travel between co-located workers via UDS or the message service.
- No `actor_id`s or live roster entries are stored in MySQL.
- The harvest loop still completes.

Ranks, files, and flocking remain pure C-layer body work. Lisp only issues high-level intents such as “move with this mob” or “move with this formation.”
