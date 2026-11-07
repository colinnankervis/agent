# Phase 1: Multi-script, multi-TCP in one worker

Bootstrap / half-step. One `lisp_worker` process (C-layer + one SBCL image) hosts several independent singleton agents, each with its own TCP connection and its own `.key`. They share the SBCL heap. This verifies basic loading of more than one script before family demux.

## Configuration

`/home/gamed/<gamename>/agent/agenthost.conf`: one line per worker is sufficient. Each line describes all properties needed for that worker. Each script occupies a numbered slot and carries a `caste_id` so the same script file can be loaded more than once.

Scripts themselves live in `/home/gamed/<gamename>/agent/scripts/`.

Example shape (illustrative):

```
worker worker1 slot0 caste_id 1 testagent1 slot1 caste_id 2 testagent1
limits worker1 threads 4 connections 4
```

Keys live at `/home/gamed/<gamename>/agent/<name>.key` (e.g. `testagent1.key`).

## Scripts and threads

Default assumption: one script equates to one Lisp thread. It is possible later to tie more than one script to a single Lisp thread of execution, but Phase 1 does not require it. The C-layer manages the threads and the TCP connections.

## Opcodes and status

Establish opcodes for “run this script in a Lisp thread”. Each carries an explicit reply/status so the agenthost knows success or failure. The load still occurs on lisp-main via `load-off-tick` and is refused on the tick path.

## Think table

Keyed by both slot and identity (and `caste_id`). Numbering is sufficient for this phase. View and command aliens take a slot argument.

## Regression

The regression floor already supports multi-agent ENTER. Phase 0 runs each agent in its own agentworker with a single TCP login. The Phase 1 target is two or more Lisp scripts (up to the configured maximum) running as threads inside one agentworker, each managed by the C-layer and each authenticated by its own key.

## Done

- Two or more singleton scripts (possibly the same file under different `caste_id`s) share one worker process and heap.
- Each has its own TCP connection and `.key`.
- Agenthost receives clear success/failure status for each load.
- Limits in `agenthost.conf` are enforced.
- Harvest loop still completes for each.
