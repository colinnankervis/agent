# Ruleset 6 (agent readout)

## Viewport-only (preserved)
C-layer can hand the per-actor 9×9 straight to Lisp. Scripts that never call belief-map aliens see only the live viewport.

## Belief map (Phase 2, optional)
Allocated only when the per-account belief_map flag is set.
C-layer is sole writer of the caste’s cache.
Aliens such as acquire-target / find-nearest search the belief map when it exists, otherwise the current viewport.
Lisp does not see the difference.
Initial load and refreshes are system-channel requests; success logged to agent_log.
Cache only; never flushed by the agent.

Phase 3 team broadcasts are merged by communication; the agent simply sees a warmer cache.
