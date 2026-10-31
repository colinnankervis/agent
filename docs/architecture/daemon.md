# Supervisor daemon

The long-lived parent of the Lisp workers. Today `lisp_plane_host` is a test driver: it starts two workers, publishes a burst, drains replies, and exits. This record is that process once it is the parent that stays up. It does not link SBCL.

## Goal

One C++ process owns the workers and the logger socket. It does not open the game socket and it does not log in. Workers are `lisp_worker` processes, one image each, reached only through the rings in `lisp_plane.h`. The sim never enters a worker. Game interaction lives in the worker's C layer. The control thread is the only publisher on a worker ring.

## Decisions

- The process that calls `posix_spawn` is the process that stays alive. Detach, `setsid`, `chdir`, and umask happen before `plane_start`. No fork after a worker exists.
- Workers are born with `PR_SET_PDEATHSIG` set to `SIGTERM`. Parent death delivers `SIGTERM` to every worker.
- `posix_spawn` starts a worker. The supervisor does not fork itself to make an agent. A live SBCL image is never forked.
- Init owns backgrounding. The program stays in the foreground under OpenRC, sysvinit, or systemd. `--daemon` is only for a shell launch.
- One control thread receives `SIGHUP`, `SIGTERM`, `SIGINT`, and `SIGCHLD` via `sigwait` or `signalfd`. Those signals are blocked with `pthread_sigmask` before socket threads exist. `plane_stop`, respawn, and log lines run after the control thread has left the signal path.
- `SIGPIPE` is `SIG_IGN` for the whole process. A closed socket returns `EPIPE`. The socket thread reconnects.
- `SIGTERM` and `SIGINT` are a clean shutdown: stop reading the game server, `plane_stop`, flush the daemon log, exit. A second `SIGTERM` during the wait takes the kill path `plane_stop` already has.
- `SIGHUP` restarts workers. It does not re-exec the daemon. A re-exec would drop mapped rings under live workers. The control thread marks the slot stopped, waits for that pid, rereads config, and `posix_spawn`s a new `lisp_worker`. Immediate exit backs off. A bad core is not a tight spawn loop.
- `SIGCHLD` stays delivered. The control thread loops `waitpid(-1, WNOHANG)` until no child is ready. One owner calls `waitpid`. An unexpected exit respawns that slot. An exit requested by `SIGTERM` or `SIGHUP` is reaped and not respawned.
- Spawn attributes reset `SIGHUP`, `SIGTERM`, `SIGINT`, and `SIGCHLD` to `SIG_DFL` in the child, and give the child an empty signal mask. The worker installs `PDEATHSIG` in its own main. Today `plane_start` passes a NULL attribute pointer; the daemon build does not.
- Every socket, log file, and memfd the daemon opens is `O_CLOEXEC`, except the memfd `plane_start` passes to that worker. Spawn file actions `dup2` it onto fd 3 (`PLANE_FD`) and close the original.
- The daemon builds the worker command line. Flags already accepted: `--index`, `--fd`, `--core`, `--pool`, `--cpu`, `--pool-cpu`. `--fd` is 3. A missing flag exits 2. If `getppid` is 1 at startup, the worker exits 1 before it boots the image.
- The child gets a short environment, not the daemon's environ. `AGENT_LISP_CORE`, `AGENT_LISP_WORKER`, `SBCL_HOME`, and a short `PATH` may cross. A flag overrides the variable. The variable overrides the file beside the executable, which overrides the compiled default. The `--core` passed to the worker is the resolved path.
- `chdir` to `/` or to a directory that is supposed to stay mounted. umask `027` or `022`. Drop root before the first spawn. `RLIMIT_NOFILE` covers two memfds per worker plus the sockets. Shutdown wait uses `CLOCK_MONOTONIC`.
- The supervisor's socket thread is the logger. It waits in `poll` and does not call `plane_try_send`. The control thread owns every ring. A second publisher gets `-3`. The game socket belongs to the worker's C layer.
- Logger socket connects before `plane_start` and closes after workers are reaped. A log failure retries on that thread and does not stall a ring publish. The in-worker logger stays inside the image. This socket is the supervisor's own log.
- Startup order: logger socket, then `plane_start`. The worker's C layer opens the game connection after the image is up. Shutdown stops the workers, runs `SIGTERM` through `plane_stop`, then closes the logger. `SIGHUP` keeps the logger up.
- A pid file with `flock` is for `--daemon` from a shell and for sysvinit. Write it after the process is the long-lived one. Remove it on the clean `SIGTERM` path. OpenRC's pidfile and systemd `Type=simple` cover the other launchers. Do not pass `--daemon` under `start-stop-daemon --background` or OpenRC `command_background`.
- Defaults for the daemon: 1 worker, pool 2, clamped to `PLANE_WORKERS_MAX` (16) and `PLANE_POOL_MAX` (8). The test driver stays the burst runner and still uses 2 workers.

## Constraints

- Socket threads do not enter a worker and do not publish on a ring.
- A handler does not call `plane_stop`, `malloc`, `printf`, or a database client. Those are not async-signal-safe.
- `SBCL_HOME` is the linkable runtime that saved `agent.core`. The distro `sbcl` cannot load that core. An existing `SBCL_HOME` is left alone when the worker boots.
- The worker's C layer reads `/home/gamed/<config_name>/agent/<agent_name>.key`, mode 0400. The file is three lines: `key=` and 64 lowercase hex digits of the raw 32 key bytes, `host=` the master's bind address, and `port=` the game's published port. The game keeps that port across stop and start. The C layer connects to that host and port on the LAN, decodes the key bytes, and sends `LGN1` type `PROTO_LOGIN_AGENT` (2). A family key is the same directory and the same three lines, named `<family_name>.key`, and the login type is `PROTO_LOGIN_AGENT_FAMILY` (3). Agent names and family names share that directory, so one name is one file. `agent.key_hash` authenticates an agent. `family.key_hash` authenticates a family. Both are SHA-256 of those bytes, 64 lowercase hex characters, no salt. `agent_profile` has no hash. After HELLO the same socket speaks the ordinary view frames: snapshot, actions, command, heartbeat, and say. The key is not copied into the Lisp image and is not placed in the worker environment. The supervisor does not read the file. A later options file may be `<agent_name>.conf` beside it. This cut does not create one. The in-worker logger's database password stays out of the Lisp image. The tables and the inert components are under Game login.
- The daemon's reap timeout is shorter than the init stop timeout (`TERM/15` or `TimeoutStopSec=20`), so the clean path finishes first.
- Init respawn of the daemon and the daemon's respawn of a worker are different events.

## Rejected

- [rejected] Double-fork after workers exist. The original parent exits and `PDEATHSIG` kills the images.
- [rejected] Re-exec of the daemon on `SIGHUP`. The pid stays, so `PDEATHSIG` does not fire, and mapped rings disappear under the workers.
- [rejected] Ignoring `SIGCHLD`. Linux then discards the status, and a crash cannot be told from a requested shutdown.
- [rejected] Two waiters calling `waitpid`. One steals the status and the other thinks the worker is still alive.
- [rejected] Forking the supervisor to make an agent, or forking a live SBCL image.
- [rejected] Publishing on a ring from a socket thread.
- [rejected] Passing the daemon's entire environ to every image.

## Interfaces

- Rings: `plane_try_send` / `plane_try_recv` only from the control thread. Full ring drops and returns. The wire continues.
- Worker argv: `lisp_worker --index N --fd 3 --core PATH --pool N --cpu N --pool-cpu N`.
- Daemon flags: `--foreground`, `--daemon`, `--pidfile`, `--workers`, `--pool`, `--core`, `--worker`, `--game`, `--log`, `--config`, `--user`. Unknown flag exits 2. A missing core or worker binary fails before any child is spawned.
- `--log` is a UNIX socket or `host:port` for the supervisor's logger. `--game` names the communication daemon the worker's C layer logs into. The supervisor does not open it. The key is the `.key` file, not this flag.
- `SIGHUP` rereads `--config`, then replaces workers.
- Launchers stay foreground: OpenRC `supervise-daemon`, sysvinit `start-stop-daemon --background`, systemd `Type=simple`. Environment file names are the same four: `AGENT_LISP_CORE`, `AGENT_LISP_WORKER`, `SBCL_HOME`, `PATH`.

## Host stderr

The master does not spawn this daemon. When the agent writes its own stderr log, the file is `/var/log/gamed/agent.<agent_id>.log`. `agent_id` is this agent. That matches the game daemons: the master uses `/var/log/gamed/master.<host_id>.log`, and each game pair uses `/var/log/gamed/simulation.<host_id>.<game_id>.log` and `/var/log/gamed/communication.<host_id>.<game_id>.log`. `host_id` comes from the master's topology file `/etc/gamed/master.conf`. `game_id` is the catalog id. The directory is created by root. A missing directory is the `/dev/null` fallback, and a terminal stays on the terminal. Stdout and stderr share the file so the log is the whole stream.

## Game login

The worker's C layer logs in. The supervisor does not open the socket, does not read the key, and is not spawned by the master.

The login frame is magic `LGN1` plus 32 raw key bytes. The type is `PROTO_LOGIN_KEY` (1) for a player, `PROTO_LOGIN_AGENT` (2) for one agent, or `PROTO_LOGIN_AGENT_FAMILY` (3) for one family. A family login is one socket. A single agent worker sends type 2. Type 3 waits until a family worker exists.

Communication reads MySQL once, on that login, and the simulation does not read these tables. MySQL is not in the game loop. Live population and the channel binding stay in the simulation and in the communication process.

HELLO is 104 bytes. The counted name is the display name, at most 32 bytes. A player name comes from `player_profile.display_name`. A missing row, or a blank name, leaves the HELLO name empty. An agent name comes from `agent_profile.agent_name`, or from `agent.agent_name` when that profile row is missing. Changing the profile name does not rename the key file. A family name is `family_name`. The 32-byte display name is not copied into the 20-byte say name.

`spawn_location` is optional text, `x:<int> y:<int>`, at most 64 bytes. Communication writes it once, on that session's `proto_enter`, before the ENTER slot is visible. An empty or unusable string leaves the length 0, and the simulation uses its existing first enterable cell. Login still succeeds.

`family_actor` is one row per caste, not per live unit. `actor_base` is a template id, at least 1. `actor_name` and `caste` are identifiers. `singleton` is 0 or 1. One caste and one actor name per family. Communication loads the rows, ordered by id, at most 16, into its own process. More than 16 denies the login and writes no connection row. The roster is not spawned and is not written into the control region. The one ENTER body uses the family session actor id and an empty caste. A later C layer is what fans those rows out.

## Components the C layer will read

Living agents carry two components together. Halls, stores, terrain, loose items, deer, and corpses do not. A version-5 entity with neither component still loads. `OBJ5` stays version 5.

Vitals are health, thirst, and hunger, each 0 through 100, stored as four bytes with a reserved byte. A new body starts at health 100, thirst 0, and hunger 0. No ruleset reads or writes those values. The published object is 40 bytes. `agent_mark` is 1 when both components are present. The three vital bytes and `actor_id` follow. A mark of 0 forces those fields to 0. The C layer reads them from its own object in the snapshot. It does not simulate decay. The cognitive schema's hunger desire is a different name and is not this byte.

Identity is the kind (player, agent, or family), `family_id`, caste, and `actor_id`. Kind, caste, and `family_id` stay off the wire object. `actor_id` on that object is the hook for a later multi-entity frame. This cut does not fan the frame out.

`release_actor` is the death hook. It frees the actor id in the simulation's account table, strips both components, and appends `PROTO_RESULT_RELEASED`. The body that remains is a non-agent. Position, designation, name, and inventory stay. Nothing in a tick calls the hook yet. The test is the caller. Communication forwards the result and does not close the socket and does not delete the row. The C layer is what will consume the release.

## Out of scope

- `lisp_plane_host` does not parse these flags, mask signals, call `sigwait`, or set `posix_spawn` attributes yet. The test driver remains the way to run the burst.
- Init scripts are not installed by the current build.
- The view protocol is the worker C layer's login and the frames that follow. It does not cross the supervisor ring. Capability requests cross as a POD the C layer sends. The cognitive schema stays in the image.
