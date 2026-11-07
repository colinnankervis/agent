# Phase 2b: Worker-side demux and roster

C-layer side of family support. Companion to protocol `phase2a-family-protocol.md` and simulation/communication notes.

## Roster ownership

The multi-agent C-layer owns the roster and the socket thread. It receives `actor_id` + `caste_type` (and `caste_id`) from spawn messages that arrive on the wire from communication.

A claim message informs the C-layer of the `caste_type`; that selects the Lisp thread. One Lisp thread per caste script.

## caste_id vs caste_type

- `caste_type` — the general kind of Lisp script expected to own the actor (soldier, craftsman, leader, …).
- `caste_id` — a specific instance of that script, allowing more than one script of the same type.

`agenthost.conf` defines, per family line: family, `caste_id`, and `caste_type`. Caps on concurrent connections per family key also live here.

## Load failure

If the script does not load, the bodies receive LEAVE and are disconnected. Errors are back-propagated.

## Cognitive handle

The C-layer owns the per-body cognitive handle. It adds and deletes roster entries, then an opcode tells the Lisp thread to re-read the roster and attach or detach minds.

## Done

- Worker opens one TCP with the family key.
- Roster maps `actor_id` → `caste_id` / script.
- Spawn messages update the roster before the first view.
- Load failure produces LEAVE.
- Lisp is notified by opcode to re-read the roster.
