# Evolution

Companion to `ontology.md`, `ranks.md`, and `context.md`. This note records the separation of mind, culture, and genome, the three clocks, the near-term startup path that keeps MySQL out of the game loop, the future homoiconic step, and the agenthost's role as the offline evolution orchestrator.

## Separation

- **Mind** travels with the body (this life, this roster entry, this set of beliefs and desires). It dies with the body.
- **Culture** lives with the hall (depersonalized facts and standing-bias suggestions that outlast any single body).
- **Genome** is the inherited wiring — the species-level description of a caste: its input alphabet, its desire heads, its allowed mutations, and sketch templates. Castes are species, not costumes.

Each caste has its own genome family, own input alphabet, own desire heads, own allowed mutations. Shared culture genome only. Cross-caste crossover is rare and mostly cultural.

## Three clocks

From `context.md`: sim-tick is law. Cognition is about 2 Hz for units plus coalesced wakes. Mind dies with the body. Culture is the hall’s common sense written at debrief. Genome changes only offline for the next spawn or succession. Event-triggered rites, not heartbeat evolution. Living topology frozen.

| Clock   | Timescale      | Where modified                        | What changes                              |
|---------|----------------|---------------------------------------|-------------------------------------------|
| Mind    | ~2 Hz + wakes  | Inside the running Lisp script        | Weights on eligible connections           |
| Culture | Debrief / event| Agenthost evolution thread            | Depersonalized facts & standing biases    |
| Genome  | Offline, next spawn | Agenthost evolution thread       | Input alphabet, desire heads, mutations, new scripts |

The sim never waits. A late mind keeps the last valid action.

### Genome clock (slowest, offline)

The agenthost is the natural orchestrator. It already supervises the workers, owns the rings, and can send load commands. A dedicated evolution thread (or process) inside the agenthost:

- collects fitness samples (task, survival, efficiency, compliance, etc.) after events or generation boundaries,
- runs the NEAT-style complexification and innovation tracking offline,
- modifies the genome’s input alphabet, desire heads, allowed mutations, and sketch templates,
- distinguishes new castes from old ones,
- when a new capability script is identified, writes it to a file (or generates the s-expression) and instructs the appropriate worker to load it,
- thereafter, newly spawned entities of that caste are controlled by the new script under the existing C-layer roster.

Nothing on the live tick path is rewritten. The living topology stays frozen; only the next body or the next leader receives the updated genome. This is the “genome write path: fitness sample, then offline pass, then next spawn or succession” invariant from `context.md`.

Player interaction is limited to the already-defined verbs (push-desire, set-constraint, inspect, flag-notable). Flagging a notable event can mark it as eligible for the next offline pass. The inspector narrates lineage and caste summaries. A later tool over a user-owned genome store can browse and select genomes, but that stays outside the live loop.

### Culture clock (medium, hall)

Culture is written at debrief. A new unit spawns with a fresh mind and inherits the current culture; it then runs on the active genome/caste script.

The same evolution thread on the agenthost manages the hall:

- after battles or notable events it scans the logs,
- extracts depersonalized facts,
- stores them as culture-beliefs (source = culture, with confidence and valid-until),
- emits standing-bias suggestions that later minds can see.

Ideas can expire (`valid-until` already exists; stale is not false). The store need not grow without bound; the thread can prune by expiry, confidence, or a fixed budget per hall. It lives in the agenthost evolution thread because that thread already sees the event stream and is offline with respect to the simulation tick.

### Mind clock (fastest, this life)

Weight modification happens inside Lisp on the shortest timescale:

- after each step or debrief the script applies a TD-style nudge or eligibility update to the weights on eligible connections,
- this is ordinary parameter change, not structural change and not homoiconicity,
- the living topology is never rewritten; only weights on already-eligible connections move,
- the network still only emits ranks; the classical planner proposes, the mind ranks.

All of this stays inside the caste script already running for that body. No agenthost involvement is required on the mind clock.

## Near-term path (no code generation)

Scripts are capability implementations (`soldier.lisp`, `craftsman.lisp`, `leader.lisp`, …). A genome (or caste tag) selects which script to load.

When the agenthost (or a worker) sees a previously unknown genome/caste, it inserts the mapping and sends a load command for the corresponding script. The first time a body of that caste appears, the script is loaded if it is not already present; subsequent bodies of the same caste become additional roster entries under the already-running script. The script pilots many minds of the same kind; it does not need a new thread or a new TCP connection per body.

This keeps MySQL out of the loop entirely. The only persistent data is the family key and, if desired, a static list of known caste→script mappings in a text file read at host start. Everything else (which bodies exist, which scripts are loaded, which `actor_id`s are live) is runtime state owned by the simulation and the worker C-layer.

The path is compatible with Phase 1 multi-script work and with the concurrent-family-TCP model. The missing pieces are local to the agent side:

1. the ability to load more than one script per worker, and
2. a roster + spawn/death event path.

Neither requires `actor_id`s in the database.

## Future step (homoiconicity)

Lisp's homoiconicity means a program is just a data structure that the language can read, rewrite, compile, and load at runtime. That turns the genome from a passive selector of a pre-written script into something that can produce cognitive machinery.

### Near-term (already sketched)

A caste/genome tag maps to an existing file. The first body of that caste causes the agenthost or worker to load the file; later bodies simply join its roster. No code generation yet.

### Natural future step

Evolution changes the genome. Because the genome is data and Lisp code is also data, an evolution step can emit a new or specialized script instead of (or in addition to) merely choosing among fixed ones.

Concretely:

1. A body dies or a generation boundary is reached. The simulation (or the agenthost evolution process) produces a new genome description — altered desire heads, a modified input alphabet, new allowed mutations, changed sketch templates, etc.
2. That description is handed to a Lisp function that treats it as a specification. The function walks the genome and constructs an s-expression that is a complete, loadable script (or a set of sketch definitions, a specialized think function, a new desire catalog, …).
3. The constructed s-expression is compiled and loaded off-tick (`compile-off-tick` / `load-off-tick` already exist and are serialized). The result is a fresh capability script that has never existed as a source file.
4. The first subsequent body that carries the new genome causes the worker to load this generated script exactly as it would have loaded a hand-written one. Later bodies of the same lineage become ordinary roster entries under it.
5. The old script can be dropped when its last body dies, or kept if the lineage still needs it.

Nothing in the wire, the TCP demux, the roster, or the C-layer body simulation has to change. The only new piece is a genome-to-s-expression translator that runs on the Lisp side (or in a side process that writes a temporary script the worker then loads). The mind still travels with the body, culture still lives with the hall, and the genome is now able to rewrite the code that implements the mind.

## Persistence outside the game loop

While MySQL must stay out of the simulation loop, the hall of heroes (depersonalized facts and standing biases) and the species (caste genomes: input alphabet, desire heads, allowed mutations, sketch templates) are small tagged strings. They can live in a database schema separate from any game instance, owned by a user. Players can then take agents they have evolved and use them in later games, or pit them against others.

Minds start fresh on every spawn and do not need to be stored. A simple PHP interface can browse genomes and cultures and select them for a new caste or hall. This remains future work; the near-term path above does not require it.

See the historian repository for the event-log requirements that make the culture and genome clocks possible.
