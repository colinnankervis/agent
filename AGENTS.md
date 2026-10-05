# Project instructions

- Binding architecture is docs/architecture/context.md. Read it before changing interfaces.
- docs/architecture/agent-schema.md pins field names. docs/architecture/schema-spec.md binds them for the contract milestone.
- Plane process records, still ahead of the code: docs/architecture/daemon.md, docs/architecture/map-copy.md, docs/architecture/debug-log.md. The supervisor ring is administration. The map and the debug log do not cross it.
- plane/ is the C/C++/Lisp runtime. run/ and train/ are separate trees.
- docs/narrative and docs/philosophy are background. Do not implement from them.
- Do not reopen an item marked [rejected] unless the code contradicts it.
- Implementation lands on the code branch. Architecture anchors land on the docs branch.
- The plane code is a burst driver. Missing flags, signals, map copy, and the logger are work in progress, not a contradiction of those records.
