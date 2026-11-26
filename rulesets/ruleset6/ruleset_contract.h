/* Agent contract for one linked ruleset.
 *
 * The simulation contract stays in protocol rulesets/ruleset_contract.h.
 * The client presentation contract stays in the client tree. This
 * header does not redefine either struct. A ruleset includes this
 * header. The worker framework does not define a second copy.
 * docs/architecture/ruleset.md.
 *
 * The snapshot carries ruleset_id. 6 is ruleset6.
 * Registration is the explicit export. There is no constructor
 * and no linker-only table. AGENT_RULESET_VERSION is the shape of
 * struct agent_ruleset, not the snapshot id.
 *
 * Ruleset 6 adds the viewport at the end of the observed image.
 * origin is the world coordinate of local (0,0). Cells stay in
 * world coordinates. cell_watermark[i] matches cells[i]. An
 * image with no window leaves have_window at 0.
 */
#ifndef AGENT_RULESET_CONTRACT_H
#define AGENT_RULESET_CONTRACT_H

#include "view/view.h"

#include <stdint.h>

#define AGENT_RULESET_VERSION 2u

struct agent_cursor {
    const uint8_t *p;
    const uint8_t *end;
};

struct agent_afford {
    uint16_t action_id;
    uint16_t target_count;
    uint32_t reserved;
    struct proto_afford_target targets[PROTO_MAP6_AFFORD_TARGETS];
};

/* Cells and objects are protocol records. affords, cargo_id, and
   cargo_kind are this account only. cargo_kind[i] is the designation
   of cargo_id[i]. actions lists the affordance action ids. A full
   snapshot copies the ACTIONS frame. A delta has no ACTIONS frame,
   so the apply rebuilds this list from the affordance rows. */
struct agent_observed {
    struct proto_map_cell cells[PROTO_VIEW_MAX_CELLS];
    struct proto_map_object objects[PROTO_VIEW_MAX_OBJECTS];
    uint32_t cell_count;
    uint32_t object_count;
    uint64_t generation;
    uint32_t ruleset_id;
    uint32_t flags;
    uint64_t sim_tick;
    uint64_t world_version;
    uint64_t agent_version;
    struct agent_afford affords[PROTO_MAP6_AFFORD_ACTIONS];
    uint32_t afford_count;
    uint64_t cargo_id[PROTO_MAP6_CARGO_CAP];
    uint32_t cargo_kind[PROTO_MAP6_CARGO_CAP];
    uint32_t cargo_count;
    uint16_t actions[PROTO_VIEW_MAX_ACTIONS];
    uint32_t action_count;
    int have_window;
    int32_t origin_x;
    int32_t origin_y;
    uint64_t publisher;
    uint64_t world_gen;
    uint64_t cell_watermark[PROTO_VIEW_MAX_CELLS];
};

struct agent_ruleset {
    uint32_t version;
    const char *name;
    uint32_t id;
    int (*fits)(const struct agent_observed *view);
    /* 0 consumed the tail. 1 the cursor ran short. -1 the tail is bad.
       On 0 the cursor p is the first byte after the tail. */
    int (*read_tail)(struct agent_cursor *in, struct agent_observed *view,
                     uint64_t account);
    int (*project)(const struct agent_observed *view, uint8_t *cells, int cap,
                   int32_t *width, int32_t *height);
    /* 0 one step filled. 1 already in range. 2 no route.
       from and to are world coordinates. */
    int (*next_step)(const struct agent_observed *view,
                     int32_t from_x, int32_t from_y,
                     int32_t to_x, int32_t to_y,
                     struct proto_action *out);
    /* 0 filled. 4 the target is not in the published set. */
    int (*fill_harvest)(const struct agent_observed *view, uint64_t object_id,
                        struct proto_action *out);
    int (*fill_deposit)(const struct agent_observed *view, uint64_t object_id,
                        struct proto_action *out);
    /* 0 filled. 4 the target is not in the published set. Withdraw
     * names an item the affordance already lists, the same way
     * harvest names a corpse. No caller sends it yet.
     */
    int (*fill_withdraw)(const struct agent_observed *view, uint64_t object_id,
                         struct proto_action *out);
};

#endif
