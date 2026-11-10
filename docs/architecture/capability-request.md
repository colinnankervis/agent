# Capability-request (agent)

Companion to protocol `docs/architecture/capability-request.md`.

## Send

- Lisp builds the capability-request s-expression from the sketch (affordance, target, resume-token, versions, expiry, sketch-id, cursor). Harvest stores the body id in `:agent-id`. The s-expression has no `:actor-id` field.
- On a caste socket the C layer sends `PROTO_VIEW_CAPABILITY` as a CAP1 header (16 bytes: magic, reserved 0, `actor_id`) followed by that s-expression. It does not also send a binary command. Communication keeps the s-expression alone in the session annex.
- Resume-token is the sketch token (1..64). Harvest embeds the body id in the token so two bodies do not share one.

## Match

- On RESULT or REJECT, match the echoed resume-token. The echo record does not carry `actor_id`.
- Map copy returning 1 skips the think. `apply-view` skips the think when the generation is older than `*last-applied*`. Outstanding is not a generation gate and is not a send gate.

## Done

- Harvest completes via the s-expression path, one capability per published generation, round-robin across ready bodies.
- One session annex, one applied action per tick. The header actor is the body the simulation steps.
