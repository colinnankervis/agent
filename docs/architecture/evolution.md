# Evolution

Companion to `ontology.md`, `ranks.md`, and `context.md`. This note records the separation of mind, culture, and genome, the three clocks, the near-term startup path that keeps MySQL out of the game loop, the future homoiconic step, and the agenthost's role as the offline evolution orchestrator. Vocabulary is standardized in docs/architecture/terminology-alignment.md.

## Separation

- **Mind** travels with the body (this life, this roster entry, this set of beliefs and desires / intentions). It dies with the body.
- **Culture** lives with the hall (depersonalized facts and standing-bias suggestions that outlast any single body; shared beliefs).
- **Genome** is the inherited wiring — the species-level description of a caste (an elite in the Quality-Diversity archive): its input alphabet, its desire heads, its allowed mutations, and plan-library templates. Castes are species, not costumes.

Each caste has its own genome family, own input alphabet, own desire heads, own allowed mutations. Shared culture genome only. Cross-caste crossover is rare and mostly cultural.

## Three clocks

From `context.md`: sim-tick is law. Cognition is about 2 Hz for units plus coalesced wakes. Mind dies with the body. Culture is the hall’s common sense written at debrief. Genome (elite) changes only offline for the next spawn or succession. Event-triggered rites, not heartbeat evolution. Living topology frozen.

| Clock   | Timescale      | Where modified                        | What changes                              |
|---------|----------------|---------------------------------------|-------------------------------------------|
| Mind    | ~2 Hz + wakes  | Inside the running Lisp script        | Weights on eligible connections           |
| Culture | Debrief / event| Agenthost evolution thread            | Depersonalized facts & standing biases (shared beliefs) |
| Genome  | Offline, next spawn | Agenthost evolution thread (QD archive) | Input alphabet, desire heads, mutations, emitted ranking-net scripts |

The sim never waits. A late mind keeps the last valid action.

### Genome clock (slowest, offline) — Quality-Diversity archive

The agenthost is the natural orchestrator. It already supervises the workers, owns the rings, and can send load commands. A dedicated evolution thread (or process) inside the agenthost maintains a Quality-Diversity archive of caste elites:

- collects fitness samples (task, survival, efficiency, compliance, etc.) after events or generation boundaries,
- computes behavioral descriptors (risk tolerance, culture weight, plan-family preference, commitment stubbornness, etc.) from ranking-net probes or shadow-decode traces,
- runs variation (ES, mutation, or complexification) offline to propose new candidates,
- inserts into the archive if the cell is empty or the fitness is better (explore/exploit modes as in ME-ES),
- when a new elite is identified, runs the emission pipeline to write a Lisp script defining the desire-score nets (and optionally plan-library fragments),
- thereafter, newly spawned entities of that caste (install on next-spawn or succession) are controlled by the new script under the existing C-layer roster.

Nothing on the live tick path is rewritten. The living topology stays frozen; only the next body or the next leader receives the updated elite. This is the “genome write path: fitness sample, then offline pass, then next spawn or succession” invariant from `context.md`.

Player interaction is limited to the already-defined verbs (push-desire, set-constraint, inspect, flag-notable). Flagging a notable event can mark it as eligible for the next offline pass. The inspector narrates lineage and caste summaries. A later tool over a user-owned genome store can browse and select elites, but that stays outside the live loop.

### Culture clock (medium, hall)

Culture is written at debrief. A new unit spawns with a fresh mind and inherits the current culture; it then runs on the active elite script.

The same evolution thread on the agenthost manages the hall:

- after battles or notable events it scans the logs,
- extracts depersonalized facts,
- stores them as culture-beliefs (source = culture, with confidence and valid-until),
- emits standing-bias suggestions that later minds can see (readable by context conditions and ranking nets).

Ideas can expire (`valid-until` already exists; stale is not false). The store need not grow without bound; the thread can prune by expiry, confidence, or a fixed budget per hall. It lives in the agenthost evolution thread because that thread already sees the event stream and is offline with respect to the simulation tick.

### Mind clock (fastest, this life)

Weight modification happens inside Lisp on the shortest timescale:

- after each step or debrief the script applies a TD-style nudge or eligibility update to the weights on eligible connections,
- this is ordinary parameter change, not structural change and not homoiconicity,
- the living topology is never rewritten; only weights on already-eligible connections move,
- the network still only emits ranks; the classical planner proposes, the mind ranks.

All of this stays inside the caste script already running for that body. No agenthost involvement is required on the mind clock.

## Near-term path (no code generation)

Scripts are capability implementations (`soldier.lisp`, `craftsman.lisp`, `leader.lisp`, …). An elite (or caste tag) selects which script to load.

The agenthost loads an elite when a GM command, or later the evolution task, asks it to. That is a speciation event. It inserts a `caste` row for that agent and a `worker_slot` row, then loads the script onto one connection. The script starts with zero bodies. A later unit birth joins the roster of the caste that is already running. It does not load another script and it does not open another connection. The script pilots the units of that caste.

MySQL holds the caste rows and the slot grid. It does not hold unit `actor_id`s or the live roster. Those stay in the ECS and the worker. The path is `phase2b-worker-demux.md`.

The path is compatible with Phase 1 multi-script work. One agent key may hold many connections, one per loaded caste. The missing pieces are local to the agent side:

1. the ability to load more than one script per worker, and
2. a roster + spawn/death event path.

Neither requires `actor_id`s in the database.

## Future step (homoiconicity) — Emission pipeline

Lisp's homoiconicity means a program is just a data structure that the language can read, rewrite, compile, and load at runtime. That turns the genome from a passive selector of a pre-written script into something that can produce cognitive machinery (the emission pipeline).

### Near-term (already sketched)

A caste/elite tag maps to an existing file. The first body of that caste causes the agenthost or worker to load the file; later bodies simply join its roster. No code generation yet.

### Natural future step

Evolution changes the elite. Because the elite is data and Lisp code is also data, an evolution step can emit a new or specialized script instead of (or in addition to) merely choosing among fixed ones.

Concretely:

1. A body dies or a generation boundary is reached. The simulation (or the agenthost evolution process) produces a new elite description — altered desire heads, a modified input alphabet, new allowed mutations, changed plan-library templates, etc. Behavioral descriptors place it in the archive.
2. That description is handed to a Lisp function that treats it as a specification. The function walks the elite and constructs an s-expression that is a complete, loadable script (or a set of plan definitions, a specialized ranking function, a new desire catalog, …).
3. The constructed s-expression is compiled and loaded off-tick (`compile-off-tick` / `load-off-tick` already exist and are serialized). The result is a fresh capability script that has never existed as a source file.
4. The first subsequent body that carries the new elite causes the worker to load this generated script exactly as it would have loaded a hand-written one. Later bodies of the same lineage become ordinary roster entries under it.
5. The old script can be dropped when its last body dies, or kept if the lineage still needs it.

Nothing in the wire, the TCP demux, the roster, or the C-layer body simulation has to change. The only new piece is a genome-to-s-expression translator that runs on the Lisp side (or in a side process that writes a temporary script the worker then loads). The mind still travels with the body, culture still lives with the hall, and the genome (elite) is now able to rewrite the code that implements the ranking nets.

## Persistence outside the game loop

While MySQL must stay out in the simulation loop, the hall of heroes (depersonalized facts and standing biases) and the species (caste elites: input alphabet, desire heads, allowed mutations, plan-library templates) are small tagged strings. They can live in a database schema separate from any game instance, owned by a user. Players can then take agents they have evolved and use them in later games, or pit them against others.

Minds start fresh on every spawn and do not need to be stored. A simple PHP interface can browse elites and cultures and select them for a new caste or hall. This remains future work; the near-term path above does not require it.

See the historian repository for the event-log requirements that make the culture and genome clocks possible.
