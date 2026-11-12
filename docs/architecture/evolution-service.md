# Evolution service

Companion to `evolution.md`. Much later than Phases 1–3.

## Placement

One evolution thread per caste, started with the agenthost. It has access to the wire ring and can write opcodes to the workers. There is no family.

## Inputs

Fitness samples and notable events are culled from the game logs (`agent_log` and `simulation_log`). The historian `evolution-log.md` lists the fields required.

## Outputs

- Updated genome descriptions (input alphabet, desire heads, allowed mutations, sketch templates).
- When a new capability script is identified, it is written to a file (or generated) and an opcode is sent to the appropriate worker to load it.
- Culture facts and standing biases written at debrief.

## Mapping

Initially caste→script mapping is static (declared in `agenthost.conf` or a companion file). Once evolution generates genomes and writes scripts, mapping becomes pure runtime discovery: the first body of a new caste triggers the load.

## Constraints

Living topology is never rewritten. Genome changes apply only to the next spawn or succession. The thread is offline with respect to the simulation tick.

See `evolution.md` for the three-clock ownership and the homoiconic future step.
