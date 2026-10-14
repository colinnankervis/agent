# Project instructions

- Binding architecture is docs/architecture/context.md. Read it before changing interfaces.
- docs/architecture/agent-schema.md pins field names. docs/architecture/schema-spec.md binds them for the contract milestone.
- Plane process records, still ahead of the code: docs/architecture/daemon.md, docs/architecture/map-copy.md, docs/architecture/debug-log.md. The supervisor ring is administration. The map and the debug log do not cross it.
- plane/ is the C/C++/Lisp runtime. 
- Do not reopen an item marked [rejected] unless the code contradicts it.
- The plane code is a burst driver. Missing flags, signals, map copy, and the logger are work in progress, not a contradiction of those records.
## Branch rules
- Grok Build CLI sessions work only on the `code` branch (or feature branches off it).
- Never switch to, check out, or write on the `docs` branch.
- Update documentation, AGENTS.md, and other markdown files in the `code` branch alongside the code.
- The `docs` branch is for Grok.com web UI sessions. It is periodically overwritten from the current milestone state of the code side so web sessions see up-to-date results. Do not treat `docs` as a place for ongoing implementation work.
