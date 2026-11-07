# Phase 3: Dynamic roster and desire bus

Simulation is ground truth for the existence of entity bodies. Lisp only attaches or drops cognitive state.

## Born / died events

On birth the simulation emits a spawn message carrying `family_id`, `caste_id` (or genome id), and location. The worker C-layer that has claimed that family/caste adds the new `actor_id` to its roster and notifies Lisp (via an alien or a queued message on the ingress loop). Lisp reads the roster (or receives the event) and adds a mind to its loop.

Death is the reverse: the C-layer drops the roster entry; Lisp drops the cognitive state. No MySQL query occurs on either path.

The first body of a new caste may also trigger a script load (see Phase 2b and `evolution.md`). Later bodies of the same caste simply join the existing script.

## Message service (desires and thought inspection)

Pushing desires and inspecting agent thoughts travels over the message passing interface. The new process (the `message` repository) lives on the same host as simulation and communication. It is a publish/subscribe service originally designed to facilitate a shared map; the same rings now carry desire perturbations and thought-inspection requests.

A player and an agent family join the same team. They share a map. The player publishes messages onto the ring; the target agent’s communication thread picks them up and forwards them on the wire to the worker C-layer. The C-layer injects the desire (or the inspection request) into the appropriate script’s mailbox or desire table. Thought summaries travel the reverse direction: Lisp → C-layer → wire → communication thread → message ring → player.

Because the rings are local to one UNIX host, a family does not span hosts. The message service is also the path used for any other low-bandwidth, same-host pub/sub (shared map updates, belief summaries, constraints).

UNIX-domain sockets between workers remain available as a direct alternative for inter-caste desire signaling when the message service is not required, but the player-facing and team-shared path is the message ring.

## Done

- Simulation emits born/died events with `family_id` + `caste_id` + location.
- Worker C-layer updates its roster and notifies Lisp.
- Lisp attaches or drops cognitive state only.
- Player and agent family join the same team and share a map via the message service.
- Desire pushes and thought inspections travel: player → message ring → agent communication thread → wire → worker C-layer → Lisp (and the reverse for thoughts).
- No `actor_id`s or live roster entries are stored in MySQL.
- The harvest loop still completes.

Ranks, files, and flocking remain pure C-layer body work. Lisp only issues high-level intents such as “move with this mob” or “move with this formation.”
