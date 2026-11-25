# Regression floor (puppet)

The current `lisp/scripts/harvest.lisp` is the behavioral regression floor:
it completes move → harvest → deposit, survives a deer or hall disappearing,
responds to newly added entities, and is deterministic on the same map.

This file is the overview. The three briefs record how the floor was built:

- `regression-floor-sketch.md` — plan record and intention-stack (cursor) dispatch
- `regression-floor-request.md` — request record and narrating lines
- `regression-floor-generation.md` — generation check and request-full stub

`lisp/scripts/harvest.lisp` is the running script. Where a brief disagrees with that file, the file wins. The body is the fasl between the `SCRIPT-BODY` markers. No new wire types. No full BDI cycle yet. No nets.

Vocabulary note (see terminology-alignment.md): the “sketch” is a plan in the plan library; the “cursor” is the current position in an intention stack. Wire columns keep their historical names (`sketch_id`, `cursor`).

The `agent_log` columns (`sketch_id`, `cursor`, `revision`, `resume_token`,
`reject_reason`, `affordance_id`, `request_seq`) are now present.
Fill them when the logger path supports it; the narrating comment text is
sufficient until then.

## Done (after all three)

- Single-agent test: the unit still completes the gather loop and still
  recovers from a disappearing deer or hall.
- Two-clone test: two runs (or two agents) with the same seed and command
  log produce matching simulation event logs and matching `agent_log` rows
  (ordered by `sim_tick`, `generation`, `id`).
- The narrating trace can say:

> requested harvest of deer-12 at generation 88, rejected target-invalidated
> (token haul/gather-and-deliver:1:acquire), rebound to deer-9,
> deposited 3 food at hall-01.

If a change makes the unit stop depositing, revert that change before continuing.
