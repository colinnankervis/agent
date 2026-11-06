# Regression floor: generation check and request-full stub

Companion to `regression-floor.md`. This file is the implementation brief for the third of the three agent-side steps. Do this after the request record and narrating lines are green.

## Goal

Stamp the existing generation on every request, ignore a RESULT whose generation is older than the one the request was issued against, and implement the full-vs-delta policy as a stub. No new wire types. The harvest loop must stay green.

## Versioning (minimal)

- Treat the `generation` returned by `agent_map_copy` / `*seen*` as the stand-in for world-version.
- Keep a simple per-agent counter (e.g. `*agent-version*`) that you bump when you observe your own inventory or position change.
- Stamp both on the request record from the previous step.

```lisp
(defvar *last-applied* nil)
(defvar *agent-version* 0)
```

When a RESULT arrives (or when you re-scan and the target is gone):

- If the RESULT’s generation is older than the generation stored in `*outstanding*`, treat it as stale and ignore it.
- Otherwise apply it and advance or rebind as before.

## Full-vs-delta rule (policy only)

The current protocol sends only full snapshots. Implement the policy anyway:

```lisp
(defun apply-view (gen)
  (if (or (null *last-applied*) (= gen *last-applied*))
      (progn (setf *last-applied* gen) t)
      (progn
        (%agent-log 1 "request-full")
        nil)))
```

Call `apply-view` after a successful map copy. If it returns nil, log “request-full” and skip the rest of the think. For the puppet this almost never fires; the rule is what matters.

Do not invent a delta parser. Do not change the C view path.

## Done

- Single-agent test still completes the gather loop and still recovers from a disappearing deer or hall.
- Two-clone test: two runs (or two agents) with the same seed and command log produce matching simulation event logs and matching `agent_log` rows (ordered by `sim_tick`, `generation`, `id`).
- A deliberately stale generation is ignored (or the request-full path is exercised in a unit-style check).

If the unit stops depositing, revert this change before continuing.

## Overall regression-floor done

After all three steps:

- The behavioral floor is intact.
- The policy is an explicit sketch with a cursor.
- Requests carry a resume-token and generation.
- The narrating trace can produce the sentence in `regression-floor.md`.
- Two clones on the same seed match.
