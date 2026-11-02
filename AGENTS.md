# Project instructions

- Binding architecture is docs/architecture/context.md. Read it before changing interfaces.
- docs/architecture/agent-schema.md pins field names. docs/architecture/schema-spec.md binds them for the contract milestone.
- Plane process records, still ahead of the code: docs/architecture/daemon.md, docs/architecture/map-copy.md, docs/architecture/debug-log.md. The supervisor ring is administration. The map and the debug log do not cross it.
- plane/ is the C runtime of the plane host. The master is the parent of lisp_plane_host.
- Do not reopen an item marked [rejected] unless the code contradicts it.
- The plane code is a burst driver. Missing flags, signals, map copy, and the logger are work in progress, not a contradiction of those records.

## Branch rules

- Work on `code`. That branch is the source of truth for the programs and the notes. Update markdown there.
- `docs` is for the grok.com web UI. A discussion there may add a new context file. Bring that new file to `main`, then into `code`. Do not take any other change from `docs`.
- Overwrite `docs` from `main` after `code` is merged. Do not merge `docs` into `main` or `code`.
