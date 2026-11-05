# Regression floor (puppet)

The current `lisp/scripts/harvest.lisp` is the behavioral regression floor:
it completes move → harvest → deposit, survives a deer or hall disappearing,
responds to newly added entities, and is deterministic on the same map.

This file specifies the next increment that turns that behavior into an
explicit sketch + capability-request + narrating trace, still using the
existing aliens and the existing binary COMMAND/RESULT path.

No new wire types. No BDI. No nets. The harvest loop must stay green.

## 1. Sketch record and cursor dispatch

Replace the implicit cond with an explicit sketch record that matches the
template already named in `schema-spec.md`:

```lisp
(defvar *sketch*
  '(:sketch-id "haul/gather-and-deliver"
    :cursor locate-source
    :revision 1
    :bindings ((?store nil) (?source nil) (?resource food))
    :retry-count 0
    :resume-token "haul/gather-and-deliver:1:locate-source"))
```

After the latest view is copied:

- Bind `?store` and `?source` from the objects already scanned
  (designation 20 and 10).
- Dispatch on the current cursor instead of the outer cond.
- Advance the cursor only on success or on an explicit rebind.
- Persist only the record (cursor, revision, bindings, retry-count,
  resume-token). Do not serialize a stack.

The step list stays the authored template. Lisp may rebind and may replace
the unexecuted tail; it may not invent a new step kind.

Verify: the unit still completes the loop and still recovers when the deer
or hall disappears while a request is in flight.

## 2. Request record and narrating lines

Wrap the existing alien calls (`%move-to`, `%harvest`, `%deposit`) in a
small Lisp-side request record:

```lisp
(defun make-request (capability target)
  (list :capability capability
        :target target
        :generation *seen*
        :resume-token (getf *sketch* :resume-token)
        :sketch-id (getf *sketch* :sketch-id)
        :cursor (sketch-cursor)))
```

Build the request for the current cursor, call the corresponding alien,
and store the outstanding request (at least its resume-token and generation)
so the next think can match a RESULT.

Log narrating lines with `%agent-log`:

```lisp
(%agent-log 1
  (format nil "request ~A ~D gen ~D token ~A"
          capability target generation resume-token))

;; on reject
(%agent-log 1
  (format nil "reject ~A token ~A rebound-to ~D"
          reason resume-token new-source))
```

Once the `agent_log` columns from the historian spec exist, also fill
`sketch_id`, `cursor`, `resume_token`, and `reject_reason`.

The trace must be able to say:

> requested harvest of deer-12 at generation 88, rejected target-invalidated
> (token haul/gather-and-deliver:1:acquire), rebound to deer-9,
> deposited 3 food at hall-01.

## 3. Generation check and request-full stub

Treat the existing `generation` (from `agent_map_copy`) as the stand-in
for world-version. Keep a simple per-agent counter that you bump when you
see your own inventory or position change. Stamp both on the request record.

When a RESULT arrives, ignore it if its generation is older than the one
you issued the request against (treat it as stale).

Full-vs-delta rule (policy only; the current protocol sends only full
snapshots):

```lisp
(defun apply-view (gen)
  (if (or (null *last-applied*) (= gen *last-applied*))
      (progn (setf *last-applied* gen) t)
      (progn
        (%agent-log 1 "request-full")
        nil)))
```

If the generation jumps in a way you cannot apply, log "request-full" and
skip the think. For the puppet this almost never fires; the rule is what
matters.

## 4. Done

- Single-agent test: the unit still completes the gather loop and still
  recovers from a disappearing deer or hall.
- Two-clone test: two runs (or two agents) with the same seed and command
  log produce matching simulation event logs and matching `agent_log` rows
  (ordered by `sim_tick`, `generation`, `id`).
- The narrating trace contains the sentence above.

The existing harvest loop must stay green at every step. If a change makes
the unit stop depositing, revert that change before continuing.
