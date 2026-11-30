## Project instructions

- Start with docs/architecture/terminology-alignment.md for the standard BDI/HTN + Quality-Diversity vocabulary. Binding architecture is docs/architecture/context.md. Read both before changing interfaces.
- docs/architecture/agent-schema.md pins field names. docs/architecture/schema-spec.md binds them for the contract milestone.
- Plane process records, still ahead of the code: docs/architecture/daemon.md, docs/architecture/map-copy.md, docs/architecture/debug-log.md. The supervisor ring is administration. The map and the debug log do not cross it.
- agenthost/ is the host sources, including agenthost/agenthost.c. agentworker/ is the worker sources. The master is the parent of agenthost.
- Do not reopen an item marked [rejected] unless the code contradicts it.
- The plane code is a burst driver. Missing flags, signals, map copy, and the logger are work in progress, not a contradiction of those records.

## Branch rules

- Work on `code`. That branch is the source of truth for the programs and the notes. Update markdown there.
- `docs` is the branch the Grok.com web UI pushes. A session may add markdown under `docs/architecture` there. `merge-to-main.sh docs` merges that branch into `main`. `merge-to-main.sh code` merges `code` into `main`. Then `sync-lanes.sh` brings `main` back into `code` and `docs`.

## Architecture notes

Each decision has one owner. Another repository keeps a note only when that process does something the owner does not already say.

| Decision | Owner |
|---|---|
| Frame layouts, action ids, result codes | protocol |
| Movement, harvest, affordances, the store, the entity set | ruleset |
| Tick, queue, save thread, which export runs | simulation |
| What is extracted and sent on a session | communication |
| Drawing and keys | client |
| Readout and the script worker | agent |
| Tables and grants | historian |
| Process spawn and game.conf | master |
| Shared maps and desires, once those exist | message |
| Utility to create map-trees and stores | map_creator |


This repository owns agent. Do not restate another owner's decision. Do not move or delete architecture notes unless this session was asked to sort documents. An unbuilt phase stays.

Standard vocabulary (online BDI cycle and offline QD archive) is in docs/architecture/terminology-alignment.md. Supporting documents include plan-library.md and qd-archive.md.
