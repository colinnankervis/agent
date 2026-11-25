# Quality-Diversity archive

Offline evolutionary layer that produces caste elites. Companion to terminology-alignment.md, evolution.md, and context.md.

The genome clock maintains a Quality-Diversity (QD) archive of elites. Each elite is a caste genome that, via the emission pipeline, becomes a loadable Lisp script defining desire-score nets (and optionally plan-library fragments). Installation occurs only on next-spawn or succession. Living topology is never mutated.

Reference: Colas et al. (2020) Scaling MAP-Elites to Deep Neuroevolution (ME-ES). Explore and exploit modes map directly onto the offline pass.

## Behavioral descriptors (per caste)

Behavioral descriptors are low-dimensional vectors computed from ranking-net probes or shadow-decode traces. They place a candidate in the archive. Example dimensions (normalized [0,1]):

### Worker / soldier

1. **Risk tolerance** — average score assigned to high-risk desires vs. low-risk ones on a fixed probe set of belief states.
2. **Culture weight** — magnitude of score shift when culture facts are present vs. absent.
3. **Plan-family preference** — relative ranking of plan families (harvest-heavy, combat-heavy, exploratory).
4. **Commitment stubbornness** — inverse of reconsideration frequency under standard belief perturbations (or average K-modulated stickiness).

### Leader

1. **Directive aggressiveness** — how readily the ranking prefers plans that emit directives.
2. **Joint-intention preference** — preference for plans that coordinate multiple units.
3. **Culture-doctrine consistency** — alignment of emitted standing bias with existing culture beliefs.
4. **Monitoring patience** — willingness to wait for outcomes before re-ranking.

### Overmind (future)

Coarser descriptors over campaign-level plan preferences and culture updates. Deferred until the unit/leader slice is legible.

Descriptors are computed offline. The online BDI interpreter never sees the archive; it only sees the emitted ranking functions and plan library.

## Archive layout

- One archive per caste (species).
- Cells defined by discretized behavioral-descriptor bins.
- Each cell stores at most one elite (highest fitness).
- Fitness is the multiobjective vector from context.md (task, survival, efficiency, appropriate compliance, compute, withheld-replay generalization). Selection is Pareto or species share; a scalarization may be used for cell occupancy.
- Empty cells are filled by explore-mode variation; occupied cells are improved by exploit-mode variation (ME-ES style).

## Emission pipeline

1. Offline pass produces or updates an elite (parameters + structural notes + behavioral descriptor).
2. Homoiconic writer produces a Lisp script that defines the desire-score nets (and any new plan-library entries) for that caste.
3. Script is written to a loadable location (or compiled off-tick).
4. On next-spawn or succession the agentworker loads the script. The new agent sees ordinary ranking functions and a plan library.
5. Old script may be dropped when its last body dies.

Nothing on the live tick path changes. Resume-tokens, capability-requests, and inspector sentences continue to work unchanged.

## History-event trigger

An offline pass is event-triggered (battle, season, win/loss, tech unlock, first contact), not continuous. Flag-notable or debrief can mark a history event as eligible. The agenthost evolution thread:

- collects fitness samples and traces,
- computes behavioral descriptors,
- runs variation (explore or exploit),
- updates the archive,
- emits a new script only if an elite changes.

Culture (shared beliefs) may be updated in the same pass or continuously; it remains readable by context conditions and ranking nets.

## Relation to online cycle

The online six-step cycle (terminology-alignment.md) never consults the archive. Ranking nets are simply the functions emitted by the current elite. Genome ports and desire-score nets are produced offline and installed only at spawn/succession.

See evolution.md for the three-clock separation and the near-term (no code generation) path that already supports loading caste scripts.
