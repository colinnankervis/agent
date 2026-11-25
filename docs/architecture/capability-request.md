# Capability-request (agent)

Companion to protocol `docs/architecture/capability-request.md`.

Vocabulary note (see terminology-alignment.md): capability-request is emitted from the current intention step (plan + cursor). Sketch-id and cursor remain wire fields.

## Send

- Lisp builds the capability-request s-expression from the current intention (affordance, target, resume-token, versions, expiry, sketch-id / plan id, cursor / intention position). Harvest stores the body id in `:agent-id`. The s-expression has no `:actor-id` field.
- On a caste socket the C layer sends `PROTO_VIEW_CAPABILITY` as a CAP1 header (16 bytes: magic, reserved 0, `actor_id`) followed by that s-expression. It does not also send a binary command. Communication keeps the s-expression alone in the session annex.
- Resume-token is the plan token (1..64). Harvest embeds the body id in the token so two bodies do not share one.

## Match

- On RESULT or REJECT, match the echoed resume-token. The echo record does not carry `actor_id`.
- Map copy returning 1 skips the think. `apply-view` skips the think when the generation is older than `*last-applied*`. Outstanding is not a generation gate and is not a send gate.

## Done

- Harvest completes via the s-expression path. One think visits every admitted body, up to the spawn cap (`PROTO_ACTOR_CAP`, 16). Each body sends at most one capability for that generation. Return 0 stays outstanding until the echo. Return 1 on a walk means the body is already on the goal, the request is dropped, and the cursor advances. Any other return staged nothing and drops the request, so the next think can send.
- A visible goal with no step inside the 9×9 is queued. Return 0 still waits for the echo. The server searches the full grid and takes one step or answers `NOT_AFFORDED`. That echo clears the outstanding request. The hall stays in the cache.
- The worker holds one echo per body, up to that same cap, until the script drains the ring. A generation of sixteen results fits.
- The session has one capability annex per actor, up to that same cap. The simulation applies every command already queued for the session. The header actor is the body that command steps.
