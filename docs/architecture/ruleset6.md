# Ruleset 6 (agent readout)

Readout contract lives in agent/rulesets/ruleset6/.
One readout (sparse MAP6) per instantiated caste (caste.id).
On startup issues system-channel belief-map request; success is logged to agent_log.
Merges per-actor viewports (publisher tag = actor_id) into the single readout.
Lisp queries the readout; no rendering.
In-memory only; never flushed by the agent.
Display name used for paths is the persisted column written at load time.
