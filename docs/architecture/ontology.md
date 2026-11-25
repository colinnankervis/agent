# Ontology

The hierarchical ontology and the constraints that make the folk feel alive. This file expands the decisions in context.md. The unit records remain those in schema-spec.md. No new packet kinds. Vocabulary is standardized in docs/architecture/terminology-alignment.md.

## Belief base, desires/goals, intentions

- **Belief base**: subject/predicate records with confidence, source, valid-until, and world-version. Stale is not false. Contradictions may coexist; queries resolve by source, confidence, and recency. Culture-facts are beliefs with source culture.
- **Desires / goals**: Events selected for achievement but not yet committed. Desire catalogs are authored per caste and appear as plan-library entries. Ranking nets score them during option generation.
- **Intentions**: Stacks of partially executed plans (current plan + cursor). An intention is a committed desire plus minimum hold and termination clauses. Commitment hysteresis uses cost K.

Context conditions are the applicability tests against the belief base that determine which plans from the plan library are candidates for a given event. They are explicit in the plan rule form: triggering-event : context-condition ← body.

## Castes as species

Each caste is its own species: own genome family (elite in the QD archive), own input alphabet, own desire heads. Shared culture genome only. Cross-caste crossover is rare and mostly cultural. Promotion is phenotype: a surviving body can be re-instantiated as a leader mind from a leader lineage plus memory of that body. v1 remains one genome per caste; per-desire species pools are deferred. A body does not switch hunter and hauler mid-life.

## Networks output ranks, not actions

Networks emit desire intensities, target priorities, stance, willingness to spend, and preference among 3–8 legally generated plans. The classical planner (or the authored plan walker) proposes; the mind ranks. This keeps the net from inventing walking and gives the inspector something quotable. They do not emit coordinates, paths, entity ids outside the candidate set, friend/foe tags, firing solutions, new desire kinds, new step kinds, or topology mutations. Ranking nets serve as the option-selection and intention-reconsideration function in the online control cycle.

## DF glue (legibility)

Needs versus values versus facets. Short thoughts become long memories become rare core change. Preferences are opinion-tree leaves. Stress and focus are the things that make a correct order fail. These sit inside existing belief and desire objects; they do not require new packet kinds. They make the thought log the primary interface.

The success criterion is an English-ish inspector sentence (“refused because the grove is sacred and he saw his brother die there”). Thoughts, doctrines, lineage, and caste summaries are first-class. Raw weights stay in developer mode.

## Why it feels alive

Orders are wants (events that may become desires). Minds can disobey for a reason you can read. Evolution happens only when history happened. The player injects or weights desires into a mind that already wants things of its own. That is the leash. The inspector can narrate. If a network is inventing walking, if the player can issue a waypoint, if a living topology changes, if the inspector cannot narrate, or if evolution runs on the battle that just happened, the design has left the wall.

See docs/architecture/ranks.md for the rank-specific ontologies and docs/architecture/context.md for the three clocks and three stores.
