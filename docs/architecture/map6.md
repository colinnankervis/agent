# MAP6 (agent)

Companion to protocol docs/architecture/map6.md.

## Readout

The agent’s perception of the ruleset is called the readout. The singleton agent C-layer keeps one sparse local map (the readout) and one merge routine. A lone agent is the degenerate case of one publisher (its own 9×9). The same path accepts additional publishers later (family actors or teammate views from the message-host).

The readout is a non-authoritative cache. The server-side belief map under `/home/gamed/<gamename>/agents/<agentname>/<mapname>.str` (or `families/`) is the source of truth and is loaded on login when present. The `families/` path and the family fields in STR, MAP, and OBJ stay until the MAP6 pass removes them.

## Merge

Incoming snapshots carry origin/offset, publisher tag, geometry id, and per-cell generation watermark. The C-layer places cells and objects at world coordinates, updates watermarks, and derives the live 9×9 window on the fly from the entity’s current position. Everything outside the window is remembered. Lisp queries the readout for pathfinding and search; no rendering occurs.

## Persistence

When flush=on a background thread may write the local cache; it is never read back as authority. When flush=off the readout is RAM-only for the session.

## Deltas

Apply a delta against the sparse map only when base_world_version matches the last applied version for that geometry. Otherwise request full.
