# Regression floor: request record and narrating lines

Companion to `regression-floor.md`. This file is the implementation brief for the second of the three agent-side steps. Do this after the plan record and cursor (intention position) dispatch are green.

Vocabulary note (see terminology-alignment.md): sketch_id / cursor remain the wire column names; they map to plan id and intention-stack position.

## Goal

Wrap the existing alien calls in a small Lisp-side request record, store the outstanding request, and emit narrating log lines. Keep calling the same aliens. The harvest loop must stay green.

The `agent_log` columns (`sketch_id`, `cursor`, `revision`, `resume_token`, `reject_reason`, `affordance_id`, `request_seq`) now exist. Fill them when the logger path supports it; until the C slot is extended, the narrating text in the comment is sufficient.

## Request record

```lisp
(defun make-request (capability target)
  (list :capability capability
        :target target
        :generation *seen*
        :resume-token (getf *sketch* :resume-token)
        :sketch-id (getf *sketch* :sketch-id)
        :cursor (sketch-cursor)))

(defvar *outstanding* nil)
```

## Integration

In the cursor (intention position) dispatch:

1. Build the request for the current cursor and target.
2. Call the corresponding alien (`%move-to`, `%harvest`, or `%deposit`).
3. Store the request in `*outstanding*` (at least resume-token, generation, capability, target).
4. On the next think, if a RESULT is visible (via the existing view or a later alien), match it to `*outstanding*` by generation and resume-token.
5. On success, clear `*outstanding*` and advance the cursor.
6. On reject (target gone, no route, unknown id), log the reject, rebind or abandon, and clear or replace `*outstanding*`.

## Narrating lines

Use the existing `%agent-log`:

```lisp
(%agent-log 1
  (format nil "request ~A ~D gen ~D token ~A"
          capability target generation resume-token))

;; on reject
(%agent-log 1
  (format nil "reject ~A token ~A rebound-to ~D"
          reason resume-token new-source))
```

When the logger accepts the extra columns, also supply:

- sketch_id (plan id)
- cursor (intention position)
- resume_token
- reject_reason (on reject rows)
- affordance_id / request_seq if available

The trace must be able to say:

> requested harvest of deer-12 at generation 88, rejected target-invalidated (token haul/gather-and-deliver:1:acquire), rebound to deer-9, deposited 3 food at hall-01.

Keep the old “verb rc id” lines if useful; the narrating lines are what prove the scheme.

## Done

- The unit still completes the loop.
- A disappearing deer produces a reject line that names the resume-token and the rebound (or abandon).
- `agent_log` rows (ordered by sim_tick, generation, id) contain the narrating information.

If the unit stops depositing, revert this change before continuing.
