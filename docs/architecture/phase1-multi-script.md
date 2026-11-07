# Phase 1: Multi-script, multi-TCP in one worker

Halfway measure. One `lisp_worker` process (C-layer + one SBCL image) can host several independent singleton agents, or several small scripts, each with its own TCP connection and its own `.key`. They share the SBCL heap so Lisp can pass objects directly.

This forces the multi-socket pattern and a table of think functions without requiring family login or `actor_id` demux.

## Configuration

Extend `host.conf` so one worker entry can list multiple identities, for example:

```
worker multi worker1 testagent1 testagent2
```

The agenthost still spawns one process per worker line. It now knows the list of identities that process owns.

## START / ring protocol

`PLANE_OP_START` currently carries one name and is accepted only once. Extend it so the host can send multiple STARTs, or send one START that carries a count plus names. The worker accepts more than one load.

Alternatively add a sibling opcode (`PLANE_OP_LOAD_SCRIPT`) that carries a script selector. Either form posts the load through the existing ingress loop so it stays off the socket thread and off the tick path.

## Socket layer

Turn the singleton in `login.c` into a small collection (array of connections). One thread per connection is simplest. Each connection:

- reads its own `.key`,
- authenticates,
- receives its own HELLO,
- keeps its own view buffer and command queue.

Views and commands are namespaced by identity (or by a small integer slot).

## Script loading

`agent_script_resolve` / `agent_lisp_handle_start_impl` load every listed script (still on lisp-main, via `load-off-tick`). Each script registers its own think function.

## Lisp side

Replace the single `*agent-think*` with a table keyed by identity or slot. The pool dispatcher calls the correct one. View and command aliens take a slot argument so a script can say “this is my view / send on this connection.”

## Done

- Two singleton agents share one worker process and one heap.
- Each has its own TCP connection and `.key`.
- Lisp can pass objects between them directly.
- The harvest loop still completes for each.
- No family login and no `actor_id` demux yet.

This phase is local to the agent repository. It unblocks shared-heap experiments and validates the table-of-thinks + multi-socket pattern that Phase 2 reuses.
