# MAP6 (agent)

Companion to protocol docs/architecture/map6.md.

## Sparse map

The singleton agent C-layer keeps one sparse local map and one merge
routine. A lone agent is the degenerate case of one publisher.
The same path accepts additional publishers later.

## Deltas

Apply a delta against the sparse map only when base_world_version
matches the last applied version for that geometry. Otherwise request full.
