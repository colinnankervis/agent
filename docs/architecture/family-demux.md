# Caste demux (agent)

Companion to protocol `docs/architecture/family-demux.md`.

## Worker demux

One `agentworker` has one TCP connection per loaded slot. The host chooses the slot. The slot is a reusable grid cell and is not the routing id. The C layer demuxes that connection by unit `actor_id`. The roster starts empty. One script may own several bodies, and those bodies share the slot's connection. The connection was already chosen by `caste.id`.

A frame with no `actor_id` is the system frame. Every slot has one. Entity frames are the bodies that have been spawned. Every ready connection stays open to births. Nothing in this cut spawns a body.

## Spawn and death

The simulation informs the C layer of birth and death by unit `actor_id` on the system frame. Lisp attaches or drops cognitive state for that body. The script stays loaded when the last body is gone. Login does not create a body. `spawnunit` is not built. It takes `caste.id`.

## Login

Script login is only type 2. A type 3 frame is refused. One agent key may have one live login per caste. The same script may run in several slots under that key, each with its own ordinal and its own connection. There is no second worker program. This cut does not send `caste.id` after `LGN1`. Frame widths stay TBD.

## Inter-caste

Low-bandwidth messaging between co-located workers uses UNIX-domain sockets. Not the public wire. Not the message host.
