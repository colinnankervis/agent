# MAP6 (agent)

Companion to protocol docs/architecture/map6.md.

## Readout

The agent’s perception of the ruleset is called the readout. Each admitted actor has its own 9×9, copied from that actor's view. Coordinates stay in world coordinates. A Ruleset 6 `OBJECT_REPLACE` of an id that front does not have is an appearance. The worker does not load a belief-map file and does not flush the window.

Communication writes the belief-map file. The path is `communication/docs/architecture/map6.md`, under `comm/agents`. The worker receives the image bytes and never a path. It does not open or write that file. `family_id` on the identity record stays 0. There is no `families/` directory.

## Merge

Incoming snapshots carry origin, publisher, `world_gen`, and per-cell watermarks. Lisp queries that actor's window. There is no rendering. Cells outside the sent window are not remembered on the readout. Those cells stay in the belief-map cache.

## Persistence

The worker does not write a belief-map file. The in-memory cache is `ruleset6.md` in this directory. World flush is the simulation, in `ruleset/docs/architecture/ruleset6.md`.

## Deltas

A Ruleset 6 delta applies when the origin and `world_gen` match the held window and `base_world_version` matches. Any other case, including `PROTO_VIEW_MORE`, leaves the readout unchanged and the worker requests a full snapshot. The readout is the live window. The belief-map cache is separate and is `ruleset6.md` in this directory.
