# agent

For AI agents, running, training, and the system C/C++ <--> Lisp agent plane

Lanes:

- `main` is the integration branch.
- `code` is the working branch and the source of truth.
- `docs` is what the web UI reads. Overwrite it from `main`. A new file that exists only on `docs` can be added to `main` and then to `code`. Do not merge `docs` back.
