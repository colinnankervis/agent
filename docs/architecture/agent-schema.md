# Agent schema card

Names pinned from docs/architecture/context.md. Not a new design. A type or unit not decided there is [open]. No objects, desires, or message kinds are added.

The records below are the unit ontology. Leader and overmind reuse the envelope and resume token but carry their own belief predicates and order vocabulary. See docs/architecture/ranks.md and docs/architecture/ontology.md.

Envelope fields below are the packet fields named in that record. They ride on capability-request. intention-commit is named there and is not specified here.

## belief

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| subject | [open] | [open] | Lisp, from perception; culture, as a culture-fact | Lisp cognition; inspector |
| predicate | [open] | [open] | Lisp, from perception; culture, as a culture-fact | Lisp cognition; inspector |
| confidence | [open] | [open] | Lisp; culture on insert | Lisp cognition; inspector |
| source | [open]; culture is a decided source value | [open] | Lisp; culture | Lisp cognition; inspector |
| valid-until | [open] | sim-tick | Lisp; culture on insert | Lisp cognition; inspector |
| world-version | [open] | [open] | C++ supplies the version; Lisp records it | Lisp cognition; C++ does not treat the belief as fact |

Stale is not false. Contradictory beliefs may coexist. Queries resolve by source, confidence, and recency. A culture-fact is a belief with source culture. Suggestion writes order-pressure; that pressure is not a separate object. DF-style needs, facets, or values are annotations, not new objects.

## desire

Catalog kinds, authored, not fields: preserve-self, satisfy-hunger, hunt-food, return-food, explore, assist-friendly, report-discovery, recover; hauler swaps hunt-food/return-food for collect-food, deliver-food, report-blockage. comply-with-order is an authority term, not a goal.

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| kind | one of the catalog names above | [open] | author; not the network; not evolution in v1 | Lisp arbitration; inspector |
| base | [open] | [open] | author / Lisp | Lisp arbitration; inspector |
| urgency | [open] | [open] | Lisp | Lisp arbitration; inspector |
| authority | [open] | [open] | Lisp, from an order | Lisp arbitration; inspector |
| network-adjustment | [open]; starts near ±0.4 | [open] | lifetime weight nudge on eligible connections; not a live topology write | Lisp arbitration |
| risk | [open] | [open] | Lisp | Lisp arbitration; inspector |

Score is base + urgency + authority + network-adjustment − risk. Hard violations are disqualified before scoring. Networks output ranks (intensities, priorities, stance, willingness, preference among legally generated sketches), not actions.

## order

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| goal | [open] | [open] | player via push-desire; leader; culture as suggestion-level standing bias | recipient Lisp; inspector |
| constraints | [open] | [open] | player via set-constraint; leader; culture as standing bias | recipient Lisp; C++ validates on a capability request; inspector |
| rationale | [open] | [open] | issuer | recipient Lisp; inspector |
| permissions | [open] | [open] | issuer | recipient Lisp; inspector |
| success | [open] | [open] | issuer | recipient Lisp; inspector |
| failure | [open] | [open] | issuer | recipient Lisp; inspector |
| deadline | [open] | sim-tick | issuer | recipient Lisp; inspector |
| compulsion | suggestion, directive, or command | [open] | issuer; player may not write command | recipient Lisp; inspector |

Reply status, not a new message kind: accepted, deferred, rejected, or failed, with a reason. Command is survival or leader emergency only. Orders are want-shaped pressure.

## intention

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| desire | committed desire kind | [open] | Lisp arbitration | Lisp; inspector |
| sketch-id | registered plan-sketch name | [open] | Lisp | Lisp; C++ as a reference on a request; inspector |
| cursor | [open] | [open] | Lisp | Lisp; inspector |
| minimum-hold | [open] | sim-tick | Lisp | Lisp arbitration |
| termination-clauses | [open] | [open] | Lisp | Lisp; inspector |
| K | commitment cost; coefficients [open] | [open] | Lisp | Lisp arbitration; inspector |
| margin | [open] | [open] | Lisp | Lisp arbitration |

Switch only if the challenger beats current score plus K plus margin. Guards skip K. A reject kills the step, not the intention.

## plan-sketch

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| sketch-id | registered template name | [open] | author | Lisp; inspector |
| cursor | [open] | [open] | Lisp | Lisp; inspector |
| revision | [open] | [open] | Lisp | Lisp |
| bindings | [open] | [open] | Lisp; may rebind | Lisp |
| retry-count | [open] | count | Lisp | Lisp |
| resume-token | [open] | [open] | Lisp on request; C++ echoes it | Lisp; C++ |
| tail | unexecuted steps of the same template | [open] | Lisp may replace the tail; may not invent a step kind | Lisp |

Each step is one capability request. C++ executes. Persisted across the process boundary: cursor, revision, bindings, retry-count, resume-token. Lisp never emits a waypoint or path.

## genome

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| caste | hunter or hauler in v1 | [open] | offline pass, then next spawn or succession | spawn; inspector |
| desire-port | score port for a catalog kind | [open] | offline pass only | Lisp eval; inspector |
| candidate-port | score port | [open] | offline pass only | Lisp eval; inspector |
| sketch-port | score port for a registered sketch | [open] | offline pass only | Lisp eval; inspector |
| param-port | declared parameter port | [open] | offline pass only; lifetime nudge may change an eligible weight, not the port | Lisp eval; inspector |
| innovation | tagged by the event that made it legal | [open] | offline pass | inspector |
| guard | authored; typed interpreter | [open] | author | Lisp, before scoring; inspector |
| eligible-unwired | node not yet connected | [open] | unlock event registers it; epoch may add at most one connection | offline pass |

After a battle the genome record is not rewritten; only a fitness sample is queued. No other writer. A living topology is never rewritten. Each caste is its own species. Networks output ranks on these ports, not actions.

## capability-request

| name | type | unit | who may write | who may read |
|---|---|---|---|---|
| schema-version | [open] | [open] | Lisp | C++ |
| sim-tick | [open] | sim-tick | C++ clock; Lisp copies | C++ |
| seq | [open] | [open] | Lisp | C++ |
| agent-id | [open] | [open] | Lisp | C++ |
| world-version | [open] | [open] | Lisp copies the C++ version | C++ |
| agent-version | [open] | [open] | Lisp copies the C++ version | C++ |
| expiry | [open] | sim-tick | Lisp | C++ |
| affordance-id | registered capability | [open] | Lisp | C++ |
| arguments | [open]; no path, coordinate, or entity outside the candidate set | [open] | Lisp | C++ |
| preconditions | [open] | [open] | Lisp | C++ |
| constraints | [open] | [open] | Lisp, from the intention or order | C++ |
| resume-token | [open] | [open] | Lisp | C++ echoes on ack or reject |

C++ validates. It does not accept Lisp beliefs as facts. Data-only; reader evaluation is off. Reject reasons already named: stale version, target invalidated, no route, constraint violation, capability unavailable, expired.
