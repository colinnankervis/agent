/* Window search: slope on open ground, detour around water. */
#include "ruleset6.h"

#include <stdio.h>
#include <string.h>

static int fails;

static void expect(int cond, const char *what)
{
    if (cond)
        return;
    fprintf(stderr, "fail: %s\n", what);
    fails++;
}

static void fill(struct agent_observed *view, int wall)
{
    int y;
    int x;

    memset(view, 0, sizeof *view);
    view->have_window = 1;
    view->origin_x = 0;
    view->origin_y = 0;
    view->cell_count = 81;
    view->ruleset_id = 6;
    for (y = 0; y < 9; y++) {
        for (x = 0; x < 9; x++) {
            struct proto_map_cell *cell = &view->cells[y * 9 + x];
            cell->x = x;
            cell->y = y;
            cell->material_id = PROTO_TERRAIN_PLAINS;
            if (wall && x == 3 && y <= 3)
                cell->material_id = PROTO_TERRAIN_WATER;
        }
    }
}

static void step_cell(uint16_t action, int *x, int *y)
{
    if (action == (uint16_t)PROTO_ACTION_W)
        (*y)++;
    else if (action == (uint16_t)PROTO_ACTION_A)
        (*x)--;
    else if (action == (uint16_t)PROTO_ACTION_S)
        (*y)--;
    else
        (*x)++;
}

static void walk(const struct agent_ruleset *rules, struct agent_observed *view, int x, int y,
                 int tx, int ty, const uint16_t *steps, int n, int end_x, int end_y, int wall)
{
    int i;

    for (i = 0; i < n; i++) {
        struct proto_action step;
        char what[64];
        int rc;

        memset(&step, 0, sizeof step);
        rc = rules->next_step(view, x, y, tx, ty, &step);
        snprintf(what, sizeof what, "toward %d rc %d", i, rc);
        expect(rc == 0, what);
        snprintf(what, sizeof what, "step %d got %u", i, step.action_id);
        expect(step.action_id == steps[i], what);
        expect(step.x == 0 && step.y == 0 && step.target_id == 1, "step fields");
        step_cell(step.action_id, &x, &y);
        expect(!(x == tx && y == ty), "stepped on target");
        expect(!(wall && x == 3 && y <= 3), "entered wall");
    }
    expect(x == end_x && y == end_y, "end cell");
    {
        struct proto_action step;
        memset(&step, 0, sizeof step);
        expect(rules->next_step(view, x, y, tx, ty, &step) == 1, "arrived");
    }
}

int main(void)
{
    const struct agent_ruleset *rules = agent_ruleset6_export();
    struct agent_observed view;
    struct proto_action step;
    static const uint16_t slope[] = {
        (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_W,
        (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_D
    };
    static const uint16_t detour[] = {
        (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_W,
        (uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_D,
        (uint16_t)PROTO_ACTION_S, (uint16_t)PROTO_ACTION_S
    };

    if (!rules || rules->version != AGENT_RULESET_VERSION || rules->id != 6) {
        fprintf(stderr, "fail: export\n");
        return 1;
    }
    fill(&view, 0);
    view.object_count = 1;
    view.objects[0].x = 6;
    view.objects[0].y = 4;
    walk(rules, &view, 1, 1, 6, 4, slope, 6, 5, 3, 0);

    fill(&view, 1);
    view.object_count = 1;
    view.objects[0].x = 5;
    view.objects[0].y = 1;
    walk(rules, &view, 1, 1, 5, 1, detour, 8, 4, 2, 1);

    fill(&view, 0);
    memset(&step, 0, sizeof step);
    expect(rules->next_step(&view, 1, 1, 20, 4, &step) == 2, "outside window");

    fill(&view, 0);
    view.object_count = 1;
    view.objects[0].x = 5;
    view.objects[0].y = 4;
    memset(&step, 0, sizeof step);
    expect(rules->next_step(&view, 4, 4, 8, 4, &step) == 0, "east rc");
    expect(step.action_id == (uint16_t)PROTO_ACTION_S, "eastbound keeps right");

    fill(&view, 0);
    view.object_count = 1;
    view.objects[0].x = 5;
    view.objects[0].y = 4;
    memset(&step, 0, sizeof step);
    expect(rules->next_step(&view, 6, 4, 1, 4, &step) == 0, "west rc");
    expect(step.action_id == (uint16_t)PROTO_ACTION_W, "westbound keeps right");

    if (fails != 0) {
        fprintf(stderr, "%d failed\n", fails);
        return 1;
    }
    printf("ruleset6-step-test ok\n");
    return 0;
}
