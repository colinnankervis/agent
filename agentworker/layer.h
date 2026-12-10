/* Internal door between the worker's C files.
   Lisp sees only the aliens in include/agent.h. */
#ifndef AGENT_LAYER_H
#define AGENT_LAYER_H

#include "ruleset_contract.h"

#include <stdint.h>

void agent_ruleset_announce(void);
/* A pthread SBCL did not create must not receive a GC signal. */
void agent_block_signals(void);
const struct agent_ruleset *agent_ruleset_for(uint32_t id);

#define AGENT_SLOT_MAX 8

void agent_layer_configure(const char *cnf, const char *game,
                           const char *database, const char *core);

/* Called before configure. connections and slots are clamped to 1..AGENT_SLOT_MAX.
   slots is never larger than connections. */
void agent_layer_set_limits(int connections, int slots);
int agent_layer_connections(void);
int agent_layer_slots(void);

/* 0 HELLO completed and the script path is stored. 1 the file is missing.
   2 login failed or HELLO timed out. 3 bad slot, duplicate, bad type, a
   bad caste name, or over the limit. The process stays up. The slot is
   not marked ready here. key is the key file name. script is
   scripts/<script>.lisp. caste_name is the display name, such as
   harvest-1. wire_type is login type 2. caste is caste.id, or 0 when
   there is no database row. */
int agent_layer_on_load(int slot, int caste, int wire_type,
                        const char *key, const char *script,
                        const char *caste_name);
/* Copies the key identity and the display name stored for this slot.
   0 both were copied. -1 the slot or a buffer is unusable. */
int agent_gate_names(int slot, char *agent, size_t agent_n, char *caste,
                     size_t caste_n);
/* caste.id of the calling thread's slot when it is at least 1. 0 otherwise. */
int agent_layer_caste(void);
void agent_layer_mark_ready(int slot);

/* Logs the clear line. 0 and *unload is 1 when the script was loaded.
   3 the slot index is outside 0..nslots-1. */
int agent_layer_clear_begin(int slot, int *unload);
/* Close the connection, wait until the socket thread is parked, drop
   that slot's echoes, commands, and view, and forget the selector. */
void agent_layer_clear_finish(int slot);

void agent_layer_shutdown(void);

int agent_current_slot(void);
void agent_alien_slot_set(int slot);
void agent_io_slot_set(int slot);

void agent_view_reset_slot(int slot);
void agent_command_reset_slot(int slot);
/* Drop one actor's stall count and cardinal ban. */
void agent_steer_forget(int slot, uint64_t actor_id);
/* Ban one cardinal until that actor's published generation changes.
   W, A, S, and D are stored. Any other action is ignored. */
void agent_steer_reject(int slot, uint64_t actor_id, uint16_t action_id);
void agent_echo_reset_slot(int slot);

void agent_load_set(int slot, int caste, const char *identity);
void agent_request_clear(int slot);
/* 0 the path is stored. 1 the file is missing. Does not open the database. */
int agent_script_prepare(const char *selector);

void agent_session_set_account(uint64_t account);
uint64_t agent_session_account(void);

/* Roster filled only from PROTO_VIEW_ROSTER. PROTO_ACTOR_CAP stable
   slots. A birth takes the lowest free slot. A death clears it. */
#define AGENT_ROSTER_CAP PROTO_ACTOR_CAP
void agent_roster_reset(int slot);
/* 0 applied. -1 the slot or the op is unusable. A full roster ignores a birth. */
int agent_roster_apply(int slot, uint32_t op, uint64_t actor_id, uint64_t object_id);
int agent_roster_has(int slot, uint64_t actor_id);
/* 1 and *object_id is the body paired with actor_id. 0 when that actor
   is absent or the stored object id is 0. */
int agent_roster_object(int slot, uint64_t actor_id, uint64_t *object_id);
/* 1 and *actor_id is the earliest admitted actor. 0 when the roster is empty. */
int agent_roster_earliest(int slot, uint64_t *actor_id);
/* 1 when an admitted actor is in the view. Writes that actor and its cell. */
int agent_roster_self(const struct agent_observed *view, int32_t *x, int32_t *y,
                      uint64_t *actor_id);
/* 1 when actor's published afford row lists action on target. */
int agent_afford_has(uint64_t actor, uint16_t action, uint64_t target);
/* 1 when that actor's cargo row count is greater than 0. */
int agent_cargo_is(uint64_t actor_id);
/* The socket thread calls this after read_tail returns 0. Publish commits
   that stage with the view, or discards it when the generation is older. */
void agent_afford_stage_ready(void);

/* 0 stored or an older generation was ignored. -1 the view is unusable. */
int agent_view_publish(const struct agent_observed *view);
/* One bundle. begin, then one call per entry, then commit.
   commit copies the backs onto the fronts and advances the generation.
   A failed entry leaves the fronts. -2 means that actor has no slot. */
int agent_view_bundle_begin(uint64_t generation, uint32_t count);
int agent_view_bundle_snapshot(uint64_t actor_id, const struct agent_observed *view);
int agent_view_bundle_delta(uint64_t actor_id, const struct proto_view_delta *delta,
                            const uint8_t *ops, uint32_t op_bytes);
int agent_view_bundle_commit(void);
void agent_view_bundle_abort(void);
/* 0 copied that body's front. 1 no front for that actor. */
int agent_view_copy_actor(uint64_t actor_id, struct agent_observed *dst);
/* 0 copied the front stored at this roster index. 1 that index is empty. */
int agent_view_front_at(int index, struct agent_observed *dst);
/* 0 copied the published view. 1 nothing published yet. */
int agent_view_copy(struct agent_observed *dst);
/* 0 applied onto the published view. 1 left that view unchanged. */
int agent_view_apply_delta(const struct proto_view_delta *delta,
                           const uint8_t *ops, uint32_t op_bytes);
/* sim_tick and generation from the published view. Both are 0 when none. */
void agent_view_clock(uint64_t *sim_tick, uint64_t *generation);
/* world_version and agent_version from the published view. Both are 0 when none. */
void agent_view_versions(uint64_t *world_version, uint64_t *agent_version);
/* Same counters. When seek is non-zero and object_id is in the published
   objects or cargo with a non-zero designation, *kind is that designation
   and *have_kind is 1. Otherwise *have_kind is 0. world_version and
   agent_version are copied when a view is published, including a real 0.
   *have_versions is 0 when none is published. Any out-param may be NULL. */
void agent_view_log_stamp(uint64_t *sim_tick, uint64_t *generation,
                          uint64_t object_id, int seek,
                          uint32_t *kind, int *have_kind,
                          uint64_t *world_version, uint64_t *agent_version,
                          int *have_versions);

void agent_command_init(void);
void agent_command_kick(int slot);
/* 0 queued. 3 the ring is full. */
int agent_command_enqueue(const struct proto_action *action);
int agent_command_fd(void);
/* One outbound item. capability 0 is a binary proto_action.
   capability 1 carries the s-expression in text. The action's
   resume_token is what remember_sent records. */
struct agent_outbound {
    int capability;
    int commands; /* 1: pop left a PROTO_VIEW_COMMANDS payload in the slot */
    struct proto_action action;
    uint32_t text_len;
    uint8_t text[PROTO_CAPABILITY_MAX];
};
/* Socket thread, after popping a commands item. 1 filled the pointers. */
int agent_command_bundle(const uint8_t **bytes, uint32_t *nbytes,
                         const struct proto_action **acts, uint32_t *nact);
/* 1 wrote one item and removed it. 0 the queue is empty. */
int agent_command_pop(struct agent_outbound *out);

void agent_log_configure(const char *cnf, const char *database);
void agent_log_start(void);
void agent_log_stop(void);
void agent_log_set_agent(long long agent_id, int known);
/* Same row as agent_log_error. have_actor and have_entity are 0 to store
   SQL NULL. A zero id is stored as NULL. Not an alien. */
int agent_log_error_ids(const char *text,
                        unsigned long long actor_id, int have_actor,
                        unsigned long long entity_id, int have_entity);
/* One agent_log row for a roster death. A slot clear does not call this. */
void agent_log_life(uint64_t actor_id, uint64_t entity_id);

void agent_script_configure(const char *cnf, const char *database, const char *core);

#endif
