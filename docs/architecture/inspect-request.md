# Inspect request (agent)

Companion to protocol inspect-request.md.

Vocabulary note (see terminology-alignment.md): inspector sentences speak in beliefs, current intention, and the reason a desire was adopted or rejected.

## Inbound

The caste socket may receive PROTO_VIEW_INSPECT_REQUEST.
The socket thread does not enter Lisp. It checks that actor_id
is admitted on this connection. If not, it drops the frame and
stays up. If admitted, it copies from_account, kind, and token
into a POD and enqueues it on that slot's queue. A full queue
drops the POD.

## Drain

lisp-main is already inside the ingress callable. On each think
for that slot it drains the queue (one POD per think is enough
for the first cut) and calls the script handler with
from_account, kind, and token. It frees the POD after the
handler returns.

## Handler (first cut)

The script builds a fixed sentence for the kind and calls the
existing outbound alien agent_inspect:

- actor_id = the body from the POD
- to_account = from_account from the POD
- kind = the requested kind
- token = the echoed token
- body = the sentence

Fixed sentences for the first cut (later to be generated from beliefs and current intention):

- 0 thought: "harvesting" (current intention step)
- 1 doctrine: "no doctrine" (shared beliefs / culture)
- 2 lineage: "no lineage"
- 3 status: "carrying"

No cursor (intention position) change. No accept/defer/reject. The harvest path stays green.

## Alien

agent_inspect already exists and takes the emitting actor id.
The handler passes the requested body. The C-layer sets
from_actor_id from that argument only when the body is admitted.
