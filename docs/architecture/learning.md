# Future learning (agent)

Notes so the reasoning from the wire work is not lost.
Not implemented. Points at docs/architecture/schema-spec.md for the
BDI record shapes. Vocabulary is standardized in docs/architecture/terminology-alignment.md.

## Three stores

| store | where it runs | when it writes | survives death? |
|-------|----------------|----------------|-----------------|
| mind (online belief base + intentions + lifetime weights) | worker (Lisp) | lifetime, quiet cadence | no |
| culture (shared beliefs / team mental attitudes) | agenthost | event-triggered from logs | yes |
| genome (QD archive of elites that emit ranking nets) | agenthost | academy / succession / next-spawn | yes |

Mind is the TD update, the belief base, and the intention stacks. Culture is shared doctrines, plans, and maps (beliefs with source culture). Genome is the Quality-Diversity archive of caste elites that emit ranking-net scripts via the emission pipeline. The worker owns the fast loop. The agenthost owns the two slower loops because it can see every worker's logs and decides what the next spawn receives.

## Semantic precondition / constraint evaluation

Next small increment on the capability-request. A tiny vocabulary
(:agent-alive, :inventory-contains, :avoid) with predicates at apply
time. Reject with precondition-failed or constraint-violation.
Structural checks already exist. Semantic checks are deferred until a
policy sends real preconditions. Context conditions in the plan library
are the corresponding online applicability tests.

## BDI records

Belief base, desires/goals, intentions as in schema-spec.md and terminology-alignment.md. The puppet's cursor becomes an intention (stack of partially executed plans). Inspectable slice renders them as sentences via the message host inspect envelope.

## Evolution / complexification

Lives in the agenthost as the Quality-Diversity archive process. Offline or shadow. Never mutates a live agent's topology mid-action. Pulls fitness rows from agent_log and simulation_log, asks a worker for weights (control opcode or alien buffer), runs the pass (variation, behavioral-descriptor placement, elite insertion), pushes the new elite for the next spawn via the emission pipeline. No shared memory with simulation. Agenthost may run on a different host from the core_daemons.
