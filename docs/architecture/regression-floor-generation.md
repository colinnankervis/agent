# Regression floor: generation check and request-full stub

Companion to `regression-floor.md`. The steps below are already in `harvest.lisp`. The goal states the running rule.

## Goal

The running script stamps the generation on the request. It does not drop a RESULT because that generation is older than `*outstanding*`. Outstanding is not a generation gate and is not a send gate. A body with a command still in flight returns before map copy, so that generation is not stored. The echo is drained before the think, and the next think reads the picture. Map copy returning 1 skips the think. `apply-view` skips the think when the generation is older than `*last-applied*`. A generation greater than or equal to `*last-applied*` is kept. Equality has to be kept: treating equality as stale skips every think after the first. No new wire types.

## Versioning (minimal)

- `*seen*` is the generation from map copy. `apply-view` compares it with `*last-applied*`.
- The request stamps `:world-version` and `:agent-version` from the slot view. There is no Lisp counter that bumps `*agent-version*`.
- Harvest stores the body id in `:agent-id` of that same request.

```lisp
(defvar *last-applied* nil)
(defvar *agent-version* 0)
```

When a RESULT arrives, match it by resume-token. Do not compare its generation with `*outstanding*`.

The running `apply-view` is:

```lisp
(defun apply-view (gen)
  (if (or (null *last-applied*) (>= gen *last-applied*))
      (progn (setf *last-applied* gen) t)
      (progn
        (%agent-log-error "request-full")
        nil)))
```

## Full-vs-delta rule (policy only)

The current protocol sends only full snapshots. Implement the policy anyway:

Call `apply-view` after a map copy that returned 0. If it returns nil, the think stops. The row is `request-full` on `agent_error_log`.

Do not invent a delta parser. Do not change the C view path.

## Done

- Single-agent test still completes the gather loop and still recovers from a disappearing deer or hall.
- Two-clone test: two runs (or two agents) with the same seed and command log produce matching simulation event logs and matching `agent_log` rows (ordered by `sim_tick`, `generation`, `id`).
- A generation older than `*last-applied*` writes `request-full` on `agent_error_log` and skips the think. That word does not appear on `agent_log`. A RESULT is not dropped because its generation is older than `*outstanding*`.

If the unit stops depositing, revert this change before continuing.

## Overall regression-floor done

After all three steps:

- The behavioral floor is intact.
- The policy is an explicit sketch with a cursor.
- Requests carry a resume-token and generation.
- The narrating trace can produce the sentence in `regression-floor.md`.
- Two clones on the same seed match.
