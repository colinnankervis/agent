# Worker map copy

Bulk world state does not cross the supervisor ring. The ring is administration: start, stop, "think now," stats, and small results. The agent's connection lives inside the worker. Lisp calls C. The socket thread does not call Lisp.

## Goal

One `agentworker` is one process and one SBCL image. It has one view connection per slot. That socket is the connection the worker's C layer opened for the slot, type `PROTO_LOGIN_AGENT` (2). A type 3 frame is refused. Map copy is per connection. The supervisor does not own it. A pool thread already inside a task copies the latest map into storage Lisp owns, decides against that copy, and hands a POD decision to the socket thread. A newer frame cannot change a cell under the decision.

## Decisions

- The C socket thread in the worker receives, parses, and publishes the latest map. It is an ordinary pthread. It does not allocate a Lisp object, set a Lisp slot, or call into the image.
- The reader fills a plain C buffer. A pool thread calls `agent_map_copy`, which copies bytes into a Lisp array that already exists. C does not construct the Lisp structure.
- The published frame is `generation`, `width`, `height`, and `cells` of `width * height` bytes, row-major, with the object list, self, and cargo copied beside it. The socket thread builds a private `agent_observed` outside the lock. `agent_view_publish` projects the grid and copies the siblings under `map_mu`. Capacity is `width * height` at most 4096. Two buffers. A third is rejected.
- `agent_map_copy` returns 0 when a new generation was copied and 1 when the generation is unchanged and nothing was written. Same generation means the task may return without rebuilding beliefs.
- The Lisp grid is a specialized byte array, allocated once and reused. Beliefs are ordinary heap structures built from that array after the copy. They are not pointers into the C buffer.
- A ring opcode still starts the work. The opcode means "think." The grid itself never travels in a `plane_msg`.
- The flip happens when a frame is complete, not on a shared timer. The pool thread does not flip. It copies front.
- `recv` stays outside `map_mu`. The socket thread owns back while filling it. The mutex is taken only to publish, after every byte is written, and only for the memcpy of front. Publishing a bare index with no mutex or atomic is not enough: the copy can observe a new index and a half-written grid.
- Call `agent_map_copy` at the start of a think task, then drop the lock before any belief update or tree walk.
- Intermediate frames may be dropped. A newer completed back may replace an unpublished one before the swap. The agent wants the latest grid, not every grid.
- Two buffers are enough. A third buffer is for a writer that must never block, not even for a memcpy. This copy is short.
- One thread owns the socket file descriptor. It waits in `poll` on the socket and on an eventfd the pool wakes when a decision is queued. It does not sit in a blocking `recv`.
- Several pool threads may enqueue. `send_mu` covers the push and the pop only. `send` and `recv` stay outside it. A full decision queue returns failure. The pool thread does not sleep inside `send`.
- `map_mu` and `send_mu` are never held together. `lisp-main` is on neither lock. It keeps moving ring slots. The socket thread never calls `lisp-main`.
- The outbound slot is one `proto_action`, not a Lisp list. Walking cons cells from C is rejected. Harvest sends a caste capability: a CAP1 header plus the s-expression. The action stored for the simulation uses the header actor and `seq` 0. The linked ruleset fills the step from that actor. The command queue holds 32 actions. `send_mu` covers the push and the pop. The socket thread drains an eventfd and sends outside that mutex. A full queue returns 3. The producer does not sleep. The older `agent_command_move_to`, `agent_command_harvest`, and `agent_command_deposit` aliens stay exported. The harvest script does not call them.

## Constraints

- A C thread that is not an SBCL thread must not allocate a Lisp object, `setf` a slot, or call into the image. The collector may run while that pthread is in `recv`.
- The Lisp array is pinned for the copy. C writes bytes and writes width, height, and generation through pointers. C never sees the Lisp structure that points at the array.
- The worker exports the unscoped copy and command aliens, and the slot-scoped aliens the script calls (`agent_map_copy_slot`, `agent_view_objects_slot`, `agent_view_cargo_slot`, `agent_roster_count_slot`, `agent_roster_at_slot`, `agent_self_actor_slot`, `agent_command_capability_actor_slot`, `agent_echo_take_slot`, and the slot clock and version reads). `agent_self` remains for the image. Harvest does not call it. A name the fasl calls that the worker does not export is an undefined alien at the call. Do not take `map_mu` while holding `roster_mu`.
- The supervisor still does not link SBCL, and still does not own this socket.

## Rejected

- [rejected] The socket thread building Lisp data.
- [rejected] A list of lists refreshed every frame.
- [rejected] Beliefs stored as pointers into the C buffer. The next frame reuses it.
- [rejected] The map traveling in a `plane_msg`.
- [rejected] Publishing front by a plain integer index with no release/acquire.
- [rejected] Holding `map_mu` across `recv` or across the decision tree.
- [rejected] Two threads in `send`, or two threads in `recv`, on the agent socket.
- [rejected] A pool thread blocked in `send`.
- [rejected] Handing a Lisp list to C.
- [rejected] A raw coordinate as the cognitive action. That sketch does not override the capability request.

## Interfaces

- `agent_map_copy(dst, dst_len, width, height, generation)` copies the published grid. 0 means a new generation. 1 means unchanged, nothing published, or a bad buffer. The generation Lisp sees is the low 32 bits. `agent_map_copy_slot` sets the calling slot and then calls it. Harvest skips the think on 1.
- `agent_view_objects`, `agent_self`, and `agent_view_cargo` copy the siblings from that same publish. `struct agent_object` is 32 bytes and `actor_id` is at offset 24. The slot-scoped object, cargo, roster, and self-actor reads are what the script uses for a named body.
- `agent_command_capability_actor_slot` returns 0 queued, 1 in range, 2 when the actor cell or the view is missing or the capability text is bad, 3 full, or 4 not afforded. A blocked window is queued. Move is not checked against the affordance table. Harvest and deposit are.
- Enqueue takes a `proto_action` and wakes the socket thread through an eventfd. The socket thread drains and sends a `VEW1` command frame.
- Lock order does not exist between `map_mu` and `send_mu`. Neither is taken while the other is held. `log_mu` is held with neither.
- Generation tells the pool thread whether the Lisp array changed.

## Out of scope

- A third map buffer.
- The supervisor ring as a map transport.
- Rendering. This is the copy the decision reads.
