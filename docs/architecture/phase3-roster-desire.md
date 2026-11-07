# Phase 3: Dynamic roster and desire bus

Simulation is ground truth for the existence of entity bodies. Lisp only attaches or drops cognitive state.

## Born / died events

On birth the simulation emits a spawn message carrying `family_id`, `caste_id` (or genome id), and location. The worker C-layer that has claimed that family/caste adds the new `actor_id` to its roster and notifies Lisp (via an alien or a queued message on the ingress loop). Lisp reads the roster (or receives the event) and adds a mind to its loop.

Death is the reverse: the C-layer drops the roster entry; Lisp drops the cognitive state. No MySQL query occurs on either path.

The first body of a new caste may also trigger a script load (see Phase 2b and `evolution.md`). Later bodies of the same caste simply join the existing script.

## Scaling rule

Any number of UNIX hosts may run agenthosts and agentworkers. Each family lives on exactly one host. Multiple families (on different hosts) log in over the network and pilot entities. The public face of a family is ordinary TCP: concurrent connections from that family’s workers, all using the same family key, demuxed by `actor_id`. The private back-end (desire and belief exchange among the family’s scripts) is UNIX-domain sockets on that host.

## Message service (player-facing)

Pushing desires from the player and inspecting agent thoughts travels over the message passing interface. The new process (the `message` repository) lives on the same host as simulation and communication. It is a publish/subscribe service originally designed to facilitate a shared map; the same rings now carry desire perturbations and thought-inspection requests.

A player and an agent family join the same team. They share a map. The player publishes messages onto the ring; the target agent’s communication thread picks them up and forwards them on the wire to the worker C-layer. The C-layer injects the desire (or the inspection request) into the appropriate script’s mailbox or desire table. Thought summaries travel the reverse direction: Lisp → C-layer → wire → communication thread → message ring → player.

Shared perception (what the player sees and what the agents see) continues to use the ordinary view protocol over TCP.

## Agent-to-agent (UDS)

Scripts belonging to the same family may run in different `lisp_worker` processes on the same host. UNIX-domain sockets provide the private channel between them. SBCL can open `AF_UNIX` sockets directly from Lisp; no C-layer involvement is required for the Lisp-to-Lisp case. Payloads are short (desire deltas, belief summaries, constraints). Once the scheme exists, a script does not care whether its peer shares its process or lives in another worker.

Because a family never spans hosts, UDS is always reachable for this traffic.

## Done

- Simulation emits born/died events with `family_id` + `caste_id` + location.
- Worker C-layer updates its roster and notifies Lisp.
- Lisp attaches or drops cognitive state only.
- Families are confined to one UNIX host; many hosts may each run their own families.
- Public face is TCP (family key, `actor_id` demux); private back-end is UDS.
- Player and agent family join the same team and share a map via the message service + view protocol.
- Desire pushes and thought inspections from the player travel the message ring then the wire.
- Agent-to-agent desires and beliefs travel UDS.
- No `actor_id`s or live roster entries are stored in MySQL.
- The harvest loop still completes.

Ranks, files, and flocking remain pure C-layer body work. Lisp only issues high-level intents such as “move with this mob” or “move with this formation.”
