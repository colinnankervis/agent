# One Lisp worker

One `agentworker` process is one C layer and one SBCL image (`build/agent.core`, saved from `lisp/image.lisp`). Several loaded slots share that image and that heap. They do not get a Lisp thread each, a package each, or a second worker binary. A second OS process of the same binary is a separate image.

## Think

Opcode 1 is THINK. `call-dispatch` in `lisp/image.lisp` binds `*think-slot*` and `*think-caste*` from the task and funcalls `*agent-think*`. LOAD and CLEAR stay on lisp-main. If opcode 3 or 4 reaches the pool, the callable returns status -1 and does not load or clear. Opcode 5 stays unused. Opcode 6 is `PLANE_OP_CACHE`, handled in C on the inbound pump, and Lisp does not see it. There is no `*think-actor*`.

The host phases the slots of one worker across that worker's period. The period is `10000 / rate` milliseconds. The step is the period divided by the worker's configured slot count. One pass posts the earliest due slot, and only when a caste is loaded there. Any other slot already due on that pass moves to its next phase with no think. A `THINK` that arrives while that slot is inside `*agent-think*`, or that finds the mailbox already full, is discarded. The full-mailbox count stays on the garbage-collection sample. A new per-slot maximum writes one `agent_error_log` row, action `wcet`, comment `slot N M`.

CLEAR on lisp-main funcalls `*slot-clear*` with the slot when the script has set it.

## Load

The worker resolves `scripts/<selector>.lisp`, first from the worker's cwd and then beside `agent.core`. `agent_lisp_handle_start_impl` calls `load-off-tick` on that path. A missing `.lisp` is LOAD status 1. The worker does not open the fasl itself.

`harvest.lisp` loads the sibling fasl once per image. `*harvest-defs*` is that guard. Compiling the alien definitions in the body a second time in one image loses an SBCL GC invariant, so a second load in the same process does not load the fasl again. A new body requires a new worker process. Every load, including that second one, still runs the tail after the body marker: `ensure-row`, then `(setf *agent-think* …)` and `(setf *slot-clear* …)`.

The compiled region is the text between `#|SCRIPT-BODY` and `SCRIPT-BODY|#`. Aliens the script calls are inside that region. A capability is parked until the script calls `agent_command_flush_slot`. The first call can return 0, queued. A later call for that same actor returns 1 while the park is still occupied, and nothing is written to the socket. The running program is the fasl loaded at process start. Replacing the file does not change the image that is already running. The loader and the tail stay in the `.lisp` file. The lisp thread blocks only SIGINT and SIGTERM, and a garbage collection from the load path is unsafe while pool threads are inside tick arenas, so the worker does not compile the body and does not spawn a compiler.

`make fasl SCRIPT=<name>`, from `agent/`, runs `lisp/scripts/compile-script.lisp` with the project SBCL and writes `lisp/scripts/<name>.fasl`. The driver `defvar`s `*think-slot*`, `*think-caste*`, `*agent-think*`, and `*slot-clear*` so those names are specials in the fresh image. The worker image already defined them. A special the body binds that this image does not know is another `defvar` in that driver. A live load reads both `<name>.lisp` and `<name>.fasl` from `<game_root>/<config_name>/agent/scripts/`. The fasl name matches the loaded lisp name, because the loader looks beside `*load-pathname*`. Copy both files there before loading them into a running game.

## Not in this tree

Per-slot packages, `register-think`, a loader that rejects `define-alien-routine`, and `*think-actor*` are not the worker. Opcode 5 stays unused. Opcode 6 is the map-cache flush and is handled in C. Do not rebuild `agent.core` to add them. A script-only edit does not rebuild the core.
