# Desire and inspect (agent)

Companion to protocol desire-inspect.md. The C-layer surfaces the
frames. Lisp decides what to do with them.

## Aliens

- agent_desire (inbound). Called when a PROTO_VIEW_DESIRE arrives
  on the caste socket. Arguments: correlation token, goal,
  constraints, compulsion. The C-layer demuxes by actor_id before
  the call.
- agent_inspect (outbound). Lisp calls it to emit a PROTO_VIEW_INSPECT.
  Arguments: to_account, kind, correlation_token, body. The C-layer
  sets from_actor_id from the body and writes the frame on the
  caste socket.

## First cut (C-layer only)

The worker accepts the desire frame and calls agent_desire. Lisp
may log the fields and continue the harvest cursor. No accept,
defer, or reject. The harvest regression floor stays green. A
desire that arrives while the puppet is walking does not change
the cursor.

## Second cut (harvest.lisp)

One outstanding desire record on the heap (token, goal, constraints,
compulsion). Last-wins if a second arrives before the reply.

At the start of each think, before the cursor step:

- compulsion 0 (suggestion): log it, keep the cursor.
- compulsion 1 (directive): if the goal is a symbol the sketch
  already understands (hold-position), pause the cursor for one
  think and emit idle. Otherwise keep walking.
- compulsion 2 (command): same as directive in this cut. Command
  stays rare; the puppet does not yet refuse it.

After the look, call agent_inspect once with kind 0 (thought),
the same correlation token, and a one-line body:

- accepted hold-position
- deferred harvest
- ignored unknown-goal

Clear the desire record after the inspect is sent. No belief
store, no desire catalog, no intention score. The sketch cursor,
request record, generation check, and narrating trace stay as
they are. Accept / defer / reject is only the one-line inspect
body. There is no separate reply frame in this cut.

## What stays green

Capability-request path, CAP1 header, resume-token, and the
multi-unit harvest path. A desire that is ignored does not
change the cursor.
