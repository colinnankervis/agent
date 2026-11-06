# Family demux (agent)

Companion to protocol docs/architecture/family-demux.md.

## Worker demux

The worker C-layer demuxes by actor_id onto the roster entry and
therefore onto the Lisp script or caste that pilots it.
One script may own several bodies. The contract is "this frame is for
actor X," not "this frame is for connection Y."

## Spawn and death

Simulation informs the C-layer of birth and death by actor_id.
Lisp only attaches or drops cognitive state.

## Staging

Halfway step: multiple independent scripts in one worker, each with its
own TCP connection and key. Forces the demux without the family login.
End state: one family key, one TCP connection per worker, castes assigned
to workers.

## Inter-caste

Low-bandwidth messaging between co-located workers uses UNIX-domain
sockets. Not the public wire. Not the message host.
