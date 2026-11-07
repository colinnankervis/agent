# Family demux — locked points

Companion to docs/architecture/family-demux.md. These six points are
decided. A build session must not invent alternatives.

## 1. Where actor_id must appear

actor_id is the universal routing key and is 1:1 with an entity body.
It must be present on:

- snapshot and delta (the observing body)
- command and capability-request (the acting body)
- RESULT and REJECT (the acting body)
- desire and inspect envelopes (to / from)

Where a frame already has it, keep it. Where it is missing, add it.
A frame with no actor_id is a singleton: the connection's account.

## 2. View filtering

Communication fans a view out per relevant actor_id. The worker receives
a multiplexed stream and demuxes. Communication does not pre-filter to
a single body before send on a family connection. On a singleton
connection the stream contains only that one actor.

## 3. Roster mapping

The worker holds a roster: actor_id → entity body, and actor_id → script / caste.
It is filled from the family_actor table at family login, and updated on
spawn/death notifications from the simulation.

One Lisp script may own several actor_ids. The worker hands that script
its roster (the actor_ids it pilots, and the entity each maps to).
The demux key is actor_id, not connection.

## 4. Halfway step

Multiple independent scripts in one worker, each with its own TCP
connection and its own key. Each connection is still a singleton
underneath (one actor). host.conf lists more than one worker/script.
This forces the in-worker demux without requiring family login.
End state remains: one family key, one TCP connection per worker,
castes assigned to workers.

## 5. Return path

RESULT and REJECT carry the actor_id of the body that sent the request.
The worker matches the inbound result to the outstanding request of
that actor_id (resume-token plus actor_id). A result for an actor_id
the worker does not own is ignored.

## 6. Capability-request identity

:agent-id is the authenticated identity (the account or the family).
It is not the body.

In the singleton case the authenticated identity and the body coincide,
so :agent-id happens to name the actor. In the family case they do not:
one connection owns many bodies.

The capability-request therefore carries both:

- :agent-id — the authenticated account or family
- :actor-id — the body this request is for (1:1 with an entity)

Do not overload :agent-id to mean the body. The script selects the
actor_id from the roster it was given.
