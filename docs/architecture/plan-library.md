# Plan library

Concrete format for plans in the online BDI cycle. Companion to terminology-alignment.md and context.md.

A plan is a rule of the form:

```
triggering-event : context-condition ← body
```

- **triggering-event**: the event that makes this plan relevant (perception update, order arrival, capability RESULT/REJECT, world event, internal subgoal).
- **context-condition**: applicability test against the belief base (must hold for the plan to be a candidate).
- **body**: sequence of steps. Primitive steps emit a capability-request. Composite steps post an internal event that may trigger further plans (HTN-style expansion).

Plans are authored per caste and stored in the plan library. The online cycle performs option generation by matching the selected event against triggering events and evaluating context conditions. Ranking nets then score the applicable plans (option selection / reconsideration).

No invented step kinds. C++ executes capabilities. Lisp never emits waypoints, paths, friend/foe tags, or firing solutions.

## Example: harvest/deposit (worker caste)

The current harvest regression floor is already a single plan. In library form:

```
+harvest-opportunity
  : context (and (belief (hungry ?self))
                 (belief (visible ?source deer))
                 (belief (visible ?store hall)))
  ← locate-source
    request-travel
    acquire
    request-return
    deposit
    evaluate-goal
```

- `locate-source` binds `?source` from the current view.
- `request-travel` / `request-return` emit capability-request `move-to`.
- `acquire` emits `harvest`.
- `deposit` emits `deposit`.
- `evaluate-goal` tests whether the intention is satisfied; if not, posts an internal event that can re-trigger the plan.

The intention stack holds the current plan + cursor. Resume-token encodes plan-id + revision + cursor so RESULT/REJECT can resume the correct intention step.

## Example: leader task assignment

```
+order-received
  : context (and (belief (order ?goal ?constraints))
                 (belief (compulsion directive))
                 (belief (unit-available ?unit)))
  ← select-unit
    emit-directive
    monitor-outcome
```

- `select-unit` chooses among available bodies (ranking or classical).
- `emit-directive` posts a desire/order event to the chosen unit.
- `monitor-outcome` waits for RESULT or a timeout event.

This is still an authored plan; the ranking nets decide whether this plan is preferred over alternatives (e.g., a “wait for more information” plan).

## HTN recipes (de Silva 2017)

Hierarchical Task Network recipes plug in as composite plan bodies. A high-level plan can expand into a sequence of subgoals that themselves match further plans:

```
+feed-hall
  : context (belief (hall-needs-food))
  ← post-event(+harvest-opportunity)
    post-event(+haul-opportunity)
    post-event(+deposit-opportunity)
```

The online cycle treats the posted events normally: option generation, ranking, intention update. No separate HTN planner is required in v1; the plan library + event queue already supports hierarchical expansion. Later offline evolution may emit additional plan-library fragments, but the interpreter remains the same.

## Relation to regression floor

The harvest.lisp script is the first concrete plan. Future scripts load additional plans into the library. Context conditions and ranking nets are the only points that need to become dynamic; the plan rule form stays fixed.

See terminology-alignment.md for the full online control cycle and ontology.md for belief/desire/intention records.
