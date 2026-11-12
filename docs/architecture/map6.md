# MAP6 (agent)

Companion to protocol docs/architecture/map6.md.

## Readout

The agent’s perception of the ruleset is called the readout. Each admitted actor has its own 9×9, copied from that actor's view. Coordinates stay in world coordinates. A Ruleset 6 `OBJECT_REPLACE` of an id that front does not have is an appearance. The worker does not load a belief-map file and does not flush the window.

The next belief-map file is `communication/docs/architecture/map6.md`, under `comm/agents`. The worker does not load it. `family_id` on the identity record stays 0. There is no `families/` directory.

## Merge

Incoming snapshots carry origin, publisher, `world_gen`, and per-cell watermarks. Lisp queries that actor's window. There is no rendering. Cells outside the sent window are not remembered.

## Persistence

Not built. The worker does not write a local map cache. The readout lasts for the session. World flush is the simulation, in `ruleset/docs/architecture/ruleset6.md`.

## Deltas

A Ruleset 6 delta applies when the origin and `world_gen` match the held window and `base_world_version` matches. Any other case, including `PROTO_VIEW_MORE`, leaves the readout unchanged and the worker requests a full snapshot. There is no second map.
