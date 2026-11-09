# Supervisor daemon

Two C programs. `agenthost` is one administrative supervisor per game. Its sources live in `agenthost/`, including `agenthost/agenthost.c`. `agentworker` is one SBCL image per worker, and the C layer that owns the view lives in that same process. Its sources live in `agentworker/`. Neither is C++. `agenthost` does not link SBCL and does not link a ruleset. The parent is `gamed`.

## Goal

When the master's `agent` role is `yes`, `start-agent` posix_spawns one host for a catalog `config_name` that is a line in `agent.conf`. The host reads that game's worker list, owns the rings, and spawns one `agentworker` per entry. The host does not open the view socket, does not hold the map, and does not call the ruleset. The worker logs in, keeps the view, and runs the image. Lisp calls C. Lisp does not touch the socket or MySQL.

## Decisions

- The master is the service. This repository does not background the host. The host sets `PR_SET_PDEATHSIG` to `SIGTERM` in its own main and exits if `getppid` is already 1. The worker does the same toward the host. Spawn attributes reset `SIGHUP`, `SIGTERM`, `SIGINT`, and `SIGCHLD` to `SIG_DFL` in the child and give the child an empty signal mask. The worker blocks `SIGTERM` and `SIGINT` on its other threads. One thread accepts those two and exits the process, so the host's `SIGTERM` is reapable while a log insert is still inside the client. The host then `waitpid`s that exit. If the process is still there, the host sends `SIGKILL` and waits again.
- One control thread in the host takes `SIGHUP`, `SIGTERM`, `SIGINT`, and `SIGCHLD` from a `signalfd` opened `SFD_NONBLOCK|SFD_CLOEXEC`. `SIGPIPE` is `SIG_IGN`. Handlers do not call `malloc`, `printf`, `plane_stop`, or a database client.
- `SIGTERM` and `SIGINT` on the host stop every worker and the host exits. The master's stop of a host it spawned waits 10 seconds on `CLOCK_MONOTONIC`, then sends `SIGKILL`, then waits 2 seconds. That shutdown sets `agent_state` to `stopped` for those hosts. It does not mark another master's agents stopped.
- `SIGHUP` does not re-exec. The host's `SIGHUP` destroys its plane, rereads `agenthost.conf`, and opens a new plane. The host pid stays. A bad `agenthost.conf` on that reload logs and leaves the worker list empty. `restart-agent` is the frame that sends this `SIGHUP`. The master's own `SIGHUP` replaces pairs and does not signal a plane host.
- `SIGCHLD` stays delivered on the host. One thread loops `waitpid(-1, WNOHANG)` until `ECHILD`. An unexpected worker exit respawns with backoff from 1 second, doubling to 30 seconds. An exit requested by stop or reload is not respawned. An unexpected host exit is not respawned. The master sets `agent_state` to `failed` and writes a stderr line.
- The master passes the host `PATH`, `SBCL_HOME`, `AGENT_LISP_CORE`, and `AGENT_LISP_WORKER`. The host passes each worker `PATH` and `SBCL_HOME`. A flag on the host overrides the variable, then the file beside the executable, then the compiled default. Secrets stay in files.
- The master writes `core.operator_audit`. Startup is action `supervise`, target `master.conf`. A host start or stop is action `start-host` or `stop-host`, target the config name, outcome `ok`, `spawn-failed`, or `kill`. The plane host does not write that table. The host uses `agent.cnf` for `agent_log` when a database name is known.
- Game names match `^[A-Za-z][A-Za-z0-9_]{0,31}$`. `agent.conf` is one name per line, at most 64. `#` starts a comment. A bad line rejects the file. A missing agent directory fails that start. The master does not create the directory for the spawn and does not retry it.
- The host's working directory is `/home/gamed/<gamename>/agent/`, set with `posix_spawn_file_actions_addchdir_np`. It checks that `getcwd` ends in `/<gamename>/agent`.
- `agenthost.conf` keys are `database`, `pool` (1..8, default 2), `think-hz` (1..10, default 2), `workers`, `slots`, and `worker agent|family <name>`. An unknown key, a repeated name, or a bad token logs the path and exits 1 before any worker is spawned. A worker identity may contain a hyphen (`deer-01`). A game name and a database name may not. A database name matches `[A-Za-z0-9_]`. At most 16 worker processes are spawned.
- Phase-1 capacity is `workers <n>` and `slots <n>`, both set or both absent. `workers` is 1..16 and `slots` is 1..8. A value outside that range is rejected. The host starts `worker1` through `workerN`. Each process starts with that many empty slots, and `threads` and `connections` both equal the slot count. No script is named in the file. GM `load` installs one. The selector is then the script file `scripts/<selector>.lisp` and the key `<selector>.key`. The same selector may repeat. A `worker <name> slot0 ...` line and a `limits` line are rejected. An empty slot is not loaded at boot, so the worker reaches the GM-ready state with every slot empty. A successful clear forgets that slot's selector, so a later respawn does not load a script the GM unloaded. A script that was still loaded when the process died is loaded again. `pool` still sizes only legacy workers.
- The host listens for GM commands on TCP. `control-port` is required, 1..65535. `control-bind` is an IPv4 address, default `127.0.0.1`. `control-peer` is an IPv4 address, up to 8, and is required when the bind address is not the loopback. A connection from `127.0.0.1` is always accepted. Any other peer must be listed. The bytes on that connection are `proto_gm_admin` and `proto_gm_reply`. The host writes `PLANE_OP_LOAD` and `PLANE_OP_CLEAR` on the worker ring. `SIGHUP` can change the peer list. The bound address and port stay until the process starts again. Communication dials the `agent-control=host:port` line in the game config. That line is how a game master on another machine reaches this listener.
- When `database` is absent, the host looks up `SELECT database_name FROM catalog WHERE game_name = ? OR config_name = ? LIMIT 1` against database `core`. Lookup failure skips inserts and still spawns. The worker receives `--database` as a name, not a password.
- The host control thread is the only ring publisher and the only ring consumer. After a worker is ready it sends `PLANE_OP_START` once (`a` is 2 or 3, `name` is the identity), then `PLANE_OP_THINK` at `think-hz`. A think whose `name` is not all NUL makes the host exit 1. The map and the decisions do not travel on the ring.
- Ingress CPU is `(1+i) % ncpu`. Pool CPU is the next CPU. Backoff is per worker slot. Image ready does not reset it. A `PLANE_OP_START` reply with status 0 resets it to 1 second. A death before that reply keeps the doubled delay. Status 1 (script missing) leaves the worker up and does not respawn it.
- `lisp-main` is the only ingress. It pumps the ring. `PLANE_OP_START` is not posted to the pool. The serve loop calls `agent_layer_on_start`, waits for HELLO, resolves the script, then calls `agent_lisp_handle_start_impl`, which loads the script. Thinks that arrive before that load finishes stay in the ring. A duplicate START is ignored. Login failure exits the worker so the host can respawn.
- `PLANE_OP_LOAD` (3) and `PLANE_OP_CLEAR` (4) are also handled on lisp-main and are not posted to the pool. A phase-1 worker receives LOAD and CLEAR and never receives START. A legacy worker receives START and never receives LOAD or CLEAR. LOAD is `a` = slot, `b` = caste_id, `name` = selector. CLEAR is `a` = slot. The reply `a` echoes the slot. LOAD status: 0 logged in and loaded, 1 missing file or the load signaled, 2 login failed or HELLO timed out, 3 bad slot, duplicate slot, or over the limit. CLEAR status: 0 cleared, 3 bad slot. Status 1 or 2 leaves the process up and does not respawn it. A second LOAD while the slot still has a selector returns 3. CLEAR then LOAD may use the same selector or a different one. Before CLEAR forgets the slot it writes `clear slot <n> <selector> ready` or `not-ready`. An empty selector is `-`. A ready slot is unloaded by funcall of `*slot-clear*` when the script set it. The pre-created socket thread parks and waits for the next LOAD. It is not replaced. One connection is still one thread. Each connection has its own fd, key, view buffer, echo ring, and command queue. An unexpected close of the only connection still exits the process. With more than one connection that close parks the thread and the process stays up.
- `initialize_lisp` unregisters the calling pthread on return. One alien callable, `agent_lisp_enter_impl`, stays entered for the whole ingress loop. Later alien calls from that loop run on a live Lisp thread. Socket and logger threads are created before the image, block every signal, and do not call Lisp.
- Single-agent script binding: `SELECT id, config_name FROM agent WHERE agent_name = ?`. `config_name` selects `scripts/<selector>.lisp`. Family binding: `SELECT id FROM family WHERE family_name = ?`, then `SELECT id, caste FROM family_actor WHERE family_id = ? ORDER BY id`. The caste selects the script. More than one row stores the map, writes `demux deferred` to stderr, and loads the first script. The socket is not fanned out. The path search is the worker's cwd `scripts/<selector>.lisp`, then `scripts/` beside `agent.core`. A selector may contain a hyphen and may not contain a slash or a dot. No database uses the identity as the selector. A row id that does not match HELLO does not fall back. A missing file answers status 1 and the worker stays up.
- The account id on HELLO is the command actor id. An agent row id is that account minus `PROTO_AGENT_ACTOR_BASE`. A family row id is that account minus `PROTO_FAMILY_ACTOR_BASE`.

## Constraints

- The host does not own the view socket, the map buffers, or the C layer.
- A C thread that SBCL did not create does not allocate a Lisp object or call into the image.
- `SBCL_HOME` is the linkable runtime that saved `agent.core`. The distro `sbcl` cannot load that core. An existing `SBCL_HOME` is left alone (`setenv` with overwrite 0).
- The worker reads `/home/gamed/<gamename>/agent/<agent_or_family>.key`, mode 0400, written by the master. Three lines: `key=` and 64 lowercase hex digits, `host=`, `port=`. The key is wiped after the login frame is sent. It is not copied into the image and it is not placed in the environment.
- The master's reap budget for a plane host is 10 seconds, then `SIGKILL`, then 2 seconds. An init stop timeout of 15 or 20 seconds stays longer than that.

## Rejected

- [rejected] Double-fork after children exist. The original parent exits and `PDEATHSIG` kills the images.
- [rejected] Re-exec on `SIGHUP`. The pid stays, so `PDEATHSIG` does not fire, and mapped rings disappear under the workers.
- [rejected] Ignoring `SIGCHLD`. Linux then discards the status, and a crash cannot be told from a requested shutdown.
- [rejected] Two waiters calling `waitpid`. One steals the status and the other thinks the child is still alive.
- [rejected] Forking a supervisor to make an agent, or forking a live SBCL image.
- [rejected] Publishing on a ring from a socket thread or from the logger thread.
- [rejected] Passing the daemon's entire environ to a child.
- [rejected] Redirecting stdout and stderr to `/dev/null` in `--daemon` when `/var/log/gamed` is a directory.

## Interfaces

- Host argv: `agenthost --game NAME --cnf PATH --core PATH --worker PATH --game-root PATH [--prove-clear N]`. Unknown flag or missing value exits 2. The working directory is set by the parent. `--core` and `--worker` override `AGENT_LISP_CORE` and `AGENT_LISP_WORKER`. `--prove-clear 0` is a fixture flag. After slot 0's first LOAD returns 0, and before any THINK, the host sends CLEAR for slot 0 and then LOAD again. It is not a configuration key and the master does not pass it.
- Worker argv: `agentworker --index N --fd 3 --core PATH --pool N --cpu N --pool-cpu N [--connections N --slots N] [--cnf PATH --game NAME --database NAME]`. `--fd` is 3. A missing required flag exits 2. `--connections` defaults to 1. `--slots` defaults to the connection count. Either flag marks the process phase-1, so it waits for LOAD rather than START. Values outside 1..8, or slots greater than connections, exit 2.
- Rings: `plane_try_send` / `plane_try_recv` only from the host control thread.
- Samples: `config/etc-gamed/agent.conf`, `config/etc-gamed/agent.cnf`, and `config/game-agent/agenthost.conf`. The master is started from the server repository. The build does not install the samples.

## Logging

The master points each host's stderr at `/var/log/gamed/agent.<gamename>.log` when that directory exists and the master's stderr is not a terminal. A pipe is not a terminal, so the host still gets that file. The worker inherits the host's stderr. A foreground master whose stderr is a terminal leaves the host on that terminal.

Each line from these two programs starts with the local time and the program name: `host` or `worker`. The stamp is `%Y-%m-%d %H:%M:%S`. `flockfile` keeps one line whole. Lisp `format` to `*error-output*` and the SBCL runtime are not prefixed. A database row does not include the stamp.

Game-instance rows go to `<database>.agent_log`. Columns are `sim_tick`, `generation`, `event_kind`, `agent_id`, `action`, `command`, `target`, `target_kind`, `comment`, `outcome`, and `created_at`. A host row uses `agent_id` NULL, `sim_tick` 0, `generation` 0, `command` NULL, `target_kind` NULL, and `comment` NULL. `event_kind` `host` is action `start`, `stop`, or `reload`, with the game name in `target` and `ok` or `failed` in `outcome`. `event_kind` `worker` is action `spawn`, `ready`, `reap`, or `fail`, with the worker name in `target` and `target_kind` NULL. `outcome` is `ok` or the status text. The stderr line is kind, action, target, and outcome. A full host ring prints `agent_log dropped` once and does not insert `log_drop`. The worker's own logger is `docs/architecture/debug-log.md`.

## Launchers

`gamed` is the service. Its samples live in the master repository, `config/start-up/`. The environment it passes to the host is `PATH`, `SBCL_HOME`, `AGENT_LISP_CORE`, and `AGENT_LISP_WORKER`. The names the launcher exports are `AGENT_HOST`, `AGENT_WORKER`, `AGENT_CORE`, `AGENT_CNF`, `AGENT_CONFIG`, and `SBCL_HOME`. The sample account is `sim`. That account has to be able to read the `.key` files.

## Game login

The worker's C layer logs in. The host does not open the socket and does not read the key. The master spawns the host. `host=` and `port=` in the key file are the communication daemon: `core.hosts.address` for the catalog pair host, and the published port.

The login frame is magic `LGN1` plus 32 raw key bytes. The 64 hex digits in the key file are those raw bytes. Communication hashes the bytes on the wire. The file is not the stored hash. The type is `PROTO_LOGIN_KEY` (1) for a player, `PROTO_LOGIN_AGENT` (2) for one agent, or `PROTO_LOGIN_AGENT_FAMILY` (3) for one family. The same lisp worker sends type 2 for an agent key and type 3 for a family key. An all-zero key is refused. A refused login writes one stderr line and the worker exits 1. The line does not include the key.

The decided connection model is in `phase2a-family-protocol.md` and `phase2b-worker-demux.md`. One worker, one TCP connection per slot, at most the compiled slot count (8). Type 2 is the only live login of that agent key. Type 3 is one of many logins of that family key, and `caste_id` picks the connection. Each connection has a system frame and a roster of the `actor_id`s for that `caste_id`, which may be empty. This cut does not do that. Phase-1 load forces type 2. A family login still loads the `family_actor` rows below and does not fan the socket by `actor_id`.

HELLO is 104 bytes. The worker accepts `PROTO_ACCOUNT_AGENT` (4) when `account_id` is at least `PROTO_AGENT_ACTOR_BASE` and below `PROTO_PLAYER_OBJECT_BASE`, or `PROTO_ACCOUNT_FAMILY` (5) when `account_id` is at least `PROTO_FAMILY_ACTOR_BASE` and below `PROTO_AGENT_ACTOR_BASE`. `expires_unix` is 0. Token bytes and the reserved fields are zero. `game_id` is not 0. The worker does not write `~/.game.d`. A closed socket before HELLO is a refusal. Login failure exits the worker. The hello wait is 30 seconds.

The counted name is the display name, at most 32 bytes. A player name comes from `player_profile.display_name`. A missing row, or a blank name, leaves the HELLO name empty. An agent name comes from `agent_profile.agent_name`, or from `agent.agent_name` when that profile row is missing. Changing the profile name does not rename the key file. A family name is `family_name`. The 32-byte display name is not copied into the 20-byte say name.

`spawn_location` is optional text, `x:<int> y:<int>`, at most 64 bytes. Communication writes it once, on that session's `proto_enter`, before the ENTER slot is visible. An empty or unusable string leaves the length 0, and the simulation uses its existing first enterable cell. Login still succeeds.

`family_actor` is one row per caste, not per live unit. `actor_base` is a template id, at least 1. `actor_name` and `caste` are identifiers. `singleton` is 0 or 1. One caste and one actor name per family. Communication loads the rows, ordered by id, at most 16, into its own process. More than 16 denies the login and writes no connection row. The roster is not spawned and is not written into the control region. The worker stores the caste map and loads one script. Fanning the socket out by `actor_id` is not done in this cut.

After HELLO the same socket speaks the view frames. The snapshot frame's `nbytes` is the 40-byte header. Cells and objects follow, capped at `PROTO_VIEW_MAX_CELLS` (256) and `PROTO_VIEW_MAX_OBJECTS` (128). The linked ruleset's `read_tail` consumes what follows the objects. A separate `PROTO_VIEW_ACTIONS` frame carries the action ids, capped at `PROTO_VIEW_MAX_ACTIONS` (64). `PROTO_VIEW_RESULT` and say are notes. `PROTO_VIEW_HINT` is read and not published. A `MORE` piece is held until the following snapshot with the same generation completes. `fits` runs on the combined view, then the socket publishes. A bad magic, a bad version, a short frame, or a reject other than `NOT_ALLOWED` closes the socket and the worker exits 1 when HELLO already succeeded. Heartbeats go out every 60 seconds after HELLO. A move does not refresh that deadline. The framework writes `actor_id` from HELLO and `seq` 0. The ruleset fills `action_id`, `x`, `y`, and `target_id`.

## Components the C layer reads

Living agents carry two components together. Halls, stores, terrain, loose items, deer, and corpses do not. A version-5 entity with neither component still loads. `OBJ5` stays version 5.

Vitals are health, thirst, and hunger, each 0 through 100, stored as four bytes with a reserved byte. A new body starts at health 100, thirst 0, and hunger 0. No ruleset reads or writes those values. The published object is 40 bytes. `agent_mark` is 1 when both components are present. The three vital bytes and `actor_id` follow. A mark of 0 forces those fields to 0. The C layer reads them from its own object in the snapshot. It does not simulate decay. The cognitive schema's hunger desire is a different name and is not this byte.

Identity is the kind (player, agent, or family), `family_id`, caste, and `actor_id`. Kind, caste, and `family_id` stay off the wire object. `actor_id` on that object is the hook for a later multi-entity frame. This cut does not fan the frame out.

`release_actor` is the death hook. It frees the actor id in the simulation's account table, strips both components, and appends `PROTO_RESULT_RELEASED`. The body that remains is a non-agent. Position, designation, name, and inventory stay. Nothing in a tick calls the hook yet. The test is the caller. Communication forwards the result and does not close the socket and does not delete the row. The C layer consumes the release when a later cut sends it.

## Out of scope

- The cognitive model, BDI, genomes, plan sketches, and evolution.
- A capability-request packet on the wire. The worker sends `proto_action`.
- Fanning one family socket out by `actor_id`.
- A third map buffer, a query path back into the image, and a live view reconnect.
- Installing the samples and writing historian grants.
- `dlopen`, a second ruleset id, and hot reload.
