/* Aliens the pool calls. Lisp never touches the socket or MySQL.
   A dropped object file is an undefined alien at the call. */
#ifndef AGENT_H
#define AGENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct agent_object {
    uint64_t object_id;
    int32_t x;
    int32_t y;
    uint32_t designation_id;
    uint64_t actor_id;
};

/* 0 copied a new generation. 1 unchanged, or no frame yet. */
int agent_map_copy(uint8_t *dst, int dst_len,
                   int32_t *width, int32_t *height,
                   uint32_t *generation);

int agent_view_objects(struct agent_object *dst, int cap, int32_t *count,
                       uint32_t *generation);

int agent_self(int32_t *x, int32_t *y, uint64_t *actor_id,
               int32_t *carrying, uint32_t *generation);

int agent_view_cargo(uint64_t *object_ids, int cap, int32_t *count,
                     uint32_t *generation);

/* 0 queued, 1 arrived, 2 no route, 3 full.
   The no-token entry points do not send. token_len 0 is illegal. */
int agent_command_move_to(uint64_t object_id);
int agent_command_move_to_token(uint64_t object_id, const char *token);

/* 0 queued, 3 full, 4 unknown id. */
int agent_command_harvest(uint64_t object_id);
int agent_command_deposit(uint64_t object_id);
int agent_command_harvest_token(uint64_t object_id, const char *token);
int agent_command_deposit_token(uint64_t object_id, const char *token);

/* 0 queued. move-to also returns 1 already in range, and 2 when the
   actor cell, the goal, or the view is missing, the window has no
   step, or the text is bad. A blocked window sends nothing. harvest
   and deposit return 4 when not afforded. 3 the ring is full. A
   queued move-to is one cardinal PROTO_VIEW_COMMAND and does not
   name the target id. harvest and deposit still queue
   PROTO_VIEW_CAPABILITY. actor_id is the body the header names. */
int agent_command_capability_actor(uint64_t actor_id, const char *text,
                                   const char *affordance, uint64_t target,
                                   const char *token);

/* 1 copied an echoed RESULT or REJECT. 0 if none is waiting.
   kind 1 is RESULT and code is result_code.
   kind 2 is REJECT and code is the reject reason.
   dst is NUL-terminated. token_len is the echoed length.
   world_version and agent_version are the RESULT counters.
   A REJECT stores 0, 0. */
int agent_echo_take(char *dst, int dst_len, int *token_len, int *kind, int *code,
                    uint64_t *world_version, uint64_t *agent_version);

/* Published snapshot counters. Both are 0 when no view has been published. */
void agent_view_versions(uint64_t *world_version, uint64_t *agent_version);

/* 0 queued, 1 dropped. The seven narrating columns are NULL.
   actor_id and entity_id are NULL. */
int agent_log(int level, const char *text);

/* 0 queued, 1 dropped. A null or empty string stores SQL NULL.
   have_revision, have_request_seq, have_actor, and have_entity are 0
   to store SQL NULL. actor_id is the mind. entity_id is the body. */
int agent_log_narrate(int level, const char *text,
                      const char *sketch_id,
                      const char *cursor,
                      unsigned revision, int have_revision,
                      const char *resume_token,
                      const char *reject_reason,
                      const char *affordance_id,
                      unsigned long long request_seq, int have_request_seq,
                      unsigned long long actor_id, int have_actor,
                      unsigned long long entity_id, int have_entity);

/* 0 queued, 1 dropped. One row in agent_error_log. No mind is stored. */
int agent_log_error(const char *text);

/* One stderr line through worker_note. Not a database row. */
void agent_worker_note(const char *line);

/* 0 filled, 1 none. */
int agent_script_path(char *dst, int dst_len);

/* Slot forms. slot 0 is what the unsuffixed entry points use.
   The calling thread's alien slot is set for the rest of the call. */
int agent_map_copy_slot(int slot, uint8_t *dst, int dst_len,
                        int32_t *width, int32_t *height,
                        uint32_t *generation);
int agent_view_objects_slot(int slot, struct agent_object *dst, int cap,
                            int32_t *count, uint32_t *generation);
int agent_view_cargo_slot(int slot, uint64_t *object_ids, int cap,
                          int32_t *count, uint32_t *generation);
/* 0 wrote *count. 1 the slot or the pointer is unusable. */
int agent_roster_count_slot(int slot, int32_t *count);
/* 0 wrote the body in that stable slot. 1 the slot is empty, the index
   is past the table, or a pointer is missing. Empty slots are not packed. */
int agent_roster_at_slot(int slot, int32_t index, uint64_t *actor_id,
                         uint64_t *object_id);
/* 0 filled x, y, carrying, generation for actor_id. carrying is that
   actor's row count, or 0 when the actor has no row.
   1 no view, or that actor is not an object. */
int agent_self_actor_slot(int slot, uint64_t actor_id, int32_t *x, int32_t *y,
                          int32_t *carrying, uint32_t *generation);
int agent_command_move_to_token_slot(int slot, uint64_t object_id, const char *token);
int agent_command_harvest_token_slot(int slot, uint64_t object_id, const char *token);
int agent_command_deposit_token_slot(int slot, uint64_t object_id, const char *token);
int agent_command_capability_actor_slot(int slot, uint64_t actor_id, const char *text,
                                        const char *affordance, uint64_t target,
                                        const char *token);
int agent_echo_take_slot(int slot, char *dst, int dst_len, int *token_len,
                         int *kind, int *code,
                         uint64_t *world_version, uint64_t *agent_version);
void agent_view_versions_slot(int slot, uint64_t *world_version, uint64_t *agent_version);
void agent_view_clock_slot(int slot, uint64_t *sim_tick, uint64_t *generation);

/* That body's front. 0 copied. 1 no front, or the generation is unchanged
   for the map copy. */
int agent_map_copy_actor_slot(int slot, uint64_t actor_id, uint8_t *dst, int dst_len,
                              int32_t *width, int32_t *height, uint32_t *generation);
int agent_view_objects_actor_slot(int slot, uint64_t actor_id, struct agent_object *dst, int cap,
                                  int32_t *count, uint32_t *generation);
int agent_view_cargo_actor_slot(int slot, uint64_t actor_id, uint64_t *object_ids, int cap,
                                int32_t *count, uint32_t *generation);
void agent_view_versions_actor_slot(int slot, uint64_t actor_id, uint64_t *world_version,
                                    uint64_t *agent_version);
void agent_view_clock_actor_slot(int slot, uint64_t actor_id, uint64_t *sim_tick,
                                 uint64_t *generation);
/* Seal staged capability commands into one PROTO_VIEW_COMMANDS item.
   0 sealed, including an empty stage. 3 the outbound ring is full.
   The slot form selects the think's connection. */
int agent_command_flush(void);
int agent_command_flush_slot(int slot);

/* Set on lisp-main before a script load. Not used on the tick path. */
int agent_load_slot(void);
int agent_load_caste(void);
int agent_load_identity(char *dst, int dst_len);
/* 0 a clear is pending and *slot was filled. 1 nothing is pending. */
int agent_take_clear(int *slot);

/* 0 wrote an object and its cell. 1 none.
   Designation 0 matches any object. required 0 keeps every match.
   A non-zero required keeps objects that have every one of those
   bits. The distance is Chebyshev. A tie keeps the lower object id.
   A belief-map cache is searched when this connection has one.
   Otherwise the published 9x9 is searched. acquire-target measures
   from this connection's body and passes required 0. */
int agent_acquire_target(uint32_t designation, uint64_t *object_id, int32_t *x, int32_t *y);
int agent_find_nearest(uint32_t designation, int32_t from_x, int32_t from_y, uint32_t required,
                       uint64_t *object_id, int32_t *x, int32_t *y);
/* The slot forms select the think's connection. forget returns 0
   when the cache is absent or the id is already gone. */
int agent_find_nearest_slot(int slot, uint32_t designation, int32_t from_x, int32_t from_y,
                            uint32_t required, uint64_t *object_id, int32_t *x, int32_t *y);
/* 0 stored. 1 no cache, id 0, or count above the pack cap.
 * The slot may still be loading. An empty pack passes NULL items.
 */
int agent_belief_set_pack(uint64_t object_id, uint32_t count, uint32_t cap,
			  const uint64_t *item_id, const uint32_t *item_kind,
			  const int32_t *item_qty);
/* 0 found. 1 none. Nearest designation whose remembered pack has
 * room. Before the cache is ready this is 1. The 9x9 is not searched.
 */
int agent_find_open_slot(int slot, uint32_t designation, int32_t from_x, int32_t from_y,
			 uint64_t *object_id, int32_t *x, int32_t *y);
int agent_belief_forget_slot(int slot, uint64_t object_id);

/* Inbound desire. The callback runs on lisp-main. The spans are valid
 * only until it returns. lens and ptrs describe constraint_n symbols.
 * A symbol may contain a zero byte. NULL unbinds. Returns 0. */
typedef void (*agent_desire_fn)(const uint8_t *token, uint16_t token_len,
                                const uint8_t *goal, uint16_t goal_len,
                                uint16_t constraint_n, const uint16_t *lens,
                                const uint8_t *const *ptrs, uint8_t compulsion);
int agent_desire_bind(void *fn);

/* Inbound inspect request. The callback runs on lisp-main. The token
 * span is valid only until it returns. NULL unbinds. Returns 0. */
typedef void (*agent_inspect_request_fn)(uint64_t actor_id, uint64_t from_account,
					 uint8_t kind, const uint8_t *token,
					 uint16_t token_len);
int agent_inspect_request_bind(void *fn);

/* 0 queued a PROTO_VIEW_INSPECT whose from_actor_id is actor_id.
 * Non-zero writes nothing: empty roster, actor not admitted on this
 * connection, bad length, or a full outbound queue. to_account 0 is
 * still queued. The slot form selects the think's connection. */
int agent_inspect(uint64_t actor_id, uint64_t to_account, int kind,
                  const void *token, unsigned token_len,
                  const void *body, unsigned body_len);
int agent_inspect_slot(int slot, uint64_t actor_id, uint64_t to_account, int kind,
                       const void *token, unsigned token_len,
                       const void *body, unsigned body_len);

#ifdef __cplusplus
}
#endif

#endif
