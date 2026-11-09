# Family demux (agent)

Companion to protocol `docs/architecture/family-demux.md`.

## Worker demux

One `agentworker` has one TCP connection per loaded slot. The host chooses the slot. The C layer demuxes that connection by unit `actor_id`. The roster starts empty. One script may own several bodies, and those bodies share the slot's connection. The connection was already chosen by `caste.id`.

A frame with no `actor_id` is the system frame. Every slot has one. A `none` cap has no entity frames. `single` has at most one. `multi` has as many as have been spawned.

## Spawn and death

The simulation informs the C layer of birth and death by unit `actor_id` on the system frame. Lisp attaches or drops cognitive state for that body. The script stays loaded when the last body is gone. Login does not create a body.

## Login

Type 2 is one live login of an agent key, game-wide. Type 3 is one live login per caste of a family key. The same script may run in several slots under a family key, each with its own ordinal and its own connection. There is no second worker program.

## Inter-caste

Low-bandwidth messaging between co-located workers uses UNIX-domain sockets. Not the public wire. Not the message host.
