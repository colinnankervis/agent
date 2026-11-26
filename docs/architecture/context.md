# Context

## Goal

An RTS-like sim whose agents are a folk, not a click-army and not a policy that learned to walk. C++ owns the body and the law. Lisp owns BDI judgment. The player steers by desires and constraints. A life learns weights. A hall remembers culture. A caste's genome changes only offline, after history, and only for the next body or the next leader.

First product: twenty workers and one leader who can feed a hall or walk a ridge, explain why, and whose children may grow one new wire after first contact or a tech unlock. Overmind is dormant until that slice can explain itself.

The hierarchical ontology (different minds by rank, castes as species, networks that rank rather than act, DF-style legibility glue) is in docs/architecture/ranks.md and docs/architecture/ontology.md. This file keeps the decisions, constraints, and invariants that those documents expand. Vocabulary is standardized in docs/architecture/terminology-alignment.md.

## Decisions

- Six objects: belief, desire, order, intention, plan (in the plan library), genome (elite). Packets transport them. A culture-fact is a belief with source culture. The mind is the runtime bag of the first five plus lifetime weights. See terminology-alignment.md.
- Belief base consists of subject/predicate records with confidence, source, valid-until, and world-version. Stale is not false. Contradictions may coexist; queries resolve by source, confidence, and recency.
- Plan library is authored per caste. Each plan is a rule: triggering-event : context-condition ← body. Hunter examples include preserve-self, satisfy-hunger, hunt-food, return-food, explore, assist-friendly, report-discovery, recover. Hauler swaps hunt/return for collect-food, deliver-food, report-blockage. comply-with-order is an authority term, not a goal.
- Orders are social objects: goal, constraints, rationale, permissions, success, failure, deadline, compulsion. Compulsion is suggestion, directive, or command. Suggestion writes order-pressure. Directive adds a classical floor if that input is unwired. Command bypasses arbitration and is survival or leader emergency only. Orders arrive as events that may be adopted as desires (subject to compulsion). They are want-shaped pressure that units may accept, defer, refuse, or abandon for a reason the inspector can quote.
- An intention is a stack of partially executed plans (current plan + cursor, minimum hold, termination clauses). Switch only if the challenger beats current score plus commitment cost K plus margin. Guards skip K.
- Score is base + urgency + authority + bounded network adjustment − risk. Hard violations are disqualified before scoring. Network adjustment starts near ±0.4. Ranking nets are the option-selection and intention-reconsideration function.
- Plan library entries are registered templates. Lisp walks an intention (cursor) and may rebind or replace the unexecuted tail. Each step is one capability request. C++ executes. No invented step kinds. Lisp never emits a waypoint, path node, friend/foe tag, or firing solution; every outbound is a goal-shaped capability-request against an affordance the view already published.
- Genome is caste-level in v1 (an elite in the Quality-Diversity archive), with desire, candidate, plan, and param ports. Each caste is its own species: own genome family, own input alphabet, own desire heads. Shared culture genome only. Cross-caste crossover is rare and mostly cultural. Promotion is phenotype (a surviving body can be re-instantiated as a leader mind from a leader lineage plus memory of that body). Innovations are tagged by the event that made them legal. Guards are authored and run by a typed interpreter. Per-desire species pools are deferred. See docs/architecture/ontology.md and terminology-alignment.md.
- Three clocks. Sim-tick is law. Cognition is about 2 Hz for units plus coalesced wakes, about 1 Hz for the leader on a digest, at or under 0.1 Hz for the overmind. The sim never waits. Mind dies with the body. Culture is the hall’s common sense written at debrief. Genome (elite) changes only offline for the next spawn or succession. Event-triggered rites, not heartbeat evolution. Living topology frozen.
- Online control cycle (see terminology-alignment.md): (1) Perceive / update beliefs and generate events. (2) Select an event from the event queue. (3) Option generation: find plans whose triggering event unifies and whose context condition holds. (4) Ranking / arbitration: desire-score nets score applicable plans (and reconsider existing intentions). (5) Intention update: push chosen plan onto an intention stack, or suspend/drop. (6) Execute one step of the selected intention: advance cursor; emit capability-request (with resume-token) for primitives, or post internal event for subgoals.
- Two outbound Lisp messages: rare intention-commit, common capability-request with preconditions, expiry, and resume token. Reject kills the step, not the intention. Resume restores a persisted cursor, not a stack.
- Three stores. After a battle: mind gets episodes and a TD nudge; culture gets a depersonalized fact; genome gets only a fitness sample. Promotion is next spawn for units and succession for leaders. Genome is the QD archive that emits ranking nets.
- Replay is two-stage: shadow-decode plus a regression guard for every candidate; checkpoint re-sim, cold and adaptive, withheld and perturbed, for finalists only.
- A new tech or first contact registers a belief key immediately for classical systems. The node is eligible-unwired. The next epoch may add at most one connection.
- Credit is causal tags, enabling/interference events, residual by time-in-role, and the leader's treated-versus-untreated order-pressure gap. Exact leave-one-out is for leaders and finalists. Team win is a small term. Player override is logged and excluded from genome credit.
- Fitness is a vector: task, survival, efficiency, appropriate compliance, compute, withheld-replay generalization. Selection is Pareto or species share (QD archive).
- Build readable agency before adaptation, and deterministic replay before evolution. Scripted competence is the regression floor. The success criterion is an English-ish inspector sentence (“refused because the grove is sacred and he saw his brother die there”). Thoughts, doctrines, lineage, and caste summaries are first-class; raw weights stay in developer mode.
- Packets are data-only. Reader evaluation is off.
- Roles are bound at assignment time. A body does not switch hunter and hauler mid-life in v1.
- Different ontologies by rank (unit, leader, overmind). See docs/architecture/ranks.md. The schema card is the unit ontology.
- Networks output ranks, not actions: desire intensities, target priorities, stance, willingness to spend, preference among legally generated plans. The classical planner proposes; the mind ranks. See docs/architecture/ontology.md.
- DF-style legibility glue (needs vs values vs facets, short thoughts to long memories to rare core change, stress/focus) sits inside belief and desire objects. It does not require new packet kinds. See docs/architecture/ontology.md.
- Pinned names for belief, desire, order, intention, plan, genome, and capability-request are in docs/architecture/agent-schema.md.
- Implementable bindings for those names are in docs/architecture/schema-spec.md.
- The supervisor process that owns the worker rings is specified in docs/architecture/daemon.md.
- The worker map copy and the in-worker debug log are specified in docs/architecture/map-copy.md and docs/architecture/debug-log.md. Neither crosses the supervisor ring.

## Constraints

- C++ is authoritative for existence, versions, legality, path, LOS, firing, hunger, and inventories. Lisp beliefs are not sim facts. Lisp never emits a waypoint, path node, friend/foe tag, or firing solution.
- Networks emit scores and declared parameters only (desire intensities, target priorities, stance, willingness to spend, preference among 3–8 legally generated plans). They do not emit coordinates, paths, entity ids outside the candidate set, friend/foe tags, firing solutions, new desire kinds, new step kinds, or topology mutations. The classical planner proposes; the mind ranks.
- The player never issues waypoints. Player verbs are push-desire, set-constraint, inspect, and flag-notable. Orders are want-shaped pressure.
- A living agent's topology is never rewritten. Weights may nudge on eligible connections only.
- Culture may insert beliefs and emit suggestion-level standing bias. It never writes topology.
- First contact keys on `target_kind`, the designation seen, not the instance. The watcher stays the subject.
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
- [rejected] Scaling one BDI schema to every rank.
- [rejected] A network that invents walking or emits a path.

## Open

- Numeric k coefficients in commitment cost. Tune when agents flap or stonewall.
- Starting bound on network adjustment, near ±0.4, is a start not a law.
- MAP-Elites archive axes (behavioral descriptors), deferred until three viable styles exist.
- Wire encoding: s-expression versus a tighter binary, decided at the contract milestone.

## Interfaces and invariants

- Envelope: schema version, sim-tick, seq, agent id, world-version, agent-version, expiry. A delta names its base version; a missing base forces a full snapshot.
- Capability request: affordance id, arguments, preconditions, constraints, expiry, resume token. C++ validates; it does not accept Lisp beliefs as facts.
- Order reply: accepted, deferred, rejected, or failed, with a reason.
- Reject reasons include stale version, target invalidated, no route, constraint violation, capability unavailable, expired.
- Plan state that must survive the process boundary: cursor, revision, bindings, retry count, resume token (intention stack position).
- Genome write path: fitness sample, then offline pass (QD archive update), then next spawn or succession. No other writer.
- Inspector must be able to state the winning desire, the order or culture source, and the confidence of the belief that justified the step. The success criterion is a readable sentence, not a weight dump.

## Out of scope

- Overmind campaign control, until the twenty-unit slice explains itself.
- Civilization scale, religion, and tech trees beyond the unlock door.
- MAP-Elites as a player-facing museum.
- Retraining veterans in place.
- Evolving general programs.
