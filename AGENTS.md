# Project instructions

- Binding architecture is docs/architecture/context.md. Read it before changing interfaces.
- docs/architecture/agent-schema.md pins field names. docs/architecture/schema-spec.md binds them for the contract milestone.
- Plane process records, still ahead of the code: docs/architecture/daemon.md, docs/architecture/map-copy.md, docs/architecture/debug-log.md. The supervisor ring is administration. The map and the debug log do not cross it.
- agenthost/ is the host sources, including agenthost/agenthost.c. agentworker/ is the worker sources. The master is the parent of agenthost.
- Do not reopen an item marked [rejected] unless the code contradicts it.
- The plane code is a burst driver. Missing flags, signals, map copy, and the logger are work in progress, not a contradiction of those records.

## Branch rules

- Work on `code`. That branch is the source of truth for the programs and the notes. Update markdown there.
- `docs` is the branch the Grok.com web UI pushes. A session may add markdown under `docs/architecture` there. `merge-to-main.sh docs` merges that branch into `main`. `merge-to-main.sh code` merges `code` into `main`. Then `sync-lanes.sh` brings `main` back into `code` and `docs`.
