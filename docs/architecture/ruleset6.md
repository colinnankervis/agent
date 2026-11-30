# Ruleset 6 (agent readout)

## Viewport-only (preserved)
C-layer can hand the per-actor 9×9 straight to Lisp. Scripts that never call belief-map aliens see only the live viewport. An account with the flag clear never allocates a cache and never sends a system-channel request. `agent_view_objects` is unchanged.

## Belief map (Phase 2)
After caste registration the server sends PROTO_VIEW_ACCOUNT when the flag is set, and also when the login has a team name. The frame may carry that name after the 8-byte body. `belief_map` 0 marks the slot clear and does not open a cache. The worker does not display the name. When `belief_map` is 1 the worker allocates one in-memory cache for that connection, sends PROTO_VIEW_MAP_REQUEST with an empty body, and assembles PROTO_VIEW_MAP_IMAGE chunks while roster and bundle frames continue to be parsed. The slot is not marked ready, so the host does not think, until the final chunk or until a flag-clear stream has shown it will not send an account frame.

Success writes one `agent_log` line, `belief map loaded`. Failure writes `belief map load failed` to `agent_log` and to stderr, then drops the socket the way a bad view frame does. The worker never opens or writes a belief-map file.

Each later ruleset-6 viewport on the connection is merged into the cache by world coordinate. A viewport whose world_gen does not match sends one MAP_REQUEST naming the cache world_gen and its highest watermark. The cache is not cleared locally. A teammate MAP_DELTA whose world_gen does not match sends that same request and leaves the cache. Any other rejected delta drops the socket.

`acquire-target` and `find-nearest` are C aliens. Lisp calls them and does not see the belief-map flag. The C layer searches the belief-map cache when it is ready and otherwise searches the published 9×9. Both return an object id and a cell, or none. Designation 0 matches any object. Distance is Chebyshev. A tie keeps the lower object id. `find-nearest` takes a required-flags mask. Mask 0 is that search. A non-zero mask keeps only objects that have every one of those bits. The belief cache and the published 9×9 both apply it. Harvest asks for designation 20 with `PROTO_OBJECT_TAKES_ONE`. While a body is carrying and no hall has the bit, the cursor stays idle. `acquire-target` measures from this connection's body and passes mask 0. A script that never calls them, and a flag-clear account, behave as Phase 1.

A script that wants a goal calls `find-nearest` from the acting body's cell. One call covers both cases: the published 9×9 when the cache is absent, and the cache when it is ready. A visible object is within four steps, so it is nearer than a remembered one. `move-to` may name an id inside the window or outside it. The worker sends that capability when the body is not already adjacent. A window with no local step is still sent. The server takes one step on the full grid or answers `NOT_AFFORDED`. `NOT_AFFORDED` does not drop the id. `NO_TARGET` drops it from the cache. A missing cache makes that drop a no-op. Harvest and deposit still require the id in the published window.

A teammate window arrives as MAP_DELTA and is applied into this connection's cache. find-nearest then sees an object that window carried, including one outside the published 9×9.
