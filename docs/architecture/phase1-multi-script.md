# Phase 1: Multi-script, multi-TCP in one worker

Bootstrap / half-step. One `lisp_worker` process (C-layer + one SBCL image) hosts several independent singleton agents, each with its own TCP connection and its own `.key`. They share the SBCL heap. This verifies basic loading of more than one script before family demux.

The caste cut in `phase2a-family-protocol.md` replaces the load line below. The host chooses the slot, the cap is `none`, `single`, or `multi`, and login does not `ENTER`. This file remains the behavior of the code that is running.

## Configuration

`/home/gamed/<gamename>/agent/agenthost.conf` sets how many phase-1 workers to start and how many slots each one has. Both keys are required together. The host names those processes `worker1` through `workerN`. Each starts with that many empty slots. A script is loaded later by the GM `load` command. `threads` and `connections` both equal the slot count. `caste_id` is an argument of that command, so the same script file can be loaded more than once.

Scripts themselves live in `/home/gamed/<gamename>/agent/scripts/`.

Example shape:

```
workers 1
slots 2
```

That starts `worker1` with slots 0 and 1 empty. `load worker1 0 testagent1 1` loads the script. Keys live at `/home/gamed/<gamename>/agent/<name>.key` (e.g. `testagent1.key`).

`workers` is 1..16. `slots` is 1..8. A value outside that range is rejected. One key without the other is rejected. A repeated key is rejected. A legacy `worker agent <name>` or `worker family <name>` may share the file. `pool` sizes only those legacy workers. A `limits` line, or a `worker <name> slot0 ...` line, is rejected.

## Scripts and threads

The same script file may be loaded in more than one slot. `caste_id` on the GM `load` command distinguishes those copies. Phase 1 does not give each script its own Lisp thread. The C layer owns the socket threads, one per slot, created before the image. Thinks use the pool the worker already has.

## Opcodes and status

`struct plane_msg` stays 64 bytes. `PLANE_OP_START` (2) remains the legacy login-and-load. A phase-1 worker never receives it. A legacy worker never receives LOAD or CLEAR.

`PLANE_OP_LOAD` is opcode 3. `a` is the slot, `b` is the caste_id, and `name` is the selector. The reply is matched by id. `a` on the reply echoes the slot. Status:

| status | meaning |
| --- | --- |
| 0 | logged in and the file loaded; the slot is ready |
| 1 | missing file, or the load signaled an error; the process stays up and the slot is not ready |
| 2 | login failed or HELLO timed out; the process stays up and the slot is not ready |
| 3 | bad slot, duplicate slot, or over the limit; the process stays up |

`PLANE_OP_CLEAR` is opcode 4. `a` is the slot. `b` and `name` are unused. Status 0 means the slot was cleared, including an unload when it was ready. Status 3 is a bad slot. The process stays up either way. A configured slot that was never loaded still replies 0. An index outside `0 .. nslots-1` replies 3.

Before CLEAR forgets the slot the worker writes one line, `clear slot <n> <selector> ready` or `not-ready`. An empty selector is `-`. If the slot was loaded, lisp-main funcalls `*slot-clear*` with that slot so the script drops its think-table row. The socket thread was created before the image and is not replaced. It parks and waits for the next LOAD. Echoes, the outbound queue, and the published view for that slot are dropped. Other slots are left alone.

LOAD and CLEAR run on lisp-main through `load-off-tick` and the existing handle-start callable. They are not posted to the pool. If opcode 3 or 4 reaches `call-dispatch`, it returns status -1 and does not load or clear. A load on the tick path, where `*in-tick*` is bound, is refused.

`PLANE_OP_THINK` stays opcode 1. `name` stays all NUL. For a phase-1 worker, `a` is the slot and `b` is the caste_id. A legacy think stays `a` = 0, `b` = 0. One think per ready slot per think-hz tick. The host does not think a slot until its LOAD status is 0 and, when `--prove-clear 0` is set, until the CLEAR and the second LOAD of slot 0 have finished. A LOAD or CLEAR reply does not respawn the process.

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
