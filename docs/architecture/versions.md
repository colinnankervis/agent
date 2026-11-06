# World-version and agent-version (agent)

Companion to protocol `docs/architecture/versions.md`.
Companion log columns: historian `docs/architecture/versions.md`.

## Lisp

- Stop using `generation` as the world-version stand-in.
- Copy `world_version` and `agent_version` from the latest view onto
  the request record.
- On a RESULT, if its versions are older than the ones stored in
  `*outstanding*`, treat it as stale and ignore it.
- The existing generation check / request-full stub stays for the
  snapshot publish counter. It is not a substitute for these versions.

## agent_log

The worker logger copies `world_version` and `agent_version` from the
published view into the new nullable columns on `agent_log`.
Keep the existing `generation` column. The calling thread copies the
values; the logger thread still never reads the view.

## Done

- The harvest loop still completes.
- Destroying the deer still rebinds; a stale RESULT is ignored.
- Think rows in `agent_log` contain `world_version` and `agent_version`.
