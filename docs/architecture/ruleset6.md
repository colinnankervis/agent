# Ruleset 6 (agent readout)

## Viewport-only (preserved)
C-layer can hand the per-actor 9×9 straight to Lisp. Scripts that never call belief-map aliens see only the live viewport. An account with the flag clear never allocates a cache and never sends a system-channel request. `agent_view_objects` is unchanged.

## Belief map (Phase 2)
After caste registration the server sends PROTO_VIEW_ACCOUNT when the flag is set. The worker allocates one in-memory cache for that connection, sends PROTO_VIEW_MAP_REQUEST with an empty body, and assembles PROTO_VIEW_MAP_IMAGE chunks while roster and bundle frames continue to be parsed. The slot is not marked ready, so the host does not think, until the final chunk or until a flag-clear stream has shown it will not send an account frame.

Success writes one `agent_log` line, `belief map loaded`. Failure writes `belief map load failed` to `agent_log` and to stderr, then drops the socket the way a bad view frame does. The worker never opens or writes a belief-map file.

Each later ruleset-6 viewport on the connection is merged into the cache by world coordinate. A viewport whose world_gen does not match sends one MAP_REQUEST naming the cache world_gen and its highest watermark. The cache is not cleared locally.

`acquire-target` and `find-nearest` are C aliens. Lisp calls them and does not see a flag or a map. The C layer searches the belief-map cache when it is ready and otherwise searches the published 9×9. Both return an object id and a cell, or none. Designation 0 matches any object. Distance is Chebyshev. A tie keeps the lower object id. `acquire-target` measures from this connection's body. A script that never calls them, and a flag-clear account, behave as Phase 1.

Phase 3 team broadcasts are merged by communication; the agent simply sees a warmer cache.
