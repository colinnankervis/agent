#include "ruleset5.h"

#include <stdio.h>
#include <string.h>

static void fill_grid(struct agent_observed *view) {
    int y;
    int x;
    memset(view, 0, sizeof *view);
    view->cell_count = 100;
    view->ruleset_id = 5;
    for (y = 0; y < 10; y++) {
        for (x = 0; x < 10; x++) {
            struct proto_map_cell *cell = &view->cells[y * 10 + x];
            cell->x = x;
            cell->y = y;
            cell->material_id = (x == 2 && y != 9) ? PROTO_TERRAIN_WATER : PROTO_TERRAIN_PLAINS;
        }
    }
}

int main(void) {
    const struct agent_ruleset *rules = agent_ruleset5_export();
    struct agent_observed view;
    struct proto_action step;
    int rc;

    if (!rules || rules->version != AGENT_RULESET_VERSION || rules->id != 5) {
        fprintf(stderr, "ruleset-test: export mismatch\n");
        return 1;
    }
    fill_grid(&view);
    if (!rules->fits(&view)) {
        fprintf(stderr, "ruleset-test: 10x10 grid did not fit\n");
        return 1;
    }
    view.cell_count = 99;
    if (rules->fits(&view)) {
        fprintf(stderr, "ruleset-test: short grid fit\n");
        return 1;
    }
    fill_grid(&view);
    memset(&step, 0, sizeof step);
    rc = rules->next_step(&view, 1, 1, 8, 1, &step);
    if (rc != 0 || step.action_id != PROTO_ACTION_W || step.x != 0 || step.y != 0 ||
        step.target_id != 1) {
        fprintf(stderr, "ruleset-test: first step rc %d action %u x %d y %d target %llu\n",
                rc, step.action_id, step.x, step.y, (unsigned long long)step.target_id);
        return 1;
    }
    rc = rules->next_step(&view, 8, 2, 8, 1, &step);
    if (rc != 1) {
        fprintf(stderr, "ruleset-test: adjacent cell returned %d\n", rc);
        return 1;
    }
    printf("ruleset-test ok\n");
    return 0;
}
