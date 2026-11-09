# Family demux (agent)

Companion to protocol `docs/architecture/family-demux.md`.

## Worker demux

One `agentworker` has one TCP connection per slot. The C layer of that slot demuxes by `actor_id` onto the roster entry for that connection. The roster is the `actor_id`s with the slot's `caste_id`. One script may own several bodies, and those bodies share that slot's connection. The contract on an entity frame is "this frame is for actor X," not "this frame is for connection Y." The connection was already chosen by `caste_id`.

A frame with no `actor_id` is the system frame of the slot. Every slot has one. The roster may be empty.

## Spawn and death

Simulation informs the C layer of birth and death by `actor_id`, on the connection selected by `caste_id`. Lisp attaches or drops cognitive state for that body. The script stays loaded when the last body is gone.

## Login

Type 2 is one live login of an agent key, game-wide: the script exists once. Two agent keys on one file are two agents. Type 3 is many live logins of a family key. The same script may run in several slots, each with its own `caste_id` and its own connection. An over-mind is type 3, one per family. Communication refuses a second connection whose `caste_id` that family already holds. There is no second worker program for families.

## Inter-caste

Low-bandwidth messaging between co-located workers uses UNIX-domain sockets. Not the public wire. Not the message host.
