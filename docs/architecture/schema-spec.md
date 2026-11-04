# Schema spec

Implementable companion to docs/architecture/agent-schema.md. Names come from docs/architecture/context.md. This file binds those names for the contract milestone. It does not add objects, desire kinds, or message kinds.

The records below are the unit ontology. Leader and overmind reuse the envelope and resume token but carry their own belief predicates and order vocabulary. See docs/architecture/ranks.md and docs/architecture/ontology.md.

Wire encoding remains [open]: s-expression or a tighter binary. Examples are s-expressions. Reader evaluation is off. Data only.

Times are sim-ticks. Confidence is a real in [0,1]. A missing value is absent, not zero.

## Envelope

Every packet carries:

| name | type | unit | writer | reader |
|---|---|---|---|---|
| schema-version | integer | revision | sender | receiver |
| sim-tick | integer | sim-tick | C++ clock; Lisp copies | both |
| seq | integer | count | sender | receiver |
| agent-id | symbol | id | sender | receiver |
| world-version | integer | revision | C++ | both |
| agent-version | integer | revision | C++ | both |
| expiry | integer | sim-tick | sender | receiver |

A delta names base-world-version. If Lisp lacks that base, it requests a full snapshot and does not apply the delta.

Illegal: executable forms; a packet with no expiry; Lisp inventing a world-version.

## belief

| name | type | unit | writer | reader |
|---|---|---|---|---|
| subject | symbol | id | Lisp from perception; culture on insert | Lisp; inspector |
| predicate | symbol | id | Lisp from perception; culture on insert | Lisp; inspector |
| confidence | real in [0,1] | confidence | Lisp; culture on insert | Lisp; inspector |
| source | perception, report, inference, culture, or order | tag | writer of the belief | Lisp; inspector |
| valid-until | integer | sim-tick | Lisp; culture on insert | Lisp; inspector |
| world-version | integer | revision | C++ supplies; Lisp records | Lisp; inspector |

```lisp
(:belief
 :subject deer-12
 :predicate contains-food
 :confidence 0.82
 :source perception
 :valid-until 19020
 :world-version 99501)
```

Stale is not false. Contradictory beliefs may coexist. A query resolves by source, then confidence, then recency. A culture-fact is this record with source culture. Suggestion writes order-pressure as a belief, not as a new object.

Illegal: treating a belief as a sim fact; deleting a contradiction on insert; encoding absence as zero. DF-style needs, facets, or values are annotations on this record, not new objects.

## desire

Kinds, authored: preserve-self, satisfy-hunger, hunt-food, return-food, explore, assist-friendly, report-discovery, recover. Hauler swaps hunt-food and return-food for collect-food, deliver-food, report-blockage. comply-with-order is an authority term, not a kind.

| name | type | unit | writer | reader |
|---|---|---|---|---|
| kind | one catalog symbol | tag | author | Lisp; inspector |
| base | real | score | author | Lisp |
| urgency | real | score | Lisp | Lisp; inspector |
| authority | real | score | Lisp from an order | Lisp; inspector |
| network-adjustment | real, start near ±0.4 | score | lifetime nudge on an eligible weight | Lisp |
| risk | real | score | Lisp | Lisp; inspector |

Score is base + urgency + authority + network-adjustment − risk. A hard violation is disqualified before this sum. Coefficients of commitment cost K stay [open].

Networks output ranks (intensities, priorities, stance, willingness, preference among legally generated sketches), not actions. The classical planner proposes; the mind ranks.

Illegal: a network-created kind; a waived hard constraint; a waypoint inside a desire; a network emitting a coordinate, path, or new step kind.

## order

| name | type | unit | writer | reader |
|---|---|---|---|---|
| goal | symbolic outcome | tag | player via push-desire; leader; culture as standing bias | recipient Lisp; inspector |
| constraints | list of symbolic constraints | tag | player via set-constraint; leader; culture | recipient Lisp; C++ on a request |
| rationale | symbol | tag | issuer | recipient Lisp; inspector |
| permissions | list of symbols | tag | issuer | recipient Lisp |
| success | symbolic metric | tag | issuer | recipient Lisp; inspector |
| failure | symbolic metric | tag | issuer | recipient Lisp; inspector |
| deadline | integer | sim-tick | issuer | recipient Lisp |
| compulsion | suggestion, directive, or command | tag | issuer; player may not write command | recipient Lisp; inspector |

Reply status: accepted, deferred, rejected, or failed, with a reason. Command is survival or leader emergency only. Orders are want-shaped pressure that units may accept, defer, refuse, or abandon for a reason the inspector can quote.

Illegal: a path or waypoint in an order; player command; culture writing directive or command.

## intention

| name | type | unit | writer | reader |
|---|---|---|---|---|
| desire | catalog kind | tag | Lisp arbitration | Lisp; inspector |
| sketch-id | registered template name | tag | Lisp | Lisp; C++ as a reference |
| cursor | step name | tag | Lisp | Lisp; inspector |
| minimum-hold | integer | sim-tick | Lisp | Lisp |
| termination-clauses | list of symbols | tag | Lisp | Lisp; inspector |
| K | real; coefficients [open] | score | Lisp | Lisp; inspector |
| margin | real | score | Lisp | Lisp |

Switch only if the challenger beats the current score plus K plus margin. Guards skip K. A reject kills the step, not the intention.

Illegal: switching because a score twitched; a guard overruled by K or by the network.

## plan-sketch

| name | type | unit | writer | reader |
|---|---|---|---|---|
| sketch-id | registered template name | tag | author | Lisp; inspector |
| cursor | step name | tag | Lisp | Lisp; inspector |
| revision | integer | count | Lisp | Lisp |
| bindings | symbol to symbol | map | Lisp; may rebind | Lisp |
| retry-count | integer | count | Lisp | Lisp |
| resume-token | opaque token | token | Lisp; C++ echoes | Lisp; C++ |
| tail | unexecuted steps of the same template | steps | Lisp may replace | Lisp |

Persisted across the process boundary: cursor, revision, bindings, retry-count, resume-token. Resume re-enters policy around that record. It does not restore a stack.

Slice template:

```lisp
(:plan-sketch
 :sketch-id haul/gather-and-deliver
 :cursor locate-source
 :revision 1
 :bindings ((?store hall-01) (?source unbound) (?resource food))
 :steps
 ((:step locate-source :bind ?source :on-success request-travel)
  (:step request-travel :capability move-to :on-rejection rebind)
  (:step acquire :capability harvest :on-success request-return)
  (:step request-return :capability move-to)
  (:step deposit :capability deposit)
  (:step evaluate-goal :test intention-satisfied)))
```

Illegal: an invented step kind; a path inside a step; a serialized continuation.

## genome

| name | type | unit | writer | reader |
|---|---|---|---|---|
| caste | hunter or hauler | tag | offline pass, then next spawn or succession | spawn; inspector |
| desire-port | score port for a catalog kind | port | offline pass | Lisp eval; inspector |
| candidate-port | score port | port | offline pass | Lisp eval; inspector |
| sketch-port | score port for a registered sketch | port | offline pass | Lisp eval; inspector |
| param-port | declared parameter port | port | offline pass; a nudge may change an eligible weight, not the port | Lisp eval; inspector |
| innovation | event tag | tag | offline pass | inspector |
| guard | authored rule | rule | author | Lisp before scoring; inspector |
| eligible-unwired | node not yet connected | node | unlock registers it; epoch may add one connection | offline pass |

A battle queues a fitness sample. It does not rewrite the genome. Fitness axes already named: task, survival, efficiency, appropriate compliance, compute, withheld-replay generalization.

Each caste is its own species (own genome family, own input alphabet, own desire heads). Shared culture genome only. Cross-caste crossover rare and mostly cultural. Promotion is phenotype. v1 is one genome per caste.

Networks output ranks on the ports above, not actions. See docs/architecture/ontology.md.

Illegal: a live topology write; eval of a guard; a new desire kind on a port; a write other than fitness sample, then offline pass, then next spawn or succession; a network emitting a path or a new step kind.

## capability-request

The common outbound packet. intention-commit stays the rare outbound and is not expanded here.

| name | type | unit | writer | reader |
|---|---|---|---|---|
| schema-version | integer | revision | Lisp | C++ |
| sim-tick | integer | sim-tick | C++ clock; Lisp copies | C++ |
| seq | integer | count | Lisp | C++ |
| agent-id | symbol | id | Lisp | C++ |
| world-version | integer | revision | Lisp copies | C++ |
| agent-version | integer | revision | Lisp copies | C++ |
| expiry | integer | sim-tick | Lisp | C++ |
| affordance-id | registered capability | tag | Lisp | C++ |
| arguments | symbolic arguments | map | Lisp | C++ |
| preconditions | list of symbols | tag | Lisp | C++ |
| constraints | list of symbols | tag | Lisp from the intention or order | C++ |
| resume-token | opaque token | token | Lisp | C++ echoes |
| sketch-id | registered template name | tag | Lisp | C++ |
| cursor | step name | tag | Lisp | C++ |

```lisp
(:capability-request
 :schema-version 1
 :sim-tick 18422
 :seq 813
 :agent-id unit-07
 :world-version 99503
 :agent-version 4408
 :expiry 18430
 :affordance-id move-to
 :arguments (:target hall-01 :constraints ((:avoid burning-marsh)))
 :preconditions (:agent-alive :inventory-contains food)
 :constraints ((:avoid burning-marsh))
 :resume-token (:sketch haul/gather-and-deliver :revision 1 :cursor request-return)
 :sketch-id haul/gather-and-deliver
 :cursor request-return)
```

C++ validates version, expiry, affordance, preconditions, constraints, and arguments. Reject reasons already named: stale version, target invalidated, no route, constraint violation, capability unavailable, expired. C++ echoes the resume token.

Illegal: a path, coordinate, or entity outside the candidate set; a belief accepted as a fact; a request with no resume token; reader evaluation; Lisp inventing a step kind.
