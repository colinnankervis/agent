# Context

## Goal

An RTS-like sim whose agents are a folk, not a click-army and not a policy that learned to walk. C++ owns the body and the law. Lisp owns BDI judgment. The player steers by desires and constraints. A life learns weights. A hall remembers culture. A caste's genome changes only offline, after history, and only for the next body or the next leader.

First product: twenty workers and one leader who can feed a hall or walk a ridge, explain why, and whose children may grow one new wire after first contact or a tech unlock. Overmind is dormant until that slice can explain itself.

## Decisions

- Six objects: belief, desire, order, intention, plan-sketch, genome. Packets transport them. A culture-fact is a belief with source culture. The mind is the runtime bag of the first five plus lifetime weights.
- Beliefs are subject/predicate records with confidence, source, valid-until, and world-version. Stale is not false. Contradictions may coexist; queries resolve by source, confidence, and recency.
- Desire catalogs are authored per caste. Hunter: preserve-self, satisfy-hunger, hunt-food, return-food, explore, assist-friendly, report-discovery, recover. Hauler swaps hunt/return for collect-food, deliver-food, report-blockage. comply-with-order is an authority term, not a goal.
- Orders are social objects: goal, constraints, rationale, permissions, success, failure, deadline, compulsion. Compulsion is suggestion, directive, or command. Suggestion writes order-pressure. Directive adds a classical floor if that input is unwired. Command bypasses arbitration and is survival or leader emergency only.
- An intention is a committed desire plus sketch id, cursor, minimum hold, and termination clauses. Switch only if the challenger beats current score plus commitment cost K plus margin. Guards skip K.
- Score is base + urgency + authority + bounded network adjustment − risk. Hard violations are disqualified before scoring. Network adjustment starts near ±0.4.
- Plan-sketches are registered templates. Lisp walks a cursor and may rebind or replace the unexecuted tail. Each step is one capability request. C++ executes. No invented step kinds.
- Genome is caste-level in v1, with desire, candidate, sketch, and param ports. Innovations are tagged by the event that made them legal. Guards are authored and run by a typed interpreter.
- Two clocks. Sim-tick is law. Cognition is about 2 Hz for units plus coalesced wakes, about 1 Hz for the leader on a digest, at or under 0.1 Hz for the overmind. The sim never waits.
- Two outbound Lisp messages: rare intention-commit, common capability-request with preconditions, expiry, and resume token. Reject kills the step, not the intention. Resume restores a persisted cursor, not a stack.
- Three stores. After a battle: mind gets episodes and a TD nudge; culture gets a depersonalized fact; genome gets only a fitness sample. Promotion is next spawn for units and succession for leaders.
- Replay is two-stage: shadow-decode plus a regression guard for every candidate; checkpoint re-sim, cold and adaptive, withheld and perturbed, for finalists only.
- A new tech or first contact registers a belief key immediately for classical systems. The node is eligible-unwired. The next epoch may add at most one connection.
- Credit is causal tags, enabling/interference events, residual by time-in-role, and the leader's treated-versus-untreated order-pressure gap. Exact leave-one-out is for leaders and finalists. Team win is a small term. Player override is logged and excluded from genome credit.
- Fitness is a vector: task, survival, efficiency, appropriate compliance, compute, withheld-replay generalization. Selection is Pareto or species share.
- Build readable agency before adaptation, and deterministic replay before evolution. Scripted competence is the regression floor.
- Packets are data-only. Reader evaluation is off.
- Roles are bound at assignment time. A body does not switch hunter and hauler mid-life in v1.
- Pinned names for belief, desire, order, intention, plan-sketch, genome, and capability-request are in docs/architecture/agent-schema.md.
- Implementable bindings for those names are in docs/architecture/schema-spec.md.
- The supervisor process that owns the worker rings is specified in docs/architecture/daemon.md.
- The worker map copy and the in-worker debug log are specified in docs/architecture/map-copy.md and docs/architecture/debug-log.md. Neither crosses the supervisor ring.

## Constraints

- C++ is authoritative for existence, versions, legality, path, LOS, firing, hunger, and inventories. Lisp beliefs are not sim facts.
- Networks emit scores and declared parameters only. They do not emit coordinates, paths, entity ids outside the candidate set, friend/foe tags, firing solutions, new desire kinds, new step kinds, or topology mutations.
- The player never issues waypoints. Player verbs are push-desire, set-constraint, inspect, and flag-notable.
- A living agent's topology is never rewritten. Weights may nudge on eligible connections only.
- Culture may insert beliefs and emit suggestion-level standing bias. It never writes topology.
- First contact keys on entity kind, not instance.
- Cognition, inference, consolidation, and evolution never run on the simulation thread. A late mind keeps the last valid action.
- One OS thread per unit is forbidden. Use mailboxes, budgets, and batched eval.

## Rejected

- [rejected] Continuous rtNEAT replacement of live units.
- [rejected] One genome per desire-net in v1.
- [rejected] Beliefs with TTL only and no confidence.
- [rejected] Shadow-decode as the only evaluator, and checkpoint rerun as the only evaluator.
- [rejected] Academy retraining of living units in v1.
- [rejected] Evolving the desire catalog in v1.
- [rejected] GP-grown guards in v1.
- [rejected] Player command compulsion.
- [rejected] Equal-split credit and scalar fitness.
- [rejected] Unrestricted eval of evolved Lisp.
- [rejected] A playable slice that waits until after structural evolution.

## Open

- Numeric k coefficients in commitment cost. Tune when agents flap or stonewall.
- Starting bound on network adjustment, near ±0.4, is a start not a law.
- MAP-Elites archive axes, deferred until three viable styles exist.
- Wire encoding: s-expression versus a tighter binary, decided at the contract milestone.

## Interfaces and invariants

- Envelope: schema version, sim-tick, seq, agent id, world-version, agent-version, expiry. A delta names its base version; a missing base forces a full snapshot.
- Capability request: affordance id, arguments, preconditions, constraints, expiry, resume token. C++ validates; it does not accept Lisp beliefs as facts.
- Order reply: accepted, deferred, rejected, or failed, with a reason.
- Reject reasons include stale version, target invalidated, no route, constraint violation, capability unavailable, expired.
- Plan state that must survive the process boundary: cursor, revision, bindings, retry count, resume token.
- Genome write path: fitness sample, then offline pass, then next spawn or succession. No other writer.
- Inspector must be able to state the winning desire, the order or culture source, and the confidence of the belief that justified the step.

## Out of scope

- Overmind campaign control, until the twenty-unit slice explains itself.
- Civilization scale, religion, and tech trees beyond the unlock door.
- MAP-Elites as a player-facing museum.
- Retraining veterans in place.
- Evolving general programs.
