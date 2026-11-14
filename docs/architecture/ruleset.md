# Agent ruleset readout

Agents get a **readout**; clients get a **presentation**. Both are the consumer’s perception of the ruleset (how a snapshot becomes something that consumer can act on). The simulation contract itself stays in the protocol repository.

The simulation contract stays in the protocol repository, `rulesets/ruleset_contract.h`. The live server policy is `ruleset/docs/architecture/ruleset6.md`. The client presentation contract stays in the client tree. This note is the worker readout contract. The live header is `rulesets/ruleset6/ruleset_contract.h`, `struct agent_ruleset`. The Ruleset 5 header includes that file and defines nothing of its own. The worker does not call `load`, `apply`, or `legal_actions`. Lisp does not see `struct agent_ruleset`.

The UNIX programs are the mechanism: the processes, the rings, the socket, and the view stream. A ruleset file is the policy for one snapshot id: how that image becomes a grid, and how a high-level command becomes one `proto_action`. Static linking is the path today. The export name is also what a later `dlopen` would resolve.

## Design

- Keep the simulation interface in protocol. A ruleset may include protocol records (`proto_map_cell`, `proto_map_object`, `proto_action`). The worker does not define a second `struct sim_ruleset`.
- Keep the readout interface in one header. `rulesets/ruleset6/ruleset_contract.h` is that contract. `agent_observed` and `agent_cursor` live there. The framework does not define a second `struct agent_ruleset`.
- Registration is an explicit offer. The worker offers `agent_ruleset6_export` and `agent_ruleset5_export`. There is no constructor and no linker-only table. A build that does not link the archive does not call the export.
- Hide private state. Helpers stay static in the ruleset file. The framework calls `fits`, `read_tail`, `project`, `next_step`, `fill_harvest`, and `fill_deposit`. The ruleset does not open the socket and does not call MariaDB.
- The dependency arrow points from the ruleset to `rulesets/ruleset6/ruleset_contract.h` and to protocol. A protocol header does not include an agent ruleset.
- Version the contract. `AGENT_RULESET_VERSION` is 1. `agent_ruleset.version` carries that value. The framework refuses a different version. The version is the shape of this struct, not the snapshot's ruleset id.
- Select by the snapshot's `ruleset_id`. The game.conf `ruleset_name` is not the selector. An id with no linked policy fails the view.
- Each ruleset lives in its own static library. `agenthost` does not link it. The worker prints each linked export before the image boots.
- `read_tail` returns 0 when the tail was consumed, 1 when the cursor ran short, and -1 when the tail is bad. On 1 the caller does not advance. On 0 the cursor sits on the first byte after the tail. `project` writes the grid the alien copies. `next_step` returns 0 when one step was filled, 1 when the agent is already in range, and 2 when there is no route. `fill_harvest` and `fill_deposit` return 0 when filled and 4 when the target is not in the published set.

## ruleset6

`agent_ruleset6_export` returns the readout for snapshot id 6. The window is the centered 9×9. `project` writes that window. `next_step` takes world coordinates. Chebyshev distance at most 1 returns 1 and does not fill a step. A target outside the window returns 2. Terrain 0, water, and mountain are blocked. Otherwise a local search fills one cardinal step, `x` 0, `y` 0. Among the steps that remain on a shortest path, the step closest to the straight line from the unit to the target is kept. Equal distance to that line keeps the step on the smaller remaining axis, then north, west, south, east. The action ids are `PROTO_ACTION_W`, `PROTO_ACTION_A`, `PROTO_ACTION_S`, and `PROTO_ACTION_D`. The server `move-to` is a different search, on the full grid, inside the ruleset, and it uses the same tie-break.

`fill_harvest` sends `PROTO_ACTION_HARVEST` with `x` 0, `y` 0, and `target_id` set to the affordance entity. `fill_deposit` sends `PROTO_ACTION_DEPOSIT` with `x` 0, `y` 0, and `target_id` set to the cargo id. Designation 10 is the deer and designation 20 is the hall. The server predicates are `ruleset/docs/architecture/ruleset6.md`.

`read_tail` consumes the name table, the affordance sets, and the cargo section. A carried item keeps its designation beside the object id. A piece of meat has no cell, so that designation is what a deposit line stores in `agent_log.target_kind`.

## ruleset5

`agent_ruleset5_export` returns the readout for snapshot id 5. This is the old picture. The grid is 10 by 10. `project` writes `material_id` into that grid. Terrain bytes are not interpreted by the framework.

Walkable search is 4-connected. The neighbor order is north, west, south, east. Water (1) and mountain (5) are blocked. A cell another object stands on is blocked, except the searcher's own cell and the target cell. Cost is 1. Arrived is Chebyshev distance at most 1. `next_step` keeps the first step of a shortest path. The filled command is one cardinal action, `x` 0, `y` 0, and `target_id` 1. The action ids are `PROTO_ACTION_W`, `PROTO_ACTION_A`, `PROTO_ACTION_S`, and `PROTO_ACTION_D`.

`fill_harvest` sends `PROTO_ACTION_HARVEST` with `x` 0, `y` 0, and `target_id` set to the affordance entity. `fill_deposit` sends `PROTO_ACTION_DEPOSIT` with `x` 0, `y` 0, and `target_id` set to the cargo id. A missing object or a missing self is no route.

`fits` requires 100 cells that cover the grid, each in range, with a terrain id from water through mountain, and every object inside the grid.

`read_tail` consumes the ruleset5 name table, the affordance sets, and the cargo section. Each cargo item keeps its designation beside the object id. A carried piece of meat has no cell, so that designation is what a deposit line stores in `agent_log.target_kind`. Designation 10 and designation 20 are named in this file so the sample script and the ruleset agree on the deer and the hall. The search does not branch on those numbers. `lisp/scripts/harvest.lisp` is the script that does.

`make ruleset-test` checks `fits` on a 10 by 10 and on a short grid, and checks that the first step around a water wall is uniquely north. The test does not open a socket and does not start SBCL.

## Out of scope

- Physics, time, and which ids the server accepts. Those stay on the server.
- Drawing. That stays in the client presentation.
- A second copy of `struct sim_ruleset` or `struct ruleset_client`.
- `dlopen` and hot reload.
