/* A published view accepts a delta on its world version and
 * ignores a later delta that names the old base.
 */
#include "layer.h"
#include "ruleset_contract.h"
#include "view/view.h"

#include <stdio.h>
#include <string.h>

static int fails;

static void expect(int cond, const char *msg) {
    if (cond) {
        return;
    }
    fprintf(stderr, "fail: %s\n", msg);
    fails++;
}

static void fill_grid(struct agent_observed *view) {
    uint32_t i = 0;
    int y;
    int x;

    memset(view, 0, sizeof *view);
    for (y = 0; y < 10; y++) {
        for (x = 0; x < 10; x++) {
            view->cells[i].x = x;
            view->cells[i].y = y;
            view->cells[i].material_id = PROTO_TERRAIN_PLAINS;
            i++;
        }
    }
    view->cell_count = 100;
}

int main(void) {
    struct agent_observed view;
    struct proto_view_delta delta;
    struct proto_delta_op op;
    uint8_t ops[sizeof op + sizeof(uint64_t)];
    uint64_t id = 1;

    agent_ruleset_announce();
    fill_grid(&view);
    view.object_count = 1;
    view.objects[0].object_id = 1;
    view.objects[0].x = 6;
    view.objects[0].y = 3;
    view.objects[0].designation_id = 10;
    view.generation = 1;
    view.ruleset_id = 5;
    view.world_version = 7;
    view.agent_version = 2;
    expect(agent_view_publish(&view) == 0, "publish base");

    memset(&delta, 0, sizeof delta);
    delta.generation = 2;
    delta.op_count = 1;
    delta.ruleset_id = 5;
    delta.sim_tick = 2;
    delta.base_world_version = 7;
    delta.world_version = 8;
    delta.agent_version = 3;
    memset(&op, 0, sizeof op);
    op.code = (uint16_t)PROTO_DELTA_OBJECT_REMOVE;
    op.nbytes = (uint32_t)sizeof id;
    memset(ops, 0, sizeof ops);
    memcpy(ops, &op, sizeof op);
    memcpy(ops + sizeof op, &id, sizeof id);
    expect(agent_view_apply_delta(&delta, ops, (uint32_t)sizeof ops) == 0, "remove applies");
    expect(agent_view_copy(&view) == 0, "copy after remove");
    expect(view.object_count == 0, "deer gone");
    expect(view.world_version == 8, "world advanced");
    expect(view.agent_version == 3, "agent advanced");
    expect(view.generation == 2, "generation advanced");

    delta.generation = 3;
    delta.base_world_version = 7;
    delta.world_version = 9;
    expect(agent_view_apply_delta(&delta, ops, (uint32_t)sizeof ops) == 1, "stale base");
    expect(agent_view_copy(&view) == 0, "copy after reject");
    expect(view.object_count == 0, "deer stays gone");
    expect(view.world_version == 8, "world stays");
    expect(view.generation == 2, "generation stays");

    /* Stepping into range adds HARVEST on a delta. The action list
     * has to gain that id or the next harvest is refused locally
     * and the think waits forever for another generation.
     */
    {
        struct proto_afford_target target;
        uint8_t add[sizeof(struct proto_delta_op) + 16u + sizeof target];
        uint32_t add_n = 0;

        agent_session_set_account(42);
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, 42, 1) == 0, "admit harvest actor");
        fill_grid(&view);
        view.generation = 4;
        view.ruleset_id = 5;
        view.world_version = 10;
        view.agent_version = 1;
        view.object_count = 1;
        view.objects[0].object_id = 1;
        view.objects[0].x = 6;
        view.objects[0].y = 3;
        view.objects[0].designation_id = 10;
        view.afford_count = 1;
        view.affords[0].action_id = (uint16_t)PROTO_ACTION_W;
        view.affords[0].target_count = 1;
        view.affords[0].targets[0].entity_id = 1;
        view.action_count = 1;
        view.actions[0] = (uint16_t)PROTO_ACTION_W;
        expect(agent_view_publish(&view) == 0, "publish move-only");

        memset(&delta, 0, sizeof delta);
        delta.generation = 5;
        delta.op_count = 1;
        delta.ruleset_id = 5;
        delta.sim_tick = 5;
        delta.base_world_version = 10;
        delta.world_version = 10;
        delta.agent_version = 2;
        memset(&op, 0, sizeof op);
        op.code = (uint16_t)PROTO_DELTA_AFFORD_ADD;
        op.nbytes = 16u + (uint32_t)sizeof target;
        memset(&target, 0, sizeof target);
        target.entity_id = 1;
        target.x = 6;
        target.y = 3;
        memset(add, 0, sizeof add);
        memcpy(add + add_n, &op, sizeof op);
        add_n += (uint32_t)sizeof op;
        memcpy(add + add_n, &(uint64_t){42}, sizeof(uint64_t));
        add_n += (uint32_t)sizeof(uint64_t);
        memcpy(add + add_n, &(uint16_t){(uint16_t)PROTO_ACTION_HARVEST}, sizeof(uint16_t));
        add_n += (uint32_t)sizeof(uint16_t);
        memcpy(add + add_n, &(uint16_t){1}, sizeof(uint16_t));
        add_n += (uint32_t)sizeof(uint16_t);
        add_n += (uint32_t)sizeof(uint32_t);
        memcpy(add + add_n, &target, sizeof target);
        add_n += (uint32_t)sizeof target;
        expect(add_n == (uint32_t)sizeof add, "afford add size");
        expect(agent_view_apply_delta(&delta, add, add_n) == 0, "harvest afford applies");
        expect(agent_view_copy(&view) == 0, "copy after afford");
        expect(view.afford_count == 2, "harvest afford stored");
        expect(view.action_count == 2, "harvest action listed");
        expect(view.actions[0] == (uint16_t)PROTO_ACTION_W, "move action kept");
        expect(view.actions[1] == (uint16_t)PROTO_ACTION_HARVEST, "harvest action added");
    }

    /* A later body's afford stays on that body's row. Death of the
       earliest leaves the survivor at roster index 0. */
    {
        struct proto_afford_target target;
        uint8_t add[sizeof(struct proto_delta_op) + 16u + sizeof target];
        uint32_t add_n = 0;
        uint64_t early = 0;
        uint64_t first = 1000;
        uint64_t second = 1001;

        agent_roster_reset(0);
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, first, 10) == 0, "admit first");
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, second, 11) == 0, "admit second");
        fill_grid(&view);
        view.generation = 6;
        view.ruleset_id = 5;
        view.world_version = 11;
        view.agent_version = 1;
        view.object_count = 2;
        view.objects[0].object_id = 10;
        view.objects[0].x = 1;
        view.objects[0].y = 1;
        view.objects[0].actor_id = first;
        view.objects[1].object_id = 11;
        view.objects[1].x = 2;
        view.objects[1].y = 2;
        view.objects[1].actor_id = second;
        view.afford_count = 1;
        view.affords[0].action_id = (uint16_t)PROTO_ACTION_W;
        view.affords[0].target_count = 1;
        view.affords[0].targets[0].entity_id = 50;
        view.action_count = 1;
        view.actions[0] = (uint16_t)PROTO_ACTION_W;
        expect(agent_view_publish(&view) == 0, "publish two bodies");

        memset(&delta, 0, sizeof delta);
        delta.generation = 7;
        delta.op_count = 1;
        delta.ruleset_id = 5;
        delta.sim_tick = 7;
        delta.base_world_version = 11;
        delta.world_version = 11;
        delta.agent_version = 2;
        memset(&op, 0, sizeof op);
        op.code = (uint16_t)PROTO_DELTA_AFFORD_ADD;
        op.nbytes = 16u + (uint32_t)sizeof target;
        memset(&target, 0, sizeof target);
        target.entity_id = 50;
        target.x = 4;
        target.y = 4;
        memset(add, 0, sizeof add);
        memcpy(add + add_n, &op, sizeof op);
        add_n += (uint32_t)sizeof op;
        memcpy(add + add_n, &second, sizeof second);
        add_n += (uint32_t)sizeof second;
        memcpy(add + add_n, &(uint16_t){(uint16_t)PROTO_ACTION_HARVEST}, sizeof(uint16_t));
        add_n += (uint32_t)sizeof(uint16_t);
        memcpy(add + add_n, &(uint16_t){1}, sizeof(uint16_t));
        add_n += (uint32_t)sizeof(uint16_t);
        add_n += (uint32_t)sizeof(uint32_t);
        memcpy(add + add_n, &target, sizeof target);
        add_n += (uint32_t)sizeof target;
        expect(add_n == (uint32_t)sizeof add, "second afford size");
        expect(agent_view_apply_delta(&delta, add, add_n) == 0, "second afford applies");
        expect(agent_view_copy(&view) == 0, "copy after second afford");
        expect(view.afford_count == 1, "flat list stays the earliest");
        expect(view.affords[0].action_id == (uint16_t)PROTO_ACTION_W, "earliest afford unchanged");
        expect(agent_afford_has(second, (uint16_t)PROTO_ACTION_HARVEST, 50) == 1,
               "second harvest visible");
        expect(agent_afford_has(first, (uint16_t)PROTO_ACTION_HARVEST, 50) == 0,
               "first has no harvest");
        expect(agent_roster_apply(0, PROTO_ROSTER_DEATH, first, 10) == 0, "earliest dies");
        expect(agent_roster_earliest(0, &early) == 1, "survivor remains");
        expect(early == second, "survivor is index 0");
        expect(agent_view_copy(&view) == 0, "copy after death");
        expect(view.afford_count == 1, "flat list is the survivor row");
        expect(view.affords[0].action_id == (uint16_t)PROTO_ACTION_HARVEST,
               "survivor harvest became the flat list");
    }
    if (fails != 0) {
        fprintf(stderr, "%d checks failed\n", fails);
        return 1;
    }
    return 0;
}
