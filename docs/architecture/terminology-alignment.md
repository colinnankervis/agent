# Terminology Alignment

Single source of truth for the vocabulary used across architecture documents.

This document aligns the system with standard BDI literature (AgentSpeak / PRS) for the online agent and with Quality-Diversity (MAP-Elites) literature for the offline evolutionary layer. All other architecture documents should use these terms and point here rather than redefining them.

Frozen design invariants remain unchanged: three clocks (sim-tick authoritative, cog-tick event/cadence, offline evolution), classical competence proposes and mind ranks, genome changes only on next-spawn / succession after offline evaluation, packets are data-only, inspector produces legible sentences, etc.

## Online BDI / AgentSpeak vocabulary

The running agent (Lisp judgment plane) follows a standard BDI control cycle. Plan-sketches are plan rules; the ranking nets are the option-selection / intention-reconsideration function.

| Standard term              | Meaning in this system |
|----------------------------|------------------------|
| Belief base                | Subject/predicate records (with confidence, source, valid-until, world-version). |
| Event queue                | New arrivals: perception updates, order arrivals, capability RESULT/REJECT, world events. |
| Plan library               | Authored plan-sketches. Each is a plan rule: `triggering-event : context-condition ← body`. |
| Intention                  | Stack of partially executed plans (current sketch + cursor). |
| Desire / goal              | Event selected for achievement but not yet committed to an intention. |
| Context condition          | Applicability test against the belief base. |
| Ranking / arbitration      | Desire-score nets + commitment cost K. Option selection and reconsideration. |
| Order                      | External event that may be adopted as a desire (subject to compulsion level: suggestion / directive / command). |

### Online control cycle

1. Perceive / update beliefs (fold perception and RESULT/REJECT; generate events).
2. Select an event from the event queue.
3. Option generation: find plans whose triggering event unifies and whose context condition holds.
4. Ranking / arbitration: desire-score nets score applicable plans (and reconsider existing intentions).
5. Intention update: push chosen plan onto an intention stack, or suspend/drop.
6. Execute one step of the selected intention: advance cursor; emit capability-request (with resume-token) for primitives, or post internal event for subgoals.

Hard interrupts and expiry bypass commitment hysteresis. The online cycle never mutates topology.

## Offline Quality-Diversity vocabulary

The evolutionary layer is a side process that maintains a Quality-Diversity archive of caste genomes. It emits Lisp scripts that define desire-score nets (and optionally plan-library fragments). Installation happens only on next-spawn or succession.

| Standard term              | Meaning in this system |
|----------------------------|------------------------|
| Behavioral descriptor (BD) | Low-dimensional vector characterizing a ranking style (risk tolerance, culture weight, plan-family preference, commitment stubbornness, etc.). |
| Behavioral map / archive   | Collection of elites, one per cell defined by BD bins. |
| Elite                      | Highest-fitness caste genome for a given BD cell. |
| Fitness                    | Multiobjective performance measured on replays (two-stage: cheap shadow-decode filter, then checkpoint re-sim for finalists). |
| Emitter / variation        | How new candidates are generated (ES, mutation, complexification). |
| Emission pipeline          | Homoiconic write-out of a loadable Lisp script defining the ranking nets. |
| Install                    | Load of an elite script into an agent on next-spawn or succession. |

The online BDI interpreter sees only ordinary ranking functions and a plan library. Culture (shared beliefs / team mental attitudes) is readable by context conditions and ranking nets; it can be updated continuously or in the same offline pass.

## Mapping from prior ad-hoc names

- plan-sketch → plan (in the plan library)
- sketch + cursor → intention (stack of partially executed plans)
- desire catalog / ranking network (as whole mechanism) → ranking / arbitration (desire-score nets)
- genome / caste genome → elite in the QD archive
- offline evolution / side evolution → Quality-Diversity archive + emission pipeline

## What stays outside the cycles

- Genome ports and desire-score nets are produced by the offline QD process and installed only at spawn/succession.
- Structural evolution is offline / shadow on replays; never mutate a live agent's topology mid-action.
- Classical AI (pathfinding, locomotion, capability execution) remains in the C++ simulation; the Lisp plane ranks and commits.
- Inspector produces readable sentences over beliefs, current intention, and adoption reasons; raw graphs are optional.

## Key references

- Rao & Georgeff (1995) — BDI theory to practice.
- de Silva et al. (2006, 2017) — hierarchical planning and HTN guidance for BDI.
- Meneguzzi & de Silva (2015) — survey of planning in BDI.
- Colas et al. (2020) — Scaling MAP-Elites to Deep Neuroevolution (ME-ES).

All subsequent architecture documents should use the terms defined here.
