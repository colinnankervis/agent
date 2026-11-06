# Capability-request (agent)

Companion to protocol `docs/architecture/capability-request.md`.

## Send

- Lisp builds the capability-request s-expression from the sketch
  (affordance, target, resume-token, versions, expiry, sketch-id, cursor).
- C layer sends it as `PROTO_VIEW_CAPABILITY`. It does not also send a
  binary command.
- Resume-token is the sketch token (already mandatory, 1..64).

## Match

- On RESULT or REJECT, match the echoed resume-token to `*outstanding*`
  as today.
- A stale-version reject is ignored the same way a stale RESULT is.

## Done

- Harvest still completes via the s-expression path.
- Destroying the deer still rebinds; the echoed token matches.
