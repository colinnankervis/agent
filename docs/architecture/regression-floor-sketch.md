# Regression floor: plan record and intention (cursor) dispatch

Companion to `regression-floor.md`. This file is the implementation brief for the first of the three agent-side steps.

Vocabulary note (see terminology-alignment.md): the “sketch” is a plan in the plan library; the “cursor” is the current position in an intention. Wire fields keep historical names.

## Goal

Replace the implicit cond in `lisp/scripts/harvest.lisp` with an explicit plan record and a cursor (intention-stack position) dispatch. Keep calling the same aliens (`%map-copy`, `%view-objects`, `%self`, `%view-cargo`, `%move-to`, `%harvest`, `%deposit`, `%agent-log`). The unit must still complete move → harvest → deposit and must still recover when the deer or hall disappears while a request is in flight.

## Plan record

```lisp
(defvar *sketch*
  '(:sketch-id "haul/gather-and-deliver"
    :cursor locate-source
    :revision 1
    :bindings ((?store nil) (?source nil) (?resource food))
    :retry-count 0
    :resume-token "haul/gather-and-deliver:1:locate-source"))
```

Helpers:

```lisp
(defun sketch-cursor () (getf *sketch* :cursor))
(defun (setf sketch-cursor) (new)
  (setf (getf *sketch* :cursor) new)
  (setf (getf *sketch* :resume-token)
        (format nil "~A:~D:~A"
                (getf *sketch* :sketch-id)
                (getf *sketch* :revision)
                new)))
```

The authored steps (do not invent new kinds) of this plan:

- `locate-source` — bind `?source` from the current view (designation 10). On success → `request-travel`.
- `request-travel` — capability `move-to` toward `?source`. On rejection (target gone) → rebind or abandon.
- `acquire` — capability `harvest` on `?source`. On success → `request-return`.
- `request-return` — capability `move-to` toward `?store` (designation 20).
- `deposit` — capability `deposit` of the carried item.
- `evaluate-goal` — test whether the intention is satisfied; if not, return to `locate-source`.

## Integration into harvest-think

Keep the existing view copy, object scan, self, and cargo logic. After the scan:

1. Bind `?store` and `?source` from the objects just seen (designation 20 and 10). Update the bindings in `*sketch*`.
2. Dispatch on `(sketch-cursor)` instead of the outer cond that currently tests `(> carrying 0)` then `deer-id`.
3. For the current cursor (intention position), decide the verb and target exactly as the old cond did, then call the same alien.
4. On success (rc 0 or 1 as appropriate), advance the cursor.
5. On a missing target, rebind `?source` from the current view or set the cursor to a clean idle/abandon state. Do not crash.
6. Persist only the plan record. Do not serialize a stack.

## Cursor (intention position) transitions (minimal)

| current cursor | condition | next cursor |
|----------------|-----------|-------------|
| locate-source | deer found | request-travel |
| locate-source | no deer | stay (idle) |
| request-travel | adjacent to source | acquire |
| request-travel | source gone | locate-source (rebind) |
| acquire | harvest queued or done | request-return |
| acquire | source gone | locate-source (rebind) |
| request-return | adjacent to store | deposit |
| deposit | deposit done or no cargo | evaluate-goal |
| evaluate-goal | still hungry / more food | locate-source |
| evaluate-goal | done | stay or idle |

The exact rc meanings stay those already returned by the aliens (`0` queued, `1` arrived, `2` no route, `3` full, `4` unknown). Do not change the C side in this step.

## Done

- Single run completes the gather loop on a map with one deer and one hall.
- Destroying the deer or the hall while the script is busy does not crash; the unit rebinds or idles.
- Adding a deer or hall mid-run is picked up on the next think.
- Same map + seed produces the same outcome.

If the unit stops depositing, revert this change before continuing.
