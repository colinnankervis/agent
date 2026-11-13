# Future learning (agent)

Notes so the reasoning from the wire work is not lost.
Not implemented. Points at docs/architecture/schema-spec.md for the
BDI record shapes.

## Three stores

| store | where it runs | when it writes | survives death? |
|-------|----------------|----------------|-----------------|
| mind | worker (Lisp) | lifetime, quiet cadence | no |
| culture | agenthost | event-triggered from logs | yes |
| genome | agenthost | academy / succession / next-spawn | yes |

Mind is the TD update and the belief store. Culture is shared doctrines,
plans, and maps. Genome is caste structure. The worker owns the fast
loop. The agenthost owns the two slower loops because it can see every
worker's logs and decides what the next spawn receives.

## Semantic precondition / constraint evaluation

Next small increment on the capability-request. A tiny vocabulary
(:agent-alive, :inventory-contains, :avoid) with predicates at apply
time. Reject with precondition-failed or constraint-violation.
Structural checks already exist. Semantic checks are deferred until a
policy sends real preconditions.

## BDI records

Belief, desire, intention as in schema-spec.md. The puppet's cursor
becomes an intention. Inspectable slice renders them as sentences via
the message host inspect envelope.

## Evolution / complexification

Lives in the agenthost. Offline or shadow. Never mutates a live agent's
topology mid-action. Pulls fitness rows from agent_log and simulation_log,
asks a worker for weights (control opcode or alien buffer), runs the
pass, pushes the new genome for the next spawn. No shared memory with
simulation. Agenthost may run on a different host from the core_daemons.
