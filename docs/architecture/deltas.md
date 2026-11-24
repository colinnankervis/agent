# Delta snapshots (agent)

Companion to protocol `docs/architecture/deltas.md`.

## Apply

- Apply a delta only if its base_world_version equals the last applied
  world_version.
- On a match, apply the ops and advance the stored world_version and
  agent_version.
- On a mismatch, ignore the delta, write `request-full` on
  `agent_error_log`, and request a full snapshot. Do not print it.
  Do not apply a partial update.

## Done

- The harvest loop still completes on full snapshots.
- A delta whose base matches is applied.
- A delta whose base does not match is ignored and a full snapshot is
  requested.
