# Evolution

Companion to `ontology.md` and `ranks.md`. This note records the separation of mind, culture, and genome, the near-term startup path that keeps MySQL out of the game loop, and the future step that Lisp's homoiconicity makes natural.

## Separation

- **Mind** travels with the body (this life, this roster entry, this set of beliefs and desires).
- **Culture** lives with the hall (depersonalized facts and standing-bias suggestions that outlast any single body).
- **Genome** is the inherited wiring — the species-level description of a caste: its input alphabet, its desire heads, its allowed mutations. Castes are species, not costumes.

Each caste has its own genome family, own input alphabet, own desire heads, own allowed mutations. Shared culture genome only. Cross-caste crossover is rare and mostly cultural.

## Near-term path (no code generation)

Scripts are capability implementations (`soldier.lisp`, `craftsman.lisp`, `leader.lisp`, …). A genome (or caste tag) selects which script to load.

When the agenthost (or a worker) sees a previously unknown genome/caste, it inserts the mapping and sends a load command for the corresponding script. The first time a body of that caste appears, the script is loaded if it is not already present; subsequent bodies of the same caste become additional roster entries under the already-running script. The script pilots many minds of the same kind; it does not need a new thread or a new TCP connection per body.

This keeps MySQL out of the loop entirely. The only persistent data is the family key and, if desired, a static list of known caste→script mappings in a text file read at host start. Everything else (which bodies exist, which scripts are loaded, which `actor_id`s are live) is runtime state owned by the simulation and the worker C-layer.

The path is compatible with Phase 1 multi-script work and with the concurrent-family-TCP model (each agentworker opens its own connection using the shared family key; communication accepts multiple concurrent logins and routes by `actor_id`). The missing pieces are local to the agent side:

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

1. A body dies or a generation boundary is reached. The simulation (or a dedicated evolution process) produces a new genome description — altered desire heads, a modified input alphabet, new allowed mutations, changed sketch templates, etc.
2. That description is handed to a Lisp function that treats it as a specification. The function walks the genome and constructs an s-expression that is a complete, loadable script (or a set of sketch definitions, a specialized think function, a new desire catalog, …).
3. The constructed s-expression is compiled and loaded off-tick (`compile-off-tick` / `load-off-tick` already exist and are serialized). The result is a fresh capability script that has never existed as a source file.
4. The first subsequent body that carries the new genome causes the worker to load this generated script exactly as it would have loaded a hand-written one. Later bodies of the same lineage become ordinary roster entries under it.
5. The old script can be dropped when its last body dies, or kept if the lineage still needs it.

Nothing in the wire, the TCP demux, the roster, or the C-layer body simulation has to change. The only new piece is a genome-to-s-expression translator that runs on the Lisp side (or in a side process that writes a temporary script the worker then loads). The mind still travels with the body, culture still lives with the hall, and the genome is now able to rewrite the code that implements the mind.

Evolution no longer merely selects among fixed cognitive programs; it can write new ones, and the existing “load on first appearance, then share the script” mechanism absorbs them without further ceremony.

## Evolution process and persistence

The agenthost is the natural place for a dedicated evolution process. It has access to the wire thread and can send simple commands to activate Lisp functions — in this case to instruct Lisp to call an alien that writes out a genome.

While MySQL must stay out of the simulation loop, depersonalized facts, standing-bias suggestions, input alphabets, desire heads, and allowed mutations can live in a database schema separate from any game instance, owned by a user. A simple PHP interface can then browse genomes and select them for a new caste.

This remains future work. The near-term path above does not require it.
