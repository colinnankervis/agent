# Resume-token (agent)

Companion to protocol `docs/architecture/resume-token.md`.
The Lisp plan already builds a resume-token. This step puts it on the wire.

Vocabulary note (see terminology-alignment.md): resume-token identifies the current intention step (plan + cursor position).

## Agent command path

- Accept the token from Lisp (extend the existing command aliens or add
  a parallel call that carries the token bytes and length).
- Fill `proto_action.resume_token` and `token_len` before the command
  is sent.
- `token_len` must be 1..`PROTO_RESUME_TOKEN_MAX`. A zero-length token
  is not sent.

## Lisp

- The plan's `:resume-token` is the value that goes on the wire.
- On a RESULT or REJECT, match the echoed token to `*outstanding*`.
- The existing narrating log lines stay; they now have a wire echo to
  compare against.

## Done

- Harvest still completes.
- Destroying the deer still produces a reject whose echoed token matches
  the one the plan sent.
- Slice fixture sends a synthetic non-empty token and stays green.
