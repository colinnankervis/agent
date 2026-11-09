# One Lisp Worker

| | |
| --- | --- |
| Author | _unassigned_ |
| Date | 2026-11-07 |
| Status | Draft |
| Area | `agent` worker image (`agentworker` + `lisp/image.lisp`) |
| Supersedes | The "one Lisp thread per caste script" sentence in `agent/docs/architecture/phase2b-worker-demux.md`, and the "one script equates to one Lisp thread" assumption in `agent/docs/architecture/phase1-multi-script.md` |

## Overview

Singleton agents and families are two modes of one program: the existing `agentworker` binary, which is a C layer plus one SBCL image (`build/agent.core`, saved from `agent/lisp/image.lisp`). They are not two worker types and not two images. Inside that image the namespace boundary is a Common Lisp package. A second OS process of the same binary is the boundary when a singleton needs a private heap and a private GC. That overhead is accepted when it is needed. It is not the default for three copies of one script on one game, and it is not a reason to grow a second program.

Today every slot load interns into the single package `agent-lisp` and the last successful load wins the two globals `*agent-think*` and `*slot-clear*`. The harvest file refuses to evaluate its own function bodies a second time, because those bodies contain `sb-alien:define-alien-routine` forms and compiling alien definitions twice in one image loses an SBCL GC invariant. A GM unload/load therefore resets that slot's row and its TCP session, and does not install a cursor-logic edit that is sitting on disk. Packages fix the namespace without a second alien definition and without a thread per script.

Phase 1 stays what it is: several slots, one TCP connection and one `.key` each, `PLANE_OP_LOAD` / `PLANE_OP_CLEAR`, GM `slots` / `unload` / `load`. The first change is only the per-slot package path. Family login is not part of that first change. Its connection model is `phase2a-family-protocol.md` and `phase2b-worker-demux.md`: one TCP connection per slot, many connections per family key, `caste_id` selecting the connection. The sentence "one Lisp thread per caste script" is dropped. The pool that already exists is the only SBCL thread set.

## Background and Motivation

### What the image does today

`agent/lisp/image.lisp` defines one package and exports two symbols:

```26:29:agent/lisp/image.lisp
(defpackage #:agent-lisp
  (:use #:cl)
  (:export #:save-image
           #:compile-off-tick))
```

The think hook and the clear hook are process-wide specials, not per slot:

```61:64:agent/lisp/image.lisp
(defvar *agent-think* nil)
(defvar *think-slot* 0)
(defvar *think-caste* 0)
(defvar *slot-clear* nil)
```

`call-dispatch` binds `*think-slot*` and `*think-caste*` from the task's `a` and `b`, then funcalls the one global. Opcode 1 is THINK. Opcodes 3 and 4 (LOAD, CLEAR) return status -1 and do not load or clear if they reach the pool:

```275:289:agent/lisp/image.lisp
(defun call-dispatch (op a b)
  ;; THINK is opcode 1. The script registers a zero-argument *agent-think*.
  ;; LOAD (3) and CLEAR (4) stay on lisp-main. If one reaches the pool,
  ;; refuse it and do not load or clear.
  (declare (fixnum op a b))
  (cond ((= op 1)
         (let ((*think-slot* a)
               (*think-caste* b)
               (fn *agent-think*))
           (when fn
             (funcall fn)))
         (values 0 0))
        ((or (= op 3) (= op 4))
         (values 0 -1))
        (t (values 0 -1))))
```

`load-off-tick` is `(load path)` under `*compile-gate*`, and it errors when `*in-tick*` is bound (`image.lisp` lines 150-156). `cl:load` honors `(in-package ...)`. CLEAR and LOAD enter through the alien callable `agent-lisp-handle-start-impl` (`image.lisp` lines 467-491): a pending clear funcalls `*slot-clear*` with the slot; otherwise the callable reads `agent_script_path` and calls `load-off-tick`. lisp-main is the caller. The header comment at the top of `image.lisp` already forbids an SBCL thread per order, request, or tick, and says to scale with processes because one image is one heap and one stop-the-world GC. This design keeps that rule.

C does not call an arbitrary Lisp function. Ingress posts a POD task. `mailbox-post` uses the task's `a` as the mailbox index. Slot `N` is delivered to pool thread `N`. A slot at or past `*pool-n*` is dropped and the ring advances (`image.lisp` lines 158-164). A full mailbox returns 1 and the ring keeps the task. `+pool-max+` is 8 and is required to stay equal to `PLANE_POOL_MAX` (`include/lisp_plane.h`). The host sizes a phase-1 worker's pool from `slots`, which sets both `threads` and `connections` to that count, not from the legacy `pool` key (`agenthost/agenthost.c` `plane_spawn` call). `think-hz` is the host interval for every worker: `interval = 1000 / think_hz` milliseconds, default `think_hz` 2, so 500 ms (`agenthost.c` lines 78 and 1531). This design does not add a thread and does not change that interval.

### What harvest does today

`agent/lisp/scripts/harvest.lisp` starts with `(in-package #:agent-lisp)`. `*harvest-defs*` is a flag. The first load in the image evaluates the `#|HARVEST-BODY` ... `HARVEST-BODY|#` block by reading the file and `eval`ing the forms with `*package*` bound to `AGENT-LISP`. A later load skips that block:

```5:28:agent/lisp/scripts/harvest.lisp
(defvar *harvest-defs* nil
  "True once the bodies in the DEFS block have been compiled.
A second load of this file must not compile them again. Compiling the
alien definitions twice in this image loses an SBCL GC invariant.")
...
(unless *harvest-defs*
  (setf *harvest-defs* t)
  (install-harvest-defs))
```

The block is a comment. `cl:read` of the file never sees the forms inside it. `install-harvest-defs` (lines 10-24) sits outside the `*harvest-defs*` guard, so every load redefines that function; on the first load it `read`s the comment text and `eval`s it. That eval is what defines the `defun`s (`harvest-think`, `harvest-dispatch`, the helpers) and the `sb-alien:define-alien-routine` forms (`agent_log_narrate`, the token commands, and the slot-taking view and command aliens). The three load aliens (`agent_load_slot`, `agent_load_caste`, `agent_load_identity`) are lines 569-573, still inside the comment, which closes at line 582. They are defined once because of the guard. They are not expanded on later loads. The unguarded tail only calls them. The tail after the comment always runs, on every load: `ensure-row`, then

```583:588:agent/lisp/scripts/harvest.lisp
(let ((slot (%load-slot))
      (caste (%load-caste))
      (identity (load-identity-string)))
  (ensure-row slot identity caste))
(setf *agent-think* #'harvest-dispatch)
(setf *slot-clear* #'clear-slot)
```

`*rows*` is one hash table in `agent-lisp`, keyed by `(slot identity caste)`. `harvest-dispatch` looks up a row by `*think-slot*` and `*think-caste*` and rebinds `*sketch*`, `*grid*`, `*cargo*`, and the other specials for the dynamic extent of the think (lines 549-567). `clear-slot` remhashes keys whose first element is that slot and does not touch other slots (lines 136-144). `ensure-row` builds a fresh sketch whose cursor is `locate-source` (lines 100-125).

`install-harvest-defs` itself sits outside the guard, so a second `load` redefines that one function and SBCL warns. The bodies do not run again. The last load still wins `*agent-think*` and `*slot-clear*`, but it installs the same function objects the first load compiled.

### Why three copies hurt

Phase 1 allows the same selector more than once, with a different `caste_id` (`agent/docs/architecture/phase1-multi-script.md`, `agent/docs/architecture/daemon.md`). Three slots whose files are the same harvest program share one package, one `*harvest-defs*`, one set of function bindings, and one `*rows*` table. The C side is already per slot:

- `agent_current_slot` (`agentworker/slot.c`) is the socket thread's `io_slot`, or the `alien_slot` a slot wrapper set for the call.
- `agent_map_copy_slot`, `agent_command_capability_slot`, and the other `*_slot` entry points in `include/agent.h` call `agent_alien_slot_set` and then the unsuffixed function (`agentworker/map.c` from line 793, `agentworker/command.c` from line 394).
- Each connection has its own fd, published view, echo ring, and command queue (`agent/docs/architecture/daemon.md`).

The shared part is the Lisp program, not the entity. GM `unload` sends `PLANE_OP_CLEAR`. `agent_layer_clear_begin` logs `clear slot <n> <selector> ready|not-ready` (`agentworker/login.c` lines 1416-1436). lisp-main funcalls `*slot-clear*`, which drops that slot's rows. `agent_layer_clear_finish` shuts the fd down, waits until the socket thread is parked, and resets that slot's echoes, commands, and view (lines 1457-1481). The world effect of the drop is the existing LEAVE on connection close (`agent/docs/architecture/gm-load-unload.md`). GM `load` sends `PLANE_OP_LOAD`. `agent_layer_on_load` refuses with status 3 when `occupied` is already set (lines 1366-1369), then prepares the file, wakes that slot's socket thread, and waits for HELLO. There is no auto-clear before load. A second LOAD while a selector is held is status 3, in the host and in `daemon.md`. On success, `handle_load` in `agentworker/lisp_worker.c` (lines 127-148) calls `agent_lisp_handle_start_impl` and only then `agent_layer_mark_ready`. The tail's `ensure-row` inserts a new row and a new `locate-source` sketch. The TCP session is a new HELLO. The `defun` bodies are the ones compiled on the first eval in the process. A cursor-logic edit on disk does not run until a new `agentworker` process. A later `defun` of a helper, if the guard were removed without a new package, would change every slot, because the call goes through one symbol.

That is the bug this design closes. Alien definitions move into the runtime, once, and each slot load gets new symbols.

### Family wording this design retires

`agent/docs/architecture/daemon.md` (login paragraph) already says the same lisp worker sends `PROTO_LOGIN_AGENT` (2) for an agent key and `PROTO_LOGIN_AGENT_FAMILY` (3) for a family key. `protocol/login/login.h` is the same enum. Legacy `worker agent|family <name>` sets `kind` to 2 or 3 and passes it as `PLANE_OP_START`'s `a` (`agenthost.c` around lines 574-600 and `send_start`). There is no family-worker binary in the tree. Do not add one.

`agent/docs/architecture/phase2b-worker-demux.md` no longer says "one Lisp thread per caste script." `agent/docs/architecture/family-demux.md` and `family-demux-gaps.md` are the routing goals: `actor_id` is 1:1 with a body, one script may own several `actor_id`s on its slot, the demux key inside the connection is `actor_id`, RESULT and REJECT carry that `actor_id`, and `:agent-id` is the authenticated account or family, not the body. The halfway step is Phase 1 (one connection per slot, login forced to type 2). The connection model is one TCP connection per slot, and many of those connections may share a family key. `caste_id` selects the connection. Those goals do not move into a new thread class or a new program.

What the code does for a family today is narrower. `agent_script_resolve` calls `resolve_family` when the login type is 3 (`agentworker/script.c` lines 378-396). `resolve_family` selects `id, caste` from `family_actor` (`actor_sql` at lines 283-284, fetched in the loop at lines 354-367). On more than one row it writes `demux deferred` and `load_selector`s only the first caste (lines 372-375). `family_actor.id` is a surrogate key. The table is one row per caste, not per live body (`historian/lamp/bootstrap-game.sql` lines 225-236, unique on `(family_id, caste)`). `gamed_agent` may select only `id`, `family_id`, and `caste` (`historian/lamp/grant-agent.sql` lines 24-25). There is no `caste_id` column, and that `id` is not an `actor_id`. `agent_layer_on_load`, the phase-1 path, forces `io_login_type = PROTO_LOGIN_AGENT` (`login.c` line 1377). Fanning one socket by `actor_id` is out of scope in `daemon.md` and is not implemented. This design does not pretend Phase 1 slots are a family.

## Goals and Non-Goals

### Goals

- One `lisp_worker`: the existing `agentworker` process, C layer plus one SBCL image. Singleton and family are modes of that process.
- A phase-1 slot load installs a fresh package. Three slots of harvest are three packages, three row tables, three think functions, and one set of alien wrappers.
- A GM unload/load of one slot picks up a plain-Lisp edit in that slot's file without restarting the process. Other slots keep their function objects.
- CLEAR deletes that slot's package after that slot's clear function runs, and only after that slot's in-flight think has returned.
- Alien routines are compiled once, into the runtime package, and a core rebuild happens only when `image.lisp` changes.
- Family mode, later, uses the same binary: one TCP connection per slot, login type 3 when the script is loaded more than once, and the `actor_id`s of that slot's `caste_id` as the roster. Spawn and death attach or drop a row. They do not create a process and do not create an SBCL thread. The one-socket family loader further down this file is withdrawn.
- Phase 1 host behavior that already works keeps working: GM `slots`, `unload`, `load`; status 3 on a second LOAD while occupied; no auto-clear; THINK for slot `N` on pool thread `N`; drop when `N >= *pool-n*`; `think-hz` unchanged.

### Non-goals

- A second worker binary, a "family worker" process class, or a second saved image.
- An SBCL thread per caste, per slot, per `actor_id`, or per request. Socket pthreads stay as they are: one per connection, created before the image (`agent_layer_configure` in `login.c`). Those are not Lisp threads and this design does not replace them.
- Raising `PLANE_POOL_MAX`, `+pool-max+`, or `AGENT_SLOT_MAX` (all 8).
- A sandbox against a hostile script. Slot packages are trusted local files.
- Textual renaming of symbols (`harvest-think` to `harvest-think-1`).
- `compile-file` of a script to one fasl loaded three times.
- A MySQL schema change. No new column, no new table, no change to `family_actor` or `agent`.
- Editing anything under `/home/gamed`. The worker already resolves `scripts/<selector>.lisp` from its cwd, then `scripts/` beside the core (`agentworker/script.c` `find_script`, lines 115-148).
- A new metrics stack, a new logger, or a new log schema. Logging stays `agent_log` and the existing `worker_note` line.
- Implementing the family roster, `actor_id` frames, or spawn/death in the first PR.
- Rebuilding `agent.core` as part of writing this document. The PR that changes `image.lisp` requires that rebuild when it lands. This document does not run it.
- Wire-layout bytes for family frames. `protocol/docs/architecture/phase2a-family-protocol.md` already marks those layouts TBD. This design does not invent them.
- UDS between castes, desire routing, and genome emission (`evolution.md`). The constraint those features must live with is recorded below. They are not scheduled here.

## Proposed Design

### Shape

```mermaid
flowchart TB
  host["agenthost control thread"]
  ring["plane rings: THINK / LOAD / CLEAR"]
  subgraph proc ["one agentworker process"]
    c["C layer: one socket pthread per connection, per-slot view and command queue"]
    subgraph image ["one SBCL heap, agent.core"]
      rt["package AGENT-LISP: aliens, slot table, call-dispatch"]
      s0["package AGENT-SLOT-0-g"]
      s1["package AGENT-SLOT-1-g"]
      s2["package AGENT-SLOT-2-g"]
    end
    pool["SBCL pool threads 0..n-1, mailbox i read only by thread i"]
  end
  other["second agentworker, same binary, private heap, only when isolation is required"]
  host --> ring --> c
  c --> pool
  pool --> rt
  s0 --> rt
  s1 --> rt
  s2 --> rt
  other -.->|"not the default for three harvest copies"| host
```

A family, when that mode lands, is the same picture: one socket per slot, and the bodies of that slot's `caste_id` are rows, not packages and not processes. The connection rules are `phase2b-worker-demux.md`.

```mermaid
flowchart LR
  subgraph phase1 ["Phase 1, this image"]
    slot["slot N"] --> pkg["one package"]
    pkg --> row["one row table, this slot's bodies"]
  end
  subgraph family ["Family mode, later, same image"]
    caste["one program"] --> fpkg["one package"]
    fpkg --> rows["rows keyed by actor_id"]
    actor["actor_id"] --> rows
  end
```

### Runtime package

`agent-lisp` remains the package compiled into the image. It `:use`s `cl` only. It is the only place that expands `sb-alien:define-alien-routine` or `sb-alien:define-alien-callable`. Scripts must not.

Move into `image.lisp`, defined once at image build, the aliens the harvest think and its tail call today from inside the guarded block or from the tail:

| Lisp name | C name | Already in `image.lisp` |
| --- | --- | --- |
| `%agent-log` | `agent_log` | yes |
| `%agent-log-narrate` | `agent_log_narrate` | no, defined in the harvest block |
| `%map-copy-slot` | `agent_map_copy_slot` | no |
| `%view-objects-slot` | `agent_view_objects_slot` | no |
| `%self-slot` | `agent_self_slot` | no |
| `%view-cargo-slot` | `agent_view_cargo_slot` | no |
| `%view-versions-slot` | `agent_view_versions_slot` | no |
| `%view-clock-slot` | `agent_view_clock_slot` | no |
| `%command-capability-slot` | `agent_command_capability_slot` | no |
| `%echo-take-slot` | `agent_echo_take_slot` | no |
| `%load-slot` | `agent_load_slot` | no, defined in the harvest tail |
| `%load-caste` | `agent_load_caste` | no |
| `%load-identity` | `agent_load_identity` | no |

The unsuffixed aliens already in `image.lisp` (`%map-copy`, `%self`, `%move-to`, and the rest) stay internal. Multi-slot scripts call the slot forms. The C entry points stay the one set in `include/agent.h` and the pointer table in `agentworker/lisp_runtime.c` (`agent_c_entries`). No new C symbol is required for the package split. The token trio `%move-to-token`, `%harvest-token`, and `%deposit-token` is defined in the harvest block and has no call site in `harvest-think`. The live send path is `%command-capability-slot` (`harvest.lisp` `send-capability`). Do not re-home the unused trio into the script. Leave the C functions in the link table; do not export unused wrappers.

Export from `agent-lisp`, and nothing else that scripts do not need:

- the wrappers in the table above
- `*think-slot*`
- `*think-caste*`
- `register-think`
- `save-image` and `compile-off-tick` (already exported; the image build and the control plane use them)

`*agent-think*` and `*slot-clear*` go away. `call-dispatch` does not read a global think function.

After the runtime definitions, `(sb-ext:lock-package '#:agent-lisp)`. A slot file that `defun`s an exported runtime name then signals instead of replacing `register-think` for the whole image. The lock is an accident guard. It is not a sandbox: `sb-ext:without-package-locks`, or an explicit `agent-lisp::` assignment, still reaches the runtime. The private process is the mitigation when that matters.

`*think-slot*` and `*think-caste*` stay specials of `agent-lisp`, initialized as they are now (`0`). A slot package `:use`s `agent-lisp`, so an unqualified reference in the script is the runtime symbol. Scripts must not `defvar` or `defparameter` either name. A `defvar` of the inherited symbol would attach to the runtime special. The slot loader `eval`s source; it does not `compile-file`. SBCL signals the package lock when that `defvar` or `defun` is compiled by `eval`. The error fails the load: `agent-lisp-handle-start-impl` returns 1, and the host reports LOAD status 1. The runtime symbol is not redefined.

### Slot table

One vector of `+pool-max+` entries (8), indexed by slot. Created in `ensure-runtime`, next to the mailboxes. Each entry:

| Field | Meaning |
| --- | --- |
| `think` | zero-argument function, or nil |
| `clear` | function of `(slot)`, or nil |
| `package` | the package object, or nil |
| `generation` | fixnum, only increases, starts at 0 |
| `busy` | 0 or 1, set by the pool thread around the funcall |
| `draining` | true while CLEAR has claimed the slot |
| `lock` | `sb-thread:make-mutex` |
| `cv` | `sb-thread:make-waitqueue` |

The vector is runtime state. It is not on the mailbox and it is not arena memory. Load and clear run on lisp-main, where `*in-tick*` is unbound. Think functions and row objects are allocated there, on the ordinary heap. The per-tick arena in `run-task` is unchanged: it still rewinds, and the integer result is still the only value that has to escape the arena. Harvest already moves resume tokens out of the arena with `sb-vm::without-arena` (`on-heap`). That stays in the script. Do not allocate the row table inside the tick.

### Package name

The name is the string `AGENT-SLOT-<slot>-<generation>`, for example `AGENT-SLOT-0-1`. `make-package` is called with that string. The generation for that slot is incremented first and is never reused for the life of the process. `delete-package` drops the name when it finishes, but a reload must not depend on that having completed: the next load uses the next generation, so `make-package` cannot collide with a name that is still registered. Common Lisp has no uninterned package object; this generated name is the gensym. Do not reuse a name, and do not derive the name from the selector. Two slots loading `harvest.lisp` have different names even though the source text is the same.

The package is created with `:use '("COMMON-LISP" "AGENT-LISP")` and no other use. A slot package does not `:use` another slot package. Distinct programs therefore cannot `defun` over each other. Scripts that must call each other by symbol share a package by sharing a file, which is the family rule below, not a use-list between slot packages.

### `register-think`

The script tail calls `register-think`. The loader does not look up `HARVEST-DISPATCH` by string. Different scripts have different entry names.

```lisp
(defun register-think (slot think clear)
  "Install SLOT's think and clear functions from the package being loaded.
THINK is a function of no arguments. CLEAR is a function of (slot).
The package recorded for deletion is *package* at the call.
Errors if SLOT is not the slot lisp-main is loading, if either argument
is not a function, or if this slot already holds a package.")
```

Concrete rules:

- Signature is `(slot think clear)`. No package argument. The package is `*package*` at the call, which the loader has bound to the new package for the whole read/eval.
- `slot` must be an integer in `0 .. +pool-max+-1` and must be `eql` to the slot the loader is currently loading (the value `agent_load_set` stored, read back with `%load-slot` before eval). A tail that registers a different slot errors. That stops one file from replacing another slot's functions. It is not a security boundary.
- `think` and `clear` must be functions. The home package of `think`'s name, when `sb-kernel:%fun-name` returns a symbol, must be `*package*`. Registering a runtime function is an error.
- If the slot entry already has a package, error. Do not replace it. The host already returns status 3 before Lisp runs when `occupied` is set; this is the Lisp-side backstop so a double registration cannot orphan a package object.
- On success, store the three pointers and emit one `agent_log` line (see Observability).

`*loading-slot*` is a runtime special, bound by the loader, nil otherwise. A call from a think sees nil and errors. `run-task` already turns a think error into status -1.

### Slot script load

`agent-lisp-handle-start-impl` stops calling `load-off-tick` for a script. `load-off-tick` remains, still `(load path)` under the compile gate, for a caller that truly wants `cl:load`. The slot path must not use it: `cl:load` would honor `(in-package #:agent-lisp)` and every copy would intern into the runtime package again.

The loader, on lisp-main, under `*compile-gate*`, refusing when `*in-tick*` is bound:

1. Read the whole file as text. Before `make-package`, before `read`, and before any `eval`, search that text for `define-alien-routine`, `define-alien-callable`, `*harvest-defs*`, or `HARVEST-BODY`. A hit returns status 1 immediately. No package is created and no alien macro is expanded. This is a raw substring search, so a comment or a string that contains one of those spellings is rejected on purpose. The car of a top-level form is not the guard. Today's `harvest.lisp` puts every alien inside the `#|HARVEST-BODY` comment (the load trio is lines 569-573, the closer is line 582). `install-harvest-defs`, which is outside the `*harvest-defs*` guard, `read`s that comment and `eval`s it. A loader that only inspected top-level cars would `eval` `(unless *harvest-defs* (install-harvest-defs))` and expand every alien a second time into the new core. The same search rejects `(progn (sb-alien:define-alien-routine ...))`, which a car check also misses. A new `agent.core` must not be served a pre-change `harvest.lisp`. `find_script` loads cwd `scripts/<selector>.lisp`, then `scripts/` beside the core (`script.c` lines 115-148). This design does not edit `/home/gamed`. If that resolved file is still the pre-change text, the load fails closed with status 1 and the image's aliens stay the ones compiled into the core.
2. Read the slot with `%load-slot`. If a package is already stored for it, error.
3. `make-package` the next `AGENT-SLOT-<slot>-<generation>`. From this point on, the package object is the one that must be deleted on every exit that is not a successful `register-think`, whether or not it was stored in the slot entry.
4. `unwind-protect` the rest of the load. The protected entry binds `*package*` to the new package and `*loading-slot*` to the slot. It binds `*load-pathname*` to `(pathname path)` and `*load-truename*` to `(truename path)`, which are pathname objects, the same types `cl:load` binds. The cleanup form runs only after those protected forms return or signal, and its first action is to set `*package*` to `agent-lisp` (never leave it eq to the victim; SBCL refuses to `delete-package` the current package, and the `continue` restart for "package is used by others" is not the current-package restart). Then, if this load did not succeed, nil `think`, `clear`, and `package` on the slot entry when they point at this load, then `delete-package`. Invoke `continue` if `delete-package` signals a correctable `package-error` because the package is in use or because it is still current. A missing `register-think` is a failure, and the package from `make-package` is deleted even though step 8 never stored it. `agent_layer_clear_begin` sets `unload` only when `loaded` or `ready` is set (`login.c` lines 1426-1438), and `handle_load` calls `agent_layer_mark_ready` only after the callable returns 0 (`lisp_worker.c` lines 136-145), so a later CLEAR will not call Lisp. Generation avoids a name collision. It does not reclaim the compiled functions. The delete does.
5. `read` each top-level form and process it as follows. Do not `compile-file`. A fasl freezes the symbol identity of the package that was current at compile time; loading that fasl three times defines one `harvest-think`, not three. This is not `cl:load`. A bare `eval` runs the `:execute` situation only, so `(eval-when (:load-toplevel) ...)` would be skipped. The loader therefore treats a top-level `eval-when` as loaded code: if its situation list contains `:load-toplevel` or `:execute`, each body form is processed as a top-level form; a situation list that is only `:compile-toplevel` is skipped. A form that is not `eval-when` is evaluated, which is the `:execute` situation. A generated script (`evolution.md`) may use either `:load-toplevel` or `:execute`. It must not rely on `:compile-toplevel` alone, and it must not rely on `cl:load` to ignore `:execute`.
6. If the form is a cons whose car is `cl:in-package`, skip it. `(in-package #:agent-lisp)` may stay at the top of the file so an editor that visits the file still finds the runtime package. The reader, with `*package*` bound to the slot package, reads that car as the inherited `common-lisp:in-package`. Skipping the form is what keeps the rest of the file in the new package. Do not bind `*package*` from the form.
7. Second line, after the text search: if the form's car is `sb-alien:define-alien-routine` or `sb-alien:define-alien-callable`, error before `eval`. The text search is what stops today's file. The car check is only this second line.
8. After the last form, the slot entry's package must be the package just created. If the file did not call `register-think`, error. A load that only `setf`s a gone global would otherwise return success and never think. The `unwind-protect` then deletes the package and the callable returns 1. The host reports status 1. The name `AGENT-SLOT-<slot>-<generation>` is not registered afterward.

`defvar` initializes because the symbols are new. A reload is a new package, not a second `defvar` of the old symbol (which would not reinitialize). That is why a cursor edit and the initial sketch both come from the file that was just read. The old package's bindings stay in place for other slots until that slot's CLEAR.

`eval` of `defun` compiles a function whose name is the symbol in the new package. Three loads produce three symbols and three function objects. Reloading slot 1 does not change `note-reject` in slot 0's package.

Indentation and comment style of `image.lisp` and `harvest.lisp` stay as they are (spaces, the comment density already in those files). This design does not restyle them.

### `call-dispatch`

```lisp
(defun call-dispatch (op a b)
  (declare (fixnum op a b))
  (cond ((= op 1)
         (let ((*think-slot* a)
               (*think-caste* b)
               (fn (slot-think-enter a)))
           (when fn
             (unwind-protect (funcall fn)
               (slot-think-leave a))))
         (values 0 0))
        ((or (= op 3) (= op 4))
         (values 0 -1))
        (t (values 0 -1))))
```

`slot-think-enter` takes the slot lock. If the index is out of range, `draining` is set, or `think` is nil, it returns nil and does not set `busy`. Otherwise it sets `busy` to 1 and returns the function. `slot-think-leave` clears `busy` and `condition-broadcast`s, under the same lock. Enter and leave are the only pool-thread users of the slot lock. The think body does not hold it, so a script that calls view aliens is not holding a Lisp mutex across C.

Opcodes 3 and 4 still return -1. LOAD and CLEAR stay on lisp-main (`lisp_worker.c` `pump_inbound`, lines 185-193, and the header comment in `image.lisp` lines 7-9).

### CLEAR and `delete-package`

Phase 1 already gives each slot at most one think on the stack: pool thread `N` is the only reader of mailbox `N`. CLEAR does not run on that thread. `handle_clear` (`lisp_worker.c` lines 150-163) calls `agent-lisp-handle-start-impl` on lisp-main while a think may be inside `harvest-dispatch`. Today's `clear-slot` only `remhash`es, and the function objects stay, so that race does not free code under the pool thread. `delete-package` does. The rule is: do not `delete-package` until the slot's in-flight think has finished. Do not satisfy the rule by posting CLEAR to the pool, and do not start a thread to wait.

```mermaid
sequenceDiagram
  participant Host as agenthost
  participant Main as lisp-main
  participant Pool as pool thread N
  Host->>Main: PLANE_OP_CLEAR slot N
  Main->>Main: worker_note clear line
  Main->>Main: set draining, log drain begin
  alt think in funcall
    Main->>Pool: condition-wait until busy is 0
    Pool->>Pool: think returns, busy 0, broadcast
  end
  Note over Pool: a queued THINK sees draining and does not funcall
  Main->>Main: funcall clear, nil pointers, delete-package
  Main->>Main: unwind-protect clears draining
  Main->>Main: clear_finish: shutdown fd, drop view, occupied 0
  Main->>Host: status 0 only after clear_finish
```

`handle_clear` today ignores the callable's return (`lisp_worker.c` lines 154-157), then on C status 0 always calls `agent_layer_clear_finish` and replies status 0 (lines 159-162). The callable's `handler-case` returns 1 on any error (`image.lisp` lines 472-491). A signal from `clear-slot` or from `delete-package` therefore leaves `draining` set, or leaves the package pointer set, while the host is told the slot is clear and `occupied` is cleared. The next LOAD then errors because a package is still stored, or `slot-think-enter` skips every think because `draining` is still true. The slot is dead until the process is replaced, and GM sees a successful unload.

The wait stays outside the cleanup `unwind-protect`, so a think that is still inside `funcall` is not deleted. If that wait is left by a nonlocal exit, clear `draining` only when `busy` is already 0. If `busy` is still non-zero, leave `draining` set, do not `delete-package`, and do not tell the host the slot is clear.

Steps, in the clear branch of `agent-lisp-handle-start-impl` when `%take-clear` returns 0:

1. Log `drain slot-<n> begin` through `%agent-log` (see Observability). Under the slot lock, set `draining`. While `busy` is non-zero, `condition-wait` on that slot's waitqueue. The pool thread broadcasts only after it has left the function. This wait is not inside the cleanup `unwind-protect`.
2. If the wait returns, `busy` is 0 and `draining` is still set, so a new think cannot pass `slot-think-enter`. Capture the clear function and the package object. Release the lock.
3. `unwind-protect` the next three actions. The body funcalls the captured clear function with the slot, if it is non-nil. For harvest that is `clear-slot`, which remhashes that slot's keys. A signal from that function is logged and does not skip the cleanup. The cleanup, which also runs on the normal return, nils `think`, `clear`, and `package`, `delete-package`s the captured package if its name is still non-nil, and then under the slot lock clears `draining`. `delete-package` runs with `*package*` bound to `agent-lisp`, not to the victim. Invoke the `continue` restart if the package is in use or is still current. If the delete still fails, log it, leave the pointers nil, and still clear `draining`. The next load uses a new generation.
4. Log `drain slot-<n> end`. Return 0 from the callable only if that cleanup finished. A script error that was caught inside the `unwind-protect` still returns 0, because the package is gone and `draining` is clear. The host's status 0 is then true.
5. If the wait itself is abandoned while `busy` is non-zero, the callable returns 1. `draining` stays set. The package is not deleted. If that same nonlocal exit happens after `busy` is already 0, clear `draining` under the slot lock, do not `delete-package` (the cleanup did not run), and return 1. The host must not see status 0 for a clear whose package delete did not finish.

`handle_clear` must use that return. On 0, call `agent_layer_clear_finish` and then `reply_status` 0, which is the order in `lisp_worker.c` lines 150-162 once the `(void)` cast is replaced. On 1, do not call `clear_finish` and do not reply 0. Reply status 1. That status is new for CLEAR. `agenthost.c` lines 1432-1439 already treat any non-zero CLEAR status as failure: they log it and do not set `ready` or `held` to 0. No host change is required for that. The connection stays up, the host keeps posting THINKs, and those THINKs no-op because `draining` is set. The operator respawns the worker. Do not `delete-package` to get unstuck.

The wait runs on lisp-main inside `pump_inbound`. Until the think returns, no other LOAD, CLEAR, or THINK is taken off the ring, and replies are not polled. A normal harvest think does not need lisp-main; views and commands are C. There is no timeout. A think that never returns wedges this worker's control plane for every slot. The response is to respawn the process, not to `delete-package` under the think and not to time out in a way that deletes. A timeout, if one is added later, must leave `draining` set and must not delete. The existing `clear slot` `worker_note` is printed in `agent_layer_clear_begin` before the callable, so it is not evidence that the wait has finished. The begin line is. The end line is absent when the think does not return.

Do not hold `*compile-gate*` across the wait. A think cannot take that gate: `compile-off-tick` and `load-off-tick` error when `*in-tick*` is bound, before they lock. Holding the gate across the wait would only stall lisp-main against itself. Take the gate for the `delete-package` and for the load's `eval`, not for the wait. Do not hold the slot lock across the clear function or across C.

`delete-package` uninterns the package's symbols and sets their home package to nil. Other slots' packages are not on the use list, so they are unaffected. `agent-lisp` is not deleted.

### Harvest after the split

`harvest.lisp` keeps `(in-package #:agent-lisp)` as the first form. The loader skips it. Delete `*harvest-defs*`, `install-harvest-defs`, and the `#|HARVEST-BODY` guard. The bodies are ordinary top-level forms, and the file text must not contain `define-alien-routine`, `define-alien-callable`, `*harvest-defs*`, or `HARVEST-BODY`, or the loader's text search will refuse it. Delete every `sb-alien:define-alien-routine` from the file. The three load aliens are inside the guarded block (lines 569-573), not after it. The guard is why a second load does not compile them. The unguarded tail only calls `%load-slot`, `%load-caste`, and `%load-identity`. Delete the definitions because the runtime package now exports those names, not because the tail was re-expanding them.

`narrate-line` calls `%agent-log-narrate` only when `*narrate-alien*` is true (lines 261-267). That flag is set only by the `handler-case` around the alien definitions (lines 158-232). Remove that `handler-case` and the flag. `narrate-line` always calls the runtime `%agent-log-narrate`. The image build fails if `agent_log_narrate` is missing from the link. The script no longer needs a fallback to `%agent-log`.

The tail becomes:

```lisp
(let ((slot (%load-slot))
      (caste (%load-caste))
      (identity (load-identity-string)))
  (ensure-row slot identity caste))
(register-think (%load-slot) #'harvest-dispatch #'clear-slot)
```

`load-identity-string` stays in the script; it calls `%load-identity`. `*rows*`, `harvest-dispatch`, `clear-slot`, and the cursor helpers stay as they are, including the dynamic rebinding of `*sketch*` and the other specials. In a per-slot package the hash table is already private, and `clear-slot` still filters by slot so a script that recorded a row under the wrong slot does not need a new contract. `*think-slot*` is the runtime special. The script does not define it.

Three slots loading this file: three packages, three `*rows*` tables, three `#'harvest-dispatch` closures in the sense of three distinct function objects (they close over their package's symbols, not over a shared `agent-lisp` function), one `%map-copy-slot`. A reload of slot 1 evaluates a new `note-reject` into `AGENT-SLOT-1-<new>`. Slot 0's `note-reject` is untouched.

### What Phase 1 keeps

| Behavior | Where it lives | After this design |
| --- | --- | --- |
| GM `slots` / `unload` / `load` | `gm-load-unload.md`, `agenthost.c` | unchanged opcodes |
| No auto-clear before load | `agent_layer_on_load` returns 3 if `occupied` | unchanged; Lisp also refuses to replace a stored package |
| LOAD status 0 / 1 / 2 / 3 | `layer.h`, `handle_load` | 0 only if `register-think` ran and the file eval'd; a missing `register-think` is status 1 |
| CLEAR status 0 / 3, plus 1 | `handle_clear` | 0 only after Lisp cleanup and `clear_finish`; 3 still a bad slot; 1 means the drain was abandoned while `busy` was non-zero, `clear_finish` did not run |
| Unload LEAVEs that slot | fd shutdown in `clear_finish`, LEAVE on connection drop | unchanged, and still after the Lisp clear returns |
| Load HELLOs | `wait_hello` in `agent_layer_on_load` | unchanged; the new package is installed on that same `handle-start` call, after HELLO |
| One think per ready slot per `think-hz` | `send_thinks` | unchanged |
| Slot `N` to pool thread `N`, drop at `N >= *pool-n*` | `mailbox-post` | unchanged |
| Views and commands per slot | `*_slot` aliens | unchanged, one C set |

Legacy `PLANE_OP_START` for login type 2 uses the same callable (`handle_start` in `lisp_worker.c` lines 91-115 sets the load identity on slot 0, then `agent_lisp_handle_start_impl`). It goes through the slot loader. One script, package `AGENT-SLOT-0-1`, `register-think` on slot 0. A legacy think is `a = 0`, `b = 0` (`agenthost.c` `send_thinks`, lines 1040-1043), so `call-dispatch` funcalls that entry. There is no remaining global hook to keep aligned. PR 1 does not branch on login type, so a type-3 START still loads the one file `resolve_family` prepared. The family loader below is not part of PR 1. It must not be the phase-1 slot loader: that loader stores one package per slot and a second `register-think` errors, and `script_path`, `load_slot`, and `load_caste` are single globals (`script.c` lines 399-409 and 457-468).

`evolution.md` says a future genome step will `compile-off-tick` / `load-off-tick` a generated script. When that work exists it has to enter through this loader, not through `cl:load`, or the generated `defun`s land in `agent-lisp`. The loader evaluates `:load-toplevel` and `:execute`, not `:compile-toplevel` alone. Not this PR. The same note says the old script can be dropped when its last body dies. That rule is the family delete rule below. A family session does not get a `PLANE_OP_CLEAR`.

### Family mode, same binary, not scheduled

The one-connection family loader in the rest of this section is withdrawn. `phase2a-family-protocol.md` and `phase2b-worker-demux.md` are the connection model: one TCP per slot, type 2 or type 3 per slot, `caste_id` unique in the family selecting the connection, a system frame plus a roster of `actor_id`s that may be empty. Do not implement the loader below. It assumed one family socket and one package per caste string.

Not in the first PR, and not a follow-on PR in this plan. Phase 2a has not named the frame bytes. This document does not invent them, and it does not contain a PR whose job is to invent them. What remains below is kept so the package constraints (no thread per caste, no rows at login, aliens once) are not lost. It is not an implementation schedule, and its "one family socket" steps are not a design.

Phase 1 registration stays `register-think` on a slot. The think specials on that path stay `*think-slot*` and `*think-caste*`. A phase-1 package is not keyed by `actor_id`. Harvest's row key stays `(slot identity caste)` inside that package. `harvest.lisp` after PR 1 calls `register-think`. It does not call `register-caste`.

The type-3 loader does not use the phase-1 slot vector. `handle_start` (`lisp_worker.c` lines 99-107) today calls the callable once, and the callable reads one `script_path`. A type-3 login with two `family_actor` rows cannot go through that once. The C loop, still on lisp-main, is:

1. After HELLO, `resolve_family` collects every distinct `caste` string. The statement is `actor_sql` at `script.c` lines 283-284, fetched in the loop at lines 354-367. That loop breaks once `rows > 16` (lines 363-365). That is a fetch limit in this function, not a schema cap on `family_actor`. Lines 372-375 are only the `rows > 1` branch: `worker_note("demux deferred\n")` and `load_selector` of the first caste. The future loop does not keep that shortcut and does not treat `demux deferred` as loading. The share key is that `caste` string. It is not `family_actor.id`. That id is a surrogate. Seeding a live roster from it would violate `family-demux-gaps.md` point 1: `actor_id` is 1:1 with a body, and login has no bodies.
2. Login inserts no `actor_id` rows. Spawn does, when a frame for that exists. Until then the caste package's row table is empty.
3. For each distinct caste string, in `id` order, C assigns a dense ordinal `0 .. n-1` for this process only. That ordinal is the integer `register-caste` takes. It is not a `caste_id` column (there is none), not `family_actor.id`, and not an `actor_id`. C sets three globals the callable already knows how to read one at a time: the script path (`scripts/<caste>.lisp`, which is what `load_selector` uses as the selector today), the caste string, and the ordinal. Then it calls `agent_lisp_handle_start_impl`. The callable sees a family-load flag and runs the caste loader instead of the slot loader. `make-package` uses a name `AGENT-CASTE-<ordinal>-<generation>`, not a slot name. The same text search and the same `unwind-protect` delete apply. A second caste string whose resolved truename is a package already loaded shares that package and does not `make-package` again. Distinct files do not `:use` each other. Related scripts that must call each other by symbol are one file.
4. The caste file's tail, which is not the harvest tail, is `(register-caste (%load-caste-ordinal) #'dispatch #'clear-actor)`. `dispatch` is whatever that file named. `clear-actor` is a function of one `actor_id`. There is no such file in the tree today. PR 1 does not add one.

```lisp
(defun register-caste (ordinal caste-think clear-actor)
  "Install the package being loaded at this process-local ordinal.
The share key is the caste string C set for this load, not ORDINAL.
THINK is a function of no arguments and reads *think-actor*.
CLEAR-ACTOR is a function of (actor-id).
Does not write the phase-1 slot vector.")
```

`struct plane_msg` stays 64 bytes (`lisp_plane.h`). `a` and `b` are `int32_t`. An `actor_id` does not fit in either, and `name` stays empty on THINK. The host's family think stays the one it sends today: `PLANE_OP_THINK` with `a = 0`, `b = 0` (`send_thinks`, lines 1040-1043). The socket thread must not call Lisp (`lisp_plane.h`). It may write a C roster. lisp-main is the only handoff.

On that ring THINK, when the worker is in family mode, lisp-main does not `mailbox-post` the ring task with `a` as both the mailbox and the slot. Phase 1 still does that, and `call-dispatch` of opcode 1 still binds `*think-slot*` from `a` and calls `slot-think-enter` on `a`. Family re-posts, from lisp-main only, one internal pool task per caste package that has a think function. The pool cell's opcode for that task is 5. Opcode 5 is not a `PLANE_OP_*` and is never written on the ring. The cell's `a` is the connection slot (`0` for the one family socket), which is `*think-slot*` and the argument to the existing slot aliens. The cell's `b` is the caste ordinal. `*think-actor*` stays 0 until a roster row exists. Opcode 5 looks up the caste table, not the slot vector.

The mailbox index is chosen at post time and is not stored in `a`. `mailbox-post` gains an optional mailbox argument that phase 1 leaves defaulted to `a`. Family passes the caste ordinal when `ordinal < *pool-n*`. That is one mailbox per caste package only for those ordinals. Two such castes may think at once because they are on two threads and in two packages. When `ordinal >= *pool-n*` (the pool is at most 8; today's fetch stops after 16 rows, `script.c` lines 363-365), the task is posted to mailbox `*pool-n* - 1`, not folded with `mod`. Overflow castes share that one thread and therefore do not run at the same time as each other. Do not describe `mod` as one mailbox per package. Do not add a thread. Phase 1 slot `N` still maps to mailbox `N`, and `N >= *pool-n*` is still a drop.

Each caste entry has its own `busy`, `draining`, lock, and waitqueue, the same shape as a slot entry. The pool thread that dequeued the task sets that entry's `busy`, whichever mailbox it was. `drop-caste-package` is the delete path. It is not `PLANE_OP_CLEAR`. A legacy `worker family <name>` receives START and THINKs, not CLEAR (`daemon.md`, and `send_thinks` above). Waiting for a CLEAR that will not arrive would leak the package, or deleting without waiting would free it under a think on another mailbox.

`drop-caste-package` runs on lisp-main. It sets that caste's `draining`, waits until that caste's `busy` is 0, nils the pointers, and `delete-package`s, with the same `unwind-protect` rules as a slot clear. A queued task on any mailbox sees `draining` under the caste lock and does not funcall. One wait covers every mailbox, because `busy` is on the package, not on the mailbox. Call it when the last `actor_id` row of that package is dropped. That is the `evolution.md` rule: the old script can be dropped when its last body dies. Do not also keep the package until a connection clear that this path does not have. If other rows remain, drop the row and do not delete the package. A single family connection that closes still exits the process (`daemon.md`: an unexpected close of the only connection exits the worker). Process exit reclaims the heap. `drop-caste-package` is for the last row while the process stays up.

Per-actor views, RESULT and REJECT carrying `actor_id`, and spawn frames are the locked points in `family-demux-gaps.md`. They are not specified as bytes here. Until phase 2a names those layouts, the one family socket keeps the one published view it has today, and this design does not pretend the slot aliens can see a body they have no frame for. `:agent-id` stays the authenticated family. Do not overload it to mean the body. Phase 1 scripts keep passing `*think-slot*` and do not read `*think-actor*`.

```mermaid
sequenceDiagram
  participant Host as agenthost
  participant Main as lisp-main
  participant Pool as pool thread of that caste
  participant Pkg as caste package
  Host->>Main: PLANE_OP_THINK a=0 b=0
  Note over Main: socket thread wrote the C roster, it did not enter Lisp
  Main->>Pool: internal op 5, mailbox is the ordinal if it fits
  Pool->>Pkg: set that package busy, bind *think-slot* 0
  Note over Main: last actor row calls drop-caste-package
  Main->>Pkg: wait on that package busy, then delete-package
```

## API and Interface Changes

### Lisp, first PR

Removed as the hook: `*agent-think*`, `*slot-clear*`. `call-dispatch` no longer reads them.

Added, exported from `agent-lisp`:

```lisp
(defun register-think (slot think clear) ...)
```

`agent-lisp-handle-start-impl` keeps its C signature (`sb-alien:int`, no parameters). `save-image`'s `:callable-exports` list is unchanged (`image.lisp` lines 520-530). C does not gain a way to name a Lisp function. The Makefile rule `build/agent.core: lisp/image.lisp` rebuilds the core by loading `image.lisp` and calling `agent-lisp:save-image`. Changing `image.lisp` is what makes that rule fire. A harvest-only edit does not.

`load-off-tick` stays exported in behavior (it is not currently in the `:export` list; leave it unexported). Slot load does not call it.

### Lisp, family (not a PR here)

```lisp
(defvar *think-actor* 0)  ; exported when that work exists; scripts must not defvar it
(defun register-caste (ordinal caste-think clear-actor) ...)
```

`ordinal` is the dense process-local index from the type-3 load loop. The share key is the `caste` string, not this integer. `call-dispatch` binds `*think-actor*` only for internal opcode 5. Opcode 1 does not set it. Do not reuse `*think-caste*` as the body id. PR 1 does not add these.

### C and the ring, first PR

No new ring opcode. `struct plane_msg` stays 64 bytes. `PLANE_OP_LOAD` is still `a` = slot, `b` = caste_id, `name` = selector. `PLANE_OP_CLEAR` is still `a` = slot. LOAD statuses stay 0, 1, 2, and 3. CLEAR gains status 1: the drain was abandoned while `busy` was non-zero. `handle_clear` in `agentworker/lisp_worker.c` must read the callable's return and must not `clear_finish` or reply 0 in that case. `agentworker/layer.h`'s CLEAR comment gains that status. No new alien in `include/agent.h`.

### C, family (not a PR here)

The same binary, the same `PLANE_OP_*` values. Family login remains `PLANE_OP_START` with `a` = 3. The host think remains `a = 0`, `b = 0`. lisp-main re-posts internal opcode 5. The socket thread does not enter Lisp. Per-actor view selection inside the existing `*_slot` functions waits on phase 2a frame bytes and is not designed here.

### Host configuration

Phase-1 capacity is `workers <n>` and `slots <n>`. The host names those processes `worker1` through `workerN` and starts each with that many empty slots. Scripts are installed with GM `load`. A `worker <name> slot0 ...` line and a `limits` line are rejected. `think-hz` stays. A private heap is a second generated worker of the same binary (`plane_spawn`), for example `workers 2`. That is the isolation knob. It is not a new executable.

## Data Model Changes

No MySQL change. `family_actor` stays one row per caste, not per live unit (`daemon.md`). Which package is loaded, which generation, and which `actor_id` rows exist are runtime state in the image and, later, in the worker's roster. They are not catalog columns. `evolution.md` already says bodies and loaded scripts stay out of the game-loop database. This design does not add a table for packages.

The in-image model is the slot vector above. Upper bound for Phase 1 is 8 live script packages plus `agent-lisp`. A generation counter increases by one per successful or failed `make-package` on that slot. Deleted packages are not retained by the slot vector.

Harvest's per-slot heap, from the arrays in the file: `*grid*` is 100 octets, `*objs*` is `128 * 32` octets (4096), `*cargo*` is 8 unsigned 64-bit values (64 octets), plus one `harvest-row` and one sketch list. That is under 8 KB of row storage per slot, before the compiled function objects. The source file is 588 lines, about 24 KB. Three copies are three compiled copies of that file in one heap, not three images. `build/agent.core` on this machine is 32,902,824 bytes. A second process maps another core of that size and runs another heap and another pool. That is the cost of a private GC, paid only when a slot is placed on its own generated worker.

## Alternatives Considered

### 1. Textual symbol suffix before eval

Rewrite `harvest-think` into `harvest-think-1` in the source text, then eval. Rejected.

A suffix pass misses a helper the file calls as a symbol unless every interned name is rewritten, including names built at runtime and names inside backquote. It misses a `defun` whose name is computed. It does not give `defvar` a fresh symbol unless the special's name is rewritten too; a missed `*rows*` is one hash table again. A suffixed `*harvest-defs*` is a different special, so the once-only guard does not trip, `install-harvest-defs` evals the block again, and the block's `define-alien-routine` forms run a second time in the same image. That is the GC break the comment at the top of the block exists to prevent. Packages make the symbols new without rewriting the file and without re-expanding alien macros. The suffix idea was off the cuff. It is not the mechanism.

### 2. One process per singleton, always

Always spawn one `agentworker` per slot, even for three copies of harvest on one game. Rejected as the default. Accepted as the isolation tool.

Each process is one SBCL heap, one stop-the-world GC, and one mapped `agent.core` (about 33 MB before the heap grows), plus a pool of up to 8 Lisp threads and one socket pthread per slot. `lisp_plane.h` already says to scale with processes rather than grow one image toward the machine's cores. Three harvest copies do not need three heaps: their views are already per slot in C, and their programs are isolated by packages. A singleton that must not share a GC pause, or that must not be able to intern into a shared `agent-lisp`, goes on its own generated worker. Same binary, second process. No second program is designed to get that.

### 3. Keep one package and one `*agent-think*`

This is the current code. Rejected.

`load` of a second harvest skips the bodies because `*harvest-defs*` is already true, so a cursor edit on disk is not compiled. The tail still `setf`s `*agent-think*` and `*slot-clear*`, so the last load wins the hook even though the function objects did not change. `clear-slot` and `ensure-row` reset that slot's sketch to `locate-source` and the C path opens a new session, which looks like a reload and is not one. Any future removal of the guard without a new package would make one `defun` of `note-reject` change every slot, because every call is through `agent-lisp::note-reject`.

### 4. One Lisp thread per caste

The `phase2b-worker-demux.md` sentence. Rejected.

The pool already exists, is capped at 8, and is the think scheduler. Slot `N` already has pool thread `N`. A caste is a program, which is a namespace problem, and a package is the namespace tool. A thread is a stack and a GC participant. Adding one per caste fights the header comment in `image.lisp` and in `lisp_plane.h` (do not spawn an SBCL thread per order, request, or tick; measure GC counters before adding a thread; scale with processes). Family castes, when that mode exists, share the existing pool. An ordinal below `*pool-n*` has its own mailbox. Overflow shares the last mailbox and so runs one at a time. That is scheduling. It is not "create a thread per caste," and it is not `mod`.

### Fasl per slot, noted because it looks like the package solution

Compiling each load to its own fasl with `*package*` bound to a new package, then loading that fasl, still freezes symbols at compile time. It works only if the compile and the load are one pair that is thrown away, and it writes a fasl for every GM load. `eval` of the source under `*package*` produces the same symbols without a fasl and without a second copy of the alien macros. The loader reads source. `compile-off-tick` remains the control-plane compiler for a definition the runtime itself compiles, not the script path.

## Security and Privacy Considerations

Slot scripts are trusted local files, the same trust as today's `cl:load` of `scripts/<selector>.lisp`. A package is not a sandbox. A script that interns into `agent-lisp` and `setf`s a runtime symbol-function, or that uses `sb-ext:without-package-locks`, can still affect the image, including other slots' calls into the runtime. `lock-package` on `agent-lisp` stops the accidental `defun` of an exported name. It does not stop a script that asks to bypass the lock. When that matters, the slot runs in another process of this same binary, with its own heap. Do not add a restricted readtable, a privilege drop inside SBCL, or a second interpreter to fake that boundary.

`delete-package` while a pool thread is inside that package's function is a memory-safety hazard, not only a Lisp error: the thread can be resolving a symbol the delete is uninterning. Severity: high. Mitigation: the draining flag and the busy wait specified above, and the cleanup `unwind-protect` that nils the pointers and clears `draining` only after `busy` is 0. Phase 1's one-thread-per-slot mailbox makes the wait a single in-flight think, not a set of them. CLEAR must not run `delete-package` on any other path that skips the wait. A non-returning think is not deleted; the process is respawned.

The loader skips `(in-package ...)` but still `eval`s every other form that passes the text search, with the default read eval. That is the same power `load-off-tick` has today, except the text search refuses a file that contains `define-alien-routine`, `define-alien-callable`, `*harvest-defs*`, or `HARVEST-BODY` before any `eval`. Hiding an alien macro inside `progn` is not a trusted-script exception. The search rejects the file. Do not widen the loader to a path the C layer did not resolve, and do not take a package name from the file.

Keys, login frames, and the view socket stay in the C layer. Lisp does not read the `.key` file and does not see MySQL. This design does not change that. `daemon.md`: the key is wiped after the login frame and is not copied into the image.

A script package is a name in the image. It is not written to `agent_log` as a secret. The log line is the package name and is operational, not a credential.

## Observability

No new logger, counter, or table.

The C clear line stays: `worker_note("clear slot %d %s %s\n", ...)` in `agent_layer_clear_begin`, which is the `clear slot <n> <selector> ready|not-ready` line `daemon.md` already specifies. Empty selector stays `-`.

On a successful `register-think`, the runtime calls the existing `%agent-log` at level 1. `agent_log` ignores the level (`agentworker/log.c`, `(void)level`) and splits the text in `split_line`: the first word is the action; a second word is a command only when it is a decimal that fits an unsigned 16-bit (`fits_command`, at most 5 digits). The line is therefore:

```text
package AGENT-SLOT-<slot>-<generation>
```

Action `package`, no command, the name in the comment. The second word must not be a bare integer or `split_line` will store it as `command` and the following word as `target`. The slot number is inside the name, not a second word. One line per successful registration, including a reload. A `delete-package` failure uses the same path, action `package`, comment naming the slot and that the delete failed, again with a non-numeric second word.

The drain wait logs two more lines through the same `%agent-log`, again with a non-numeric second word:

```text
drain slot-<n> begin
drain slot-<n> end
```

`slot-<n>` is not a decimal, so `fits_command` does not take it as `command`. `begin` and `end` are the comment. The begin line is the signal that lisp-main is blocked in `condition-wait`. The end line is written only if the wait returns. No end line means the think has not returned; respawn the process. Do not add a timeout that deletes the package. The `worker_note` clear line is already printed before this wait and does not mean the wait finished.

lisp-main's `io_slot` is -1 (`slot.c`). `agent_current_slot` then returns `alien_slot`, which defaults to 0. A package line emitted from lisp-main can therefore stamp slot 0's view versions. The package name in the text is the source of truth for which slot was loaded. Do not add an alien whose only job is to set `alien_slot` for this line.

GC samples, mailbox-full, and the existing `agent-lisp-gc-sample-impl` counters stay the way to decide whether a worker is too crowded. The response to that is another process of this binary, not a new meter.

## Rollout Plan

1. Land PR 1 on `code`. That change includes the architecture notes. Do not land them earlier, and do not land them only on `docs`. Do not land family registration in that PR.
2. Run `load-check` (below) before saving the core. Rebuild `build/agent.core`. The Makefile rule for the core depends on `lisp/image.lisp` only. `load-check` is a separate target and is not an input to that rule. A worker already running keeps the previous image mapped until the host respawns it. Script edits are not visible to an old image, because the old image still has `*harvest-defs*` and `cl:load`.
3. The resolved script file must be the post-change `harvest.lisp` before the new core serves traffic. A new core pointed at the pre-change file hits the text search and returns LOAD status 1. It must not eval `install-harvest-defs`. This design does not edit `/home/gamed`. Replacing the file the worker already resolves is an operator step outside the repository diff. If that file is still the old text, leave the old core in place.
4. Restart is the host's existing reap/spawn of `agentworker`. This document does not restart anything.
5. After the new core is what the worker maps, and the resolved file is the new script, run the phase-1 regression: two or three slots of harvest, and the harvest loop completes for each (`phase1-multi-script.md`). Then GM `unload` and `load` of one slot only. That slot picks up a cursor edit. Another slot's `note-reject` is a different function object. An alien change still requires a new core, because the aliens live in `image.lisp`.
6. Rollback is the previous `agent.core` plus the previous script file. The ring opcodes did not change. CLEAR status 1 is new and an old host already logs any non-zero status without marking the slot clear. Rollback does not need a catalog migration.
7. There is no feature flag. A new harvest tail calling `register-think` against an old core fails the load with status 1, slot not ready, process up. The unsafe mix is the other way: new core, pre-change file. That mix is status 1 from the text search, with no alien expanded. Ship the core and the script text together. Do not auto-clear on status 1.
8. Family frame layouts, caste-package loading, and spawn/death are not in this rollout. They wait on phase 2a.

Risks:

| Risk | Severity | Mitigation |
| --- | --- | --- |
| `delete-package` under an in-flight think | High | Drain flag, wait for `busy` == 0, then delete. Cleanup is an `unwind-protect`. Do not post CLEAR to the pool. If the wait is abandoned while `busy` is non-zero, do not delete and do not reply status 0. |
| New core loads today's `harvest.lisp` and evals aliens again | High | Text search before any `eval`. Status 1, no package, no expansion. Car check is only a second line. |
| Load failure leaves a package because `register-think` never stored it, and CLEAR will not call Lisp unless `ready` | High | `unwind-protect` sets `*package*` back to `agent-lisp`, then `delete-package`s the package that `make-package` created, stored or not. |
| `clear-slot` or `delete-package` signals, `draining` stays set, host is told status 0 | High | Cleanup `unwind-protect` nils pointers, deletes, and clears `draining` only after `busy` is 0. `handle_clear` replies 0 only after that cleanup and `clear_finish`. |
| A think never returns, lisp-main is stuck for every slot | Medium | No timeout that deletes. Log `drain slot-<n> begin`. No end line means respawn the process. |
| `(in-package #:agent-lisp)` honored | High | Loader skips that form. Do not use `cl:load` for slot scripts. |
| One fasl shared by three slots | High | Loader reads source and evals. Do not `compile-file` the script. |
| Script `defun`s a runtime export | Medium | `lock-package` on `agent-lisp`. The lock signals at `eval`. Real isolation is another process. |
| Hostile or confused intern into `agent-lisp` | Medium, accepted | Not a sandbox. Second process of the same binary. |
| `delete-package` signals because something uses the package, or because `*package*` is the victim | Low | Set `*package*` to `agent-lisp` first. Then the `continue` restart. On failure drop the pointer and use the next generation. |
| Package or drain log line mis-parsed as a command code | Low | Non-numeric second word, as specified. |
| Family `mod` shares a mailbox and the slot `busy` bit does not cover that think | High if implemented that way | Not in this plan. The family section pins by ordinal, overflows onto the last mailbox without `mod`, and deletes only after that caste package's own `busy` is 0. |
| Old core left running after the PR | Medium | Status 1 until the worker is respawned on the new core. No silent share of `*agent-think*`. |

## Open Questions

None for the phase-1 package split. The package name is `AGENT-SLOT-<slot>-<generation>`. `register-think` takes `(slot think clear)` and is called from the script tail, not filled in by a string lookup of `harvest-dispatch`.

Family wire layouts are not a question this document is asking anyone to answer inline. They are the existing TBD at `protocol/docs/architecture/phase2a-family-protocol.md` line 29 (snapshot, command, result, reject, capability-request, delta, and spawn/death bytes). That TBD blocks per-actor views and spawn frames. No PR below depends on it, and this design does not invent the bytes. `family-demux-gaps.md` already locks where `actor_id` must appear. Repeating that list is not a layout.

## References

- `agent/lisp/image.lisp` — package `agent-lisp`, `call-dispatch`, `load-off-tick`, `agent-lisp-handle-start-impl`, pool mailboxes.
- `agent/lisp/scripts/harvest.lisp` — `*harvest-defs*`, alien block, `*rows*`, `harvest-dispatch`, tail `setf` of the two globals.
- `agent/agentworker/lisp_worker.c` — `handle_load`, `handle_clear`, `pump_inbound`. LOAD and CLEAR stay off the pool.
- `agent/agentworker/login.c` — `agent_layer_on_load` status 3 when occupied, clear line, `clear_finish`, phase-1 login type forced to 2.
- `agent/agentworker/script.c` — `find_script`, `resolve_family` (`demux deferred`, first caste only), `agent_load_set` / `agent_take_clear`.
- `agent/agentworker/slot.c` — `agent_current_slot`.
- `agent/agentworker/map.c`, `agent/agentworker/command.c` — `*_slot` wrappers set `alien_slot` and call one C implementation.
- `agent/agentworker/lisp_runtime.c` — `agent_c_entries`, callable exports.
- `agent/include/agent.h`, `agent/include/lisp_plane.h`, `agent/include/agent_lisp.h` — aliens, opcodes, the do-not list.
- `agent/Makefile` — `build/agent.core` depends on `lisp/image.lisp`.
- `agent/docs/architecture/phase1-multi-script.md` — slots, opcodes, status codes. Thread-per-script sentence superseded.
- `agent/docs/architecture/gm-load-unload.md` — GM `slots`, `unload`, `load`. No auto-clear.
- `agent/docs/architecture/daemon.md` — same lisp worker sends login type 2 or 3. No family-worker binary.
- `agent/docs/architecture/family-demux.md`, `family-demux-gaps.md` — locked roster and `actor_id` rules. Kept.
- `agent/docs/architecture/phase2b-worker-demux.md` — one connection per slot; `caste_id` selects it. No Lisp thread per caste.
- `agent/docs/architecture/phase3-roster-desire.md` — spawn and death are frames. Row attach, not a new process.
- `protocol/login/login.h` — `PROTO_LOGIN_AGENT` 2, `PROTO_LOGIN_AGENT_FAMILY` 3.
- `protocol/docs/architecture/phase2a-family-protocol.md` — frame bytes TBD. Not decided here.
- `agent/docs/architecture/evolution.md` — a generated script must enter through a fresh package, later.

## Key Decisions

1. **One binary, one image.** Singleton and family are modes of `agentworker`. A private heap is a second process of that binary, spawned the way `plane_spawn` already spawns a worker. Rationale: the host, the rings, and `daemon.md` already have one worker program; a second program would fork the alien table and the core for a boundary SBCL already provides as a process.

2. **Packages, not symbol suffixes and not threads.** A phase-1 slot load `make-package`s `AGENT-SLOT-<slot>-<generation>` and evals source with `*package*` bound there. The generation is never reused, so a reload does not collide with a `delete-package` that has not dropped the old name. Rationale: a new package is a new set of symbols, so `defvar` initializes and `defun` does not replace another slot. A suffix pass misses helpers and re-enters `define-alien-routine`. A thread does not create a namespace.

3. **The script tail calls `register-think` with `(slot think clear)`.** The loader does not look up an entry name. Rationale: scripts do not share one entry symbol. Harvest registers `#'harvest-dispatch` and `#'clear-slot`. The slot must be the slot being loaded.

4. **`(in-package ...)` in a script file is skipped, not obeyed.** The form may stay for the editor. Rationale: honoring it puts every copy back in `agent-lisp`, which is the bug.

5. **Do not `compile-file` the script.** Read and `eval`. Rationale: a fasl freezes compile-time symbol identity. Three loads of one fasl are one program.

6. **Aliens are defined once, in `agent-lisp`, and the package is locked.** Scripts do not define them. The loader rejects a file whose text contains `define-alien-routine`, `define-alien-callable`, `*harvest-defs*`, or `HARVEST-BODY` before any `eval`, because today's harvest hides the macros inside a comment that `install-harvest-defs` evals. A top-level car check is only a second line. The first PR moves the wrappers harvest calls. `agent.core` is rebuilt when that PR lands, and not for a later script-only edit. A new core must not be served the pre-change file; that mix returns status 1 and expands nothing. Rationale: the harvest comment states that a second alien definition in the image loses an SBCL GC invariant. The lock signals when a `defun` of an export is eval'd. It is not the isolation boundary.

7. **`call-dispatch` funcalls the slot's think function.** It binds `*think-slot*` and `*think-caste*` and does not read `*agent-think*`. Those two globals are removed. Rationale: a global hook is last-load-wins.

8. **CLEAR waits until that slot's think has returned, then `delete-package`, and the cleanup is an `unwind-protect`.** LOAD and CLEAR stay on lisp-main. Opcodes 3 and 4 still fail in `call-dispatch`. The wait is outside the protect. If the wait is abandoned while `busy` is non-zero, `draining` stays set, the package is not deleted, and the host is not told status 0 (`handle_clear` replies 1 and skips `clear_finish`). Rationale: one mailbox per slot already means one in-flight think; today's callable returns 1 on any error and `handle_clear` ignores that return, which would wedge the slot while GM sees success. The loader's own `unwind-protect` sets `*package*` to `agent-lisp` and deletes the package `make-package` created even when `register-think` never stored it, because a not-ready slot's CLEAR does not call Lisp.

9. **No auto-clear.** A second LOAD while `occupied` stays status 3. LOAD statuses are unchanged. CLEAR status 1 is only the abandoned drain. Rationale: the host contract in `login.c` and `daemon.md` is unchanged for the success path and for a duplicate LOAD. Package install is additive on the success path only.

10. **Family is the same image, and it is not a PR in this plan.** One connection per slot, type 2 or type 3, no `actor_id` rows at login. The connection model is `phase2b-worker-demux.md`, not a single family socket and not one Lisp thread per caste. Wire bytes stay the phase 2a TBD, so this plan does not schedule a PR that would have to invent them. The package constraints that still hold are: aliens once, no thread per caste, no second worker binary, and an empty roster does not by itself delete the running script.

11. **Trusted scripts.** A package does not contain a hostile `intern`. Another process does. Rationale: the files are the operator's scripts, loaded the way `cl:load` loads them today. Pretending otherwise would produce a sandbox that does not hold.

12. **Logging stays `agent_log` and `worker_note`.** One `package AGENT-SLOT-<slot>-<generation>` line on register. Drain logs `drain slot-<n> begin` and `drain slot-<n> end`. The clear line is untouched and is not the end of the wait. Rationale: `split_line` already parses that shape, and a new meter is out of scope.

## PR Plan

### PR 1 — Load each singleton slot into its own package

- **Files / components:** `agent/lisp/image.lisp`, `agent/lisp/scripts/harvest.lisp`, `agent/lisp/load-check.lisp` (new, not loaded by the core rule), `agent/Makefile` (a `load-check` target that is not a dependency of `build/agent.core`), `agent/agentworker/lisp_worker.c` (`handle_clear` uses the callable's return), `agent/agentworker/layer.h` (CLEAR status 1). On `code`, in the same change: `agent/docs/architecture/phase1-multi-script.md`, `agent/docs/architecture/phase2b-worker-demux.md`, `agent/docs/architecture/daemon.md`. `agent/AGENTS.md` says `code` is the source of truth for the programs and the notes. Do not put these notes only on `docs`. Rebuild `build/agent.core` when the PR lands. No catalog change. No new ring opcode.
- **Dependencies:** none.
- **Description:** Add the slot vector, `register-think`, and the source loader. Before any `eval`, reject a file whose text contains `define-alien-routine`, `define-alien-callable`, `*harvest-defs*`, or `HARVEST-BODY`. Skip top-level `in-package`. Evaluate `:load-toplevel` and `:execute`. Bind `*load-pathname*` and `*load-truename*` to pathnames. `unwind-protect` restores `*package*` to `agent-lisp` and `delete-package`s the new package on every failed exit, including a missing `register-think` and a read error before it was stored. Point `call-dispatch` at the slot think function and remove `*agent-think*` and `*slot-clear*`. Move the alien wrappers harvest calls into `image.lisp` and export them. `narrate-line` always calls `%agent-log-narrate`. Lock `agent-lisp`. CLEAR waits outside an `unwind-protect` that deletes only after `busy` is 0; an abandoned wait returns 1 and does not `clear_finish`. Rewrite the harvest tail onto `register-think`, delete the guarded block and the alien forms, and do not leave the four rejected spellings in the file. A type-2 START uses this loader on slot 0. Do not add `register-caste`, `*think-actor*`, or a family branch.

  Notes, in this same change, so they cannot merge while the image still has `*agent-think*`: the thread sentence in `phase1-multi-script.md` is already replaced; do not put it back. Replace the `load-off-tick` / `*slot-clear*` sentences, including the new CLEAR status 1. `phase2b-worker-demux.md` already dropped "one Lisp thread per caste script"; do not put it back. In `daemon.md`, leave the login sentence that one lisp worker sends type 2 or 3, and replace the `*slot-clear*` funcall wording with the slot clear function plus `delete-package`. State that a private heap is another `agentworker` of the same binary. Do not claim a family roster is implemented. Do not reintroduce a family-worker binary.

  `load-check` is a throwaway SBCL process: `--load lisp/image.lisp` then `--load lisp/load-check.lisp`, and it must not call `save-image`. It asserts three things. A temp file containing `define-alien-routine` (and one containing `HARVEST-BODY`) returns failure with no `AGENT-SLOT-*` package and without a new alien function. A temp file with a reader error before `register-think` leaves that generation's name unregistered. Two loads of the post-change harvest into slot 0 and slot 1 produce `note-reject` symbols that are not `eq`; clearing and loading slot 1 changes slot 1's symbol and not slot 0's. The phase-1 bar, run after the core is what the worker maps, is still that harvest completes for each slot.

### Not scheduled

Family loading, per-actor demux, and spawn/death are not pull requests in this plan. `phase2a-family-protocol.md` has not specified the frame bytes, and a PR that told an engineer to add `actor_id` without widths, versioning, or a rule for the system frame would be that invention. The withdrawn family section above is not a build order. The connection model is the phase 2a and phase 2b notes. Do not describe either as a small follow-on to PR 1.
