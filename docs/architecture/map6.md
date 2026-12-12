# MAP6 (agent)

Companion to protocol docs/architecture/map6.md.

## Readout

The agent’s perception of the ruleset is called the readout. Each admitted actor has its own 9×9, copied from that actor's view. Coordinates stay in world coordinates. A Ruleset 6 `OBJECT_REPLACE` of an id that front does not have is an appearance. The worker does not load a belief-map file and does not flush the window.

The worker does not receive `PROTO_VIEW_MAP_IMAGE` and does not send `PROTO_VIEW_MAP_REQUEST`. It parses `PROTO_VIEW_LEAF_GRID` once. A second grid is a bad frame and the first grid stays. The belief image is one slot per leaf. Files are `agents/<agent>/castes/<caste>/map_cache/<store>/leaf/<n>.str`. `family_id` on the identity record stays 0. There is no `families/` directory. The leaf cache is `ruleset6.md` in this directory.

## Merge

Incoming snapshots carry origin, publisher, `world_gen`, and per-cell watermarks. Lisp queries that actor's window. There is no rendering. Cells outside the sent window are not remembered on the readout. Those cells stay in the belief-map cache when their leaf was seen. The grid's generation is known when the frame is accepted. A grid whose `world_gen` is 0 still accepts a generation-0 stamp. Once a non-zero `world_gen` is known, generation 0 is ignored: it does not clear the leaves and does not write cells or objects. A different non-zero generation frees every leaf and keeps the shape. Terrain 0 is not stored and does not drop an object, including one whose stored terrain is already 0. An object stays until a stamp views that cell with non-zero terrain and omits it. A missing leaf stays empty.

## Persistence

Dirty leaves are written on the caste's existing flush turn and again when that caste is released. The file is MC02. The in-memory cache is `ruleset6.md` in this directory. World flush is the simulation, in `ruleset/docs/architecture/ruleset6.md`.

## Deltas

A Ruleset 6 delta applies when the origin and `world_gen` match the held window and `base_world_version` matches. Any other case, including `PROTO_VIEW_MORE`, leaves the readout unchanged and the worker requests a full snapshot (`PROTO_VIEW_REQUEST_FULL`). That is the live window, not a map image. The belief-map cache is separate and is `ruleset6.md` in this directory. There is no `PROTO_VIEW_MAP_IMAGE`.
