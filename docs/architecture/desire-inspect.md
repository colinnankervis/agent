# Desire and inspect (agent)

Companion to protocol desire-inspect.md. The C-layer surfaces the
frames. Lisp decides what to do with them.

Vocabulary note (see terminology-alignment.md): an incoming order is an external event that may be adopted as a desire (subject to compulsion level). Inspector sentences speak in beliefs, current intention, and adoption/rejection reasons.

## Aliens

- agent_desire (inbound). Called when a PROTO_VIEW_DESIRE arrives
  on the caste socket. The call is on lisp-main. Arguments:
  correlation token, goal, a counted list of constraint strings,
  and compulsion. Lisp does not receive a raw byte region. The
  C-layer demuxes by actor_id before the call.
- agent_inspect (outbound). Lisp passes the actor id of the unit
  that is emitting the inspect, then to_account, kind, correlation
  token, and body. The C-layer sets from_actor_id from that
  argument when the body is admitted on this connection, and writes
  the frame on the caste socket. An empty roster, a body that is
  not admitted, a bad length, or a full outbound queue writes
  nothing and returns non-zero.

## First cut (C-layer only)

The worker accepts the desire frame and calls agent_desire. Lisp
may log the fields and continue the harvest cursor (intention position). No accept,
defer, or reject. The harvest regression floor stays green. A
desire that arrives while the puppet is walking does not change
the cursor.

## Second cut (harvest.lisp)

One outstanding desire record on the heap (token, goal, constraints,
compulsion). Last-wins if a second arrives before the reply.

At the start of each think, before the cursor step:

- compulsion 0 (suggestion): log it as an event, keep the current intention (cursor).
- compulsion 1 (directive): if the goal is a symbol the plan already understands (hold-position), pause the intention for one think and emit idle. Otherwise keep walking.
- compulsion 2 (command): same as directive in this cut. Command stays rare; the puppet does not yet refuse it.

After the look, call agent_inspect once with kind 0 (thought),
the same correlation token, and a one-line body that can later become a full sentence:

- accepted hold-position (adopted as desire / intention)
- deferred harvest
- ignored unknown-goal

Clear the desire record after the inspect is sent. No full belief base yet, no desire catalog, no intention score. The plan cursor, request record, generation check, and narrating trace stay as they are. Accept / defer / reject is only the one-line inspect body. There is no separate reply frame in this cut.

## What stays green

Capability-request path, CAP1 header, resume-token, and the multi-unit harvest path. A desire that is ignored does not change the intention (cursor).
