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
- The worker's C layer reads `/home/gamed/<config_name>/agent/<agent_name>.key`, mode 0400. The line is `key=` and 64 lowercase hex digits, the raw 32 key bytes. It decodes those bytes and sends `LGN1` type `PROTO_LOGIN_AGENT` (2). `agent.key_hash` in that game's database is SHA-256 of those bytes, 64 lowercase hex characters, no salt. After HELLO the same socket speaks the ordinary view frames: snapshot, actions, command, heartbeat, and say. The key is not copied into the Lisp image and is not placed in the worker environment. The supervisor does not read the file. A later options file may be `<agent_name>.conf` beside it. This cut does not create one. The in-worker logger's database password stays out of the Lisp image.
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

## Out of scope

- `lisp_plane_host` does not parse these flags, mask signals, call `sigwait`, or set `posix_spawn` attributes yet. The test driver remains the way to run the burst.
- Init scripts are not installed by the current build.
- The view protocol is the worker C layer's login and the frames that follow. It does not cross the supervisor ring. Capability requests cross as a POD the C layer sends. The cognitive schema stays in the image.
