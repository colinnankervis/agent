# GM load / unload (post-Phase 1)

Manual GM commands to load or unload a singleton Lisp script in a slot. Available after Phase 1’s `PLANE_OP_LOAD` and `PLANE_OP_CLEAR` exist. No family demux, no spawn frames, and no message service are required.

## Unload

```
unload <worker> <slot>
```

- Worker is required (multiple agentworkers may exist).
- Agenthost sends `PLANE_OP_CLEAR` for that slot.
- Slot is reset: script dropped, TCP connection closed, think-table row removed.
- The agent is made to LEAVE. The MySQL row is left untouched.
- Status is returned to the GM.

## Load

```
load <worker> <slot> <selector> <caste_id>
```

Example: `load worker1 0 testagent1 1`

- Agenthost sends `PLANE_OP_LOAD` (`a` = slot, `b` = `caste_id`, `name` = selector).
- Selector names both the script file (`scripts/<selector>.lisp`) and the key file (`<selector>.key`). Selecting a different Lisp filename from the key file is a later refinement.
- `caste_id` is recorded but not yet used for routing (Phase 1 is still 1:1 script ↔ agent). It is kept so the command shape works in later phases.
- On success the slot becomes ready, the script ENTERs, and it starts receiving THINKs.
- On failure (status 1/2/3) the slot stays not ready; the GM can CLEAR and retry.

## Path

Both commands are GM-only and travel the normal client command path (or a small admin channel). They do not require the message service.

Repos involved: client (command entry), protocol (admin command shape), communication (routing to agenthost), agent (agenthost sends LOAD/CLEAR). Simulation is not involved; the only world effect is the existing LEAVE on connection drop.

## Out of scope

- Spawn-mob / delete-mob (after Phase 3).
- Family key or `actor_id` demux.
- Any change to MySQL agent rows.
