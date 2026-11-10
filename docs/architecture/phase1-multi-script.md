# Phase 1: Multi-script, multi-TCP in one worker

Bootstrap / half-step. One `lisp_worker` process (C-layer + one SBCL image) hosts several scripts, each with its own TCP connection. Castes of one agent share that agent's `.key`. They share the SBCL heap.

The load path this tree runs is the caste cut in `phase2a-family-protocol.md`. The host chooses the slot. Every ready connection stays open to births. Login does not `ENTER`. `PLANE_OP_START` and the five-token `load` line are not in this tree.

## Configuration

`/home/gamed/<gamename>/agent/agenthost.conf` sets how many phase-1 workers to start and how many slots each one has. Both keys are required together. The host names those processes `worker1` through `workerN`. Each starts with that many empty slots. A script is loaded later by the GM `load` command. `threads` and `connections` both equal the slot count. The host assigns `caste.id`. The command does not take it, so the same script file can be loaded more than once.

Scripts themselves live in `/home/gamed/<gamename>/agent/scripts/`.

Example shape:

```
workers 1
slots 2
```

That starts `worker1` with slots 0 and 1 empty. `load testagent1 harvest` loads the script when `harvest` has no unplaced caste, and reattaches the one unplaced row when that is the only one. Two unplaced rows are status 4 `ambiguous`. The key file is `/home/gamed/<gamename>/agent/<key>.key`. The worker opens `scripts/<script>.lisp`, which loads the sibling fasl. Both files are required. `loadagent`, `loadfamily`, `unloadagent`, and `unloadfamily` are not commands.

`workers` is 1..16. `slots` is 1..8. A value outside that range is rejected. One key without the other is rejected. A repeated key is rejected. `pool` is parsed and sizes nothing. `worker agent <name>`, `worker family <name>`, a `limits` line, and a `worker <name> slot0 ...` line are rejected.

## Scripts and threads

The same script file may be loaded in more than one slot. A load of a script that is already placed is another caste and another type 2 login. A bare load does not create that second caste while an unplaced row of the script remains. A type 3 frame is refused. The host assigns `caste.id`. That id is the routing integer. The worker slot is not that id. Phase 1 does not give each script its own Lisp thread. The C layer owns the socket threads, one per slot, created before the image. Thinks use the pool the worker already has.

## Opcodes and status

`struct plane_msg` is 128 bytes. Opcode 2 is not used. Every grid worker receives LOAD and CLEAR.

`PLANE_OP_LOAD` is opcode 3. `a` is the slot, `b` is the routing integer, `name` is the script, and `key` is the key file. The reply is matched by id. `a` on the reply echoes the slot. Status:

| status | meaning |
| --- | --- |
| 0 | logged in and the file loaded; the slot is ready |
| 1 | missing file, or the load signaled an error; the process stays up and the slot is not ready |
| 2 | login failed or HELLO timed out; the process stays up and the slot is not ready |
| 3 | bad slot, duplicate slot, or over the limit; the process stays up |

`PLANE_OP_CLEAR` is opcode 4. `a` is the slot. `b` and `name` are unused. Status 0 means the slot was cleared, including an unload when it was ready. Status 3 is a bad slot. The process stays up either way. A configured slot that was never loaded still replies 0. An index outside `0 .. nslots-1` replies 3.

Before CLEAR forgets the slot the worker writes one line, `clear slot <n> <selector> ready` or `not-ready`. An empty selector is `-`. If the slot was loaded, lisp-main funcalls `*slot-clear*` with that slot so the script drops its think-table row. The socket thread was created before the image and is not replaced. It parks and waits for the next LOAD. Echoes, the outbound queue, and the published view for that slot are dropped. Other slots are left alone.

LOAD and CLEAR run on lisp-main through `load-off-tick` and the existing handle-start callable. They are not posted to the pool. If opcode 3 or 4 reaches `call-dispatch`, it returns status -1 and does not load or clear. A load on the tick path, where `*in-tick*` is bound, is refused.

`PLANE_OP_THINK` stays opcode 1. `name`, `key`, and `flags` stay zero. `a` is the slot and `b` is the routing integer. One think per ready slot per think-hz tick. The host does not think a slot until its LOAD status is 0 and, when `--prove-clear 0` is set, until the CLEAR and the second LOAD of slot 0 have finished. A LOAD or CLEAR reply does not respawn the process.

## Think table

Keyed by both slot and identity (and `caste_id`). Numbering is sufficient for this phase. View and command aliens take a slot argument.

## Regression

The regression floor already supports multi-agent ENTER. Phase 0 runs each agent in its own agentworker with a single TCP login. The Phase 1 target is two or more Lisp scripts (up to the configured maximum) running as threads inside one agentworker, each managed by the C-layer and each authenticated by its own key.

## Done

- Two or more singleton scripts (possibly the same file under different `caste_id`s) share one worker process and heap.
- Each has its own TCP connection and `.key`.
- Agenthost receives clear success/failure status for each load.
- `workers` and `slots` are enforced by the compile-time caps.
- Harvest loop still completes for each.
