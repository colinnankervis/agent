/* A published view accepts a delta on its world version and
 * ignores a later delta that names the old base.
 */
#include "agent.h"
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

static uint32_t cargo_add(uint8_t *dst, uint32_t cap, uint64_t actor, uint64_t object,
                          uint32_t kind) {
    struct proto_delta_op op;
    uint32_t n;
    uint32_t body = 28u;

    if (cap < (uint32_t)sizeof op + body) {
        return 0;
    }
    memset(dst, 0, (uint32_t)sizeof op + body);
    memset(&op, 0, sizeof op);
    op.code = (uint16_t)PROTO_DELTA_CARGO_ADD;
    op.nbytes = body;
    memcpy(dst, &op, sizeof op);
    n = (uint32_t)sizeof op;
    memcpy(dst + n, &actor, sizeof actor);
    n += (uint32_t)sizeof actor;
    memcpy(dst + n, &object, sizeof object);
    n += (uint32_t)sizeof object;
    memcpy(dst + n, &kind, sizeof kind);
    return (uint32_t)sizeof op + body;
}

static uint32_t cargo_remove(uint8_t *dst, uint32_t cap, uint64_t actor, uint64_t object) {
    struct proto_delta_op op;
    uint32_t n;
    uint32_t body = 16u;

    if (cap < (uint32_t)sizeof op + body) {
        return 0;
    }
    memset(dst, 0, (uint32_t)sizeof op + body);
    memset(&op, 0, sizeof op);
    op.code = (uint16_t)PROTO_DELTA_CARGO_REMOVE;
    op.nbytes = body;
    memcpy(dst, &op, sizeof op);
    n = (uint32_t)sizeof op;
    memcpy(dst + n, &actor, sizeof actor);
    n += (uint32_t)sizeof actor;
    memcpy(dst + n, &object, sizeof object);
    return (uint32_t)sizeof op + body;
}

static void fill_grid(struct agent_observed *view) {
    uint32_t i = 0;
    int y;
    int x;

    memset(view, 0, sizeof *view);
    view->have_window = 1;
    view->origin_x = 0;
    view->origin_y = 0;
    view->ruleset_id = 6;
    for (y = 0; y < 9; y++) {
        for (x = 0; x < 9; x++) {
            view->cells[i].x = x;
            view->cells[i].y = y;
            view->cells[i].material_id = PROTO_TERRAIN_PLAINS;
            i++;
        }
    }
    view->cell_count = 81;
}

/* strip_view6 requires the window before the ops, including an empty delta. */
static int apply6(const struct proto_view_delta *delta, const uint8_t *ops, uint32_t n) {
    uint8_t buf[8192];
    struct proto_view6_window win;

    if ((uint32_t)sizeof win + n > sizeof buf) {
        return 1;
    }
    memset(&win, 0, sizeof win);
    memcpy(buf, &win, sizeof win);
    if (n != 0 && ops != NULL) {
        memcpy(buf + sizeof win, ops, n);
    }
    return agent_view_apply_delta(delta, buf, (uint32_t)sizeof win + n);
}

static int bundle6(uint64_t actor, const struct proto_view_delta *delta, const uint8_t *ops,
                   uint32_t n) {
    uint8_t buf[8192];
    struct proto_view6_window win;

    if ((uint32_t)sizeof win + n > sizeof buf) {
        return 1;
    }
    memset(&win, 0, sizeof win);
    memcpy(buf, &win, sizeof win);
    if (n != 0 && ops != NULL) {
        memcpy(buf + sizeof win, ops, n);
    }
    return agent_view_bundle_delta(actor, delta, buf, (uint32_t)sizeof win + n);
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
    view.ruleset_id = 6;
    view.world_version = 7;
    view.agent_version = 2;
    expect(agent_view_publish(&view) == 0, "publish base");

    memset(&delta, 0, sizeof delta);
    delta.generation = 2;
    delta.op_count = 1;
    delta.ruleset_id = 6;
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
    expect(apply6(&delta, ops, (uint32_t)sizeof ops) == 0, "remove applies");
    expect(agent_view_copy(&view) == 0, "copy after remove");
    expect(view.object_count == 0, "deer gone");
    expect(view.world_version == 8, "world advanced");
    expect(view.agent_version == 3, "agent advanced");
    expect(view.generation == 2, "generation advanced");

    delta.generation = 3;
    delta.base_world_version = 7;
    delta.world_version = 9;
    expect(apply6(&delta, ops, (uint32_t)sizeof ops) == 1, "stale base");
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
        view.ruleset_id = 6;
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
        delta.ruleset_id = 6;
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
        expect(apply6(&delta, add, add_n) == 0, "harvest afford applies");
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
        view.ruleset_id = 6;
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
        delta.ruleset_id = 6;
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
        expect(apply6(&delta, add, add_n) == 0, "second afford applies");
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

    /* The earliest cargo op updates the flat list and that row.
       A second admitted actor updates only its row. */
    {
        uint8_t opbuf[sizeof(struct proto_delta_op) + 28u];
        uint32_t op_n;
        uint64_t first = 1000;
        uint64_t second = 1001;
        uint64_t stranger = 1002;
        int32_t x = 0;
        int32_t y = 0;
        int32_t carry = 0;
        uint32_t gen = 0;

        agent_roster_reset(0);
        agent_session_set_account(first);
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, first, 10) == 0, "cargo admit first");
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, second, 11) == 0, "cargo admit second");
        fill_grid(&view);
        view.generation = 8;
        view.ruleset_id = 6;
        view.world_version = 12;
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
        expect(agent_view_publish(&view) == 0, "publish cargo base");
        expect(agent_self_actor_slot(0, first, &x, &y, &carry, &gen) == 0, "first body");
        expect(carry == 0 && agent_cargo_is(first) == 0, "first starts empty");

        memset(&delta, 0, sizeof delta);
        delta.generation = 9;
        delta.op_count = 1;
        delta.ruleset_id = 6;
        delta.sim_tick = 9;
        delta.base_world_version = 12;
        delta.world_version = 12;
        delta.agent_version = 2;
        op_n = cargo_add(opbuf, (uint32_t)sizeof opbuf, first, 77, 11);
        expect(op_n != 0, "first cargo size");
        expect(apply6(&delta, opbuf, op_n) == 0, "earliest cargo add");
        expect(agent_view_copy(&view) == 0, "copy earliest cargo");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 77 && view.cargo_kind[0] == 11,
               "flat list is the earliest item");
        expect(agent_self_actor_slot(0, first, &x, &y, &carry, &gen) == 0 && carry == 1,
               "earliest row holds it");
        expect(agent_self_actor_slot(0, second, &x, &y, &carry, &gen) == 0 && carry == 0,
               "second row stays empty");
        expect(agent_cargo_is(first) == 1 && agent_cargo_is(second) == 0, "carrying is the row");

        delta.generation = 10;
        delta.agent_version = 3;
        op_n = cargo_add(opbuf, (uint32_t)sizeof opbuf, second, 88, 11);
        expect(apply6(&delta, opbuf, op_n) == 0, "second cargo add");
        expect(agent_view_copy(&view) == 0, "copy second cargo");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 77, "flat list stays the earliest");
        expect(agent_self_actor_slot(0, second, &x, &y, &carry, &gen) == 0 && carry == 1,
               "second row holds its item");
        expect(agent_self_actor_slot(0, first, &x, &y, &carry, &gen) == 0 && carry == 1,
               "earliest row stays");

        delta.generation = 11;
        op_n = cargo_remove(opbuf, (uint32_t)sizeof opbuf, second, 77);
        expect(apply6(&delta, opbuf, op_n) != 0, "missing item fails the delta");
        expect(agent_view_copy(&view) == 0, "copy after failed remove");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 77 && view.generation == 10,
               "failed remove leaves the view");
        expect(agent_self_actor_slot(0, second, &x, &y, &carry, &gen) == 0 && carry == 1,
               "second row unchanged");

        delta.generation = 11;
        op_n = cargo_add(opbuf, (uint32_t)sizeof opbuf, stranger, 99, 11);
        expect(apply6(&delta, opbuf, op_n) == 0, "stranger cargo is skipped");
        expect(agent_view_copy(&view) == 0, "copy after stranger");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 77, "stranger leaves the flat list");
        expect(agent_self_actor_slot(0, first, &x, &y, &carry, &gen) == 0 && carry == 1,
               "stranger leaves the earliest row");
        expect(agent_self_actor_slot(0, second, &x, &y, &carry, &gen) == 0 && carry == 1,
               "stranger leaves the second row");
        expect(agent_cargo_is(stranger) == 0, "stranger has no row");

        expect(agent_roster_apply(0, PROTO_ROSTER_DEATH, first, 10) == 0, "cargo earliest dies");
        expect(agent_view_copy(&view) == 0, "copy after cargo death");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 88 && view.cargo_kind[0] == 11,
               "flat list becomes the survivor");
        expect(agent_cargo_is(first) == 0, "dead row is gone");
        expect(agent_self_actor_slot(0, second, &x, &y, &carry, &gen) == 0 && carry == 1,
               "survivor row remains");
    }

    /* A bundle writes one front per actor. Cargo for one body stays
       off the other. Commit advances the connection generation once.
       A failed entry leaves both fronts and that generation. */
    {
        struct agent_observed body;
        struct proto_view_delta delta;
        uint8_t opbuf[sizeof(struct proto_delta_op) + 28u];
        uint32_t op_n;
        uint64_t first = 2100;
        uint64_t second = 2101;
        uint64_t tick = 0;
        uint64_t gen = 0;

        agent_view_bundle_abort();
        agent_roster_reset(0);
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, first, 30) == 0, "bundle admit first");
        expect(agent_roster_apply(0, PROTO_ROSTER_BIRTH, second, 31) == 0, "bundle admit second");
        fill_grid(&body);
        body.generation = 30;
        body.ruleset_id = 6;
        body.sim_tick = 30;
        body.world_version = 20;
        body.agent_version = 4;
        body.object_count = 2;
        body.objects[0].object_id = 30;
        body.objects[0].x = 1;
        body.objects[0].y = 1;
        body.objects[0].actor_id = first;
        body.objects[1].object_id = 31;
        body.objects[1].x = 2;
        body.objects[1].y = 2;
        body.objects[1].actor_id = second;
        body.cargo_count = 1;
        body.cargo_id[0] = 77;
        body.cargo_kind[0] = 11;
        expect(agent_view_bundle_begin(30, 2) == 0, "bundle begin");
        expect(agent_view_bundle_snapshot(first, &body) == 0, "first snapshot");
        body.agent_version = 5;
        body.cargo_id[0] = 88;
        body.cargo_kind[0] = 12;
        expect(agent_view_bundle_snapshot(second, &body) == 0, "second snapshot");
        expect(agent_view_bundle_commit() == 0, "bundle commit");
        agent_view_clock(&tick, &gen);
        expect(gen == 30, "commit advances the generation once");
        expect(agent_view_copy_actor(first, &view) == 0, "copy first front");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 77 && view.cargo_kind[0] == 11 &&
                       view.agent_version == 4 && view.generation == 30,
               "first front is that body's cargo");
        expect(agent_view_copy_actor(second, &view) == 0, "copy second front");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 88 && view.cargo_kind[0] == 12 &&
                       view.agent_version == 5 && view.generation == 30,
               "second front is that body's cargo");

        memset(&delta, 0, sizeof delta);
        delta.generation = 31;
        delta.op_count = 1;
        delta.ruleset_id = 6;
        delta.sim_tick = 31;
        delta.base_world_version = 20;
        delta.world_version = 20;
        delta.agent_version = 6;
        op_n = cargo_add(opbuf, (uint32_t)sizeof opbuf, first, 99, 11);
        expect(op_n != 0, "bundle cargo size");
        expect(agent_view_bundle_begin(31, 2) == 0, "delta bundle begin");
        expect(bundle6(first, &delta, opbuf, op_n) == 0, "first cargo delta");
        delta.op_count = 0;
        delta.agent_version = 5;
        expect(bundle6(second, &delta, NULL, 0) == 0, "second empty delta");
        expect(agent_view_bundle_commit() == 0, "delta bundle commit");
        agent_view_clock(&tick, &gen);
        expect(gen == 31, "one delta bundle advances once");
        expect(agent_view_copy_actor(first, &view) == 0, "copy first after cargo");
        expect(view.cargo_count == 2 && view.cargo_id[0] == 77 && view.cargo_id[1] == 99 &&
                       view.generation == 31,
               "first cargo stays on the first front");
        expect(agent_view_copy_actor(second, &view) == 0, "copy second after cargo");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 88 && view.cargo_kind[0] == 12 &&
                       view.generation == 31,
               "second front misses the first cargo");

        fill_grid(&body);
        body.generation = 32;
        body.ruleset_id = 6;
        body.sim_tick = 32;
        body.world_version = 20;
        body.agent_version = 9;
        body.cargo_count = 1;
        body.cargo_id[0] = 123;
        body.cargo_kind[0] = 11;
        delta.generation = 32;
        delta.op_count = 0;
        delta.base_world_version = 1;
        delta.agent_version = 5;
        expect(agent_view_bundle_begin(32, 2) == 0, "failed bundle begin");
        expect(agent_view_bundle_snapshot(first, &body) == 0, "failed bundle writes a back");
        expect(bundle6(second, &delta, NULL, 0) != 0, "bad base fails the entry");
        expect(agent_view_bundle_commit() != 0, "failed bundle does not commit");
        agent_view_clock(&tick, &gen);
        expect(gen == 31, "failed bundle leaves the generation");
        expect(agent_view_copy_actor(first, &view) == 0, "copy first after failure");
        expect(view.cargo_count == 2 && view.cargo_id[0] == 77 && view.cargo_id[1] == 99 &&
                       view.agent_version == 6 && view.generation == 31,
               "failed entry leaves the first front");
        expect(agent_view_copy_actor(second, &view) == 0, "copy second after failure");
        expect(view.cargo_count == 1 && view.cargo_id[0] == 88 && view.generation == 31,
               "failed entry leaves the second front");

        expect(agent_view_bundle_begin(40, 0) == 0, "empty bundle begin");
        expect(agent_view_bundle_commit() == 0, "empty bundle commit");
        {
            uint8_t grid[256];
            int32_t width = 0;
            int32_t height = 0;
            uint32_t seen = 0;

            expect(agent_map_copy(grid, (int)sizeof grid, &width, &height, &seen) == 0,
                   "map after empty bundle");
            expect(seen == 40u, "empty bundle advances the generation");
        }
        agent_view_clock(&tick, &gen);
        expect(gen == 31, "empty bundle leaves the published record");
        expect(agent_view_copy_actor(first, &view) == 0 && view.cargo_id[1] == 99 &&
                       view.generation == 31,
               "empty bundle leaves the fronts");
        agent_view_bundle_abort();
    }
    if (fails != 0) {
        fprintf(stderr, "%d checks failed\n", fails);
        return 1;
    }
    return 0;
}
