# MAP6 (agent)

Companion to protocol docs/architecture/map6.md.

## Readout

The agent’s perception of the ruleset is called the readout. Each admitted actor has its own 9×9, copied from that actor's view. Coordinates stay in world coordinates. A Ruleset 6 `OBJECT_REPLACE` of an id that front does not have is an appearance. The worker does not load a belief-map file and does not flush the window.

The worker does not receive `PROTO_VIEW_MAP_IMAGE` and does not send `PROTO_VIEW_MAP_REQUEST`. `PROTO_VIEW_LEAF_GRID` is skipped. It does not open or write a belief-map file, and it does not keep a disk cache. `family_id` on the identity record stays 0. There is no `families/` directory. The square is ephemeral and is `ruleset6.md` in this directory.

## Merge

Incoming snapshots carry origin, publisher, `world_gen`, and per-cell watermarks. Lisp queries that actor's window. There is no rendering. Cells outside the sent window are not remembered on the readout. Those cells stay in the belief-map cache. A first stamp on that cache may record generation 0 and terrain 0. Once it holds a non-zero `world_gen`, generation 0 is ignored: it does not clear the square and does not write cells or objects. A different non-zero generation still clears it. Terrain 0 does not wipe a stored non-zero terrain and does not drop objects on that cell.

## Persistence

The worker does not write a belief-map file. The in-memory cache is `ruleset6.md` in this directory. World flush is the simulation, in `ruleset/docs/architecture/ruleset6.md`.

## Deltas

A Ruleset 6 delta applies when the origin and `world_gen` match the held window and `base_world_version` matches. Any other case, including `PROTO_VIEW_MORE`, leaves the readout unchanged and the worker requests a full snapshot (`PROTO_VIEW_REQUEST_FULL`). That is the live window, not a map image. The belief-map cache is separate and is `ruleset6.md` in this directory. There is no `PROTO_VIEW_MAP_IMAGE`.
