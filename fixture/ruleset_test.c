#include "ruleset6.h"

#include <stdio.h>
#include <string.h>

/* The wall is the detour ruleset6_step_test already walks:
 * water at x == 3 and y <= 3, start (1,1), target (5,1).
 */
static void fill_grid(struct agent_observed *view) {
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
            cell->material_id = (x == 3 && y <= 3) ? PROTO_TERRAIN_WATER : PROTO_TERRAIN_PLAINS;
        }
    }
}

int main(void) {
    const struct agent_ruleset *rules = agent_ruleset6_export();
    struct agent_observed view;
    struct proto_action step;
    int rc;

    if (!rules || rules->version != AGENT_RULESET_VERSION || rules->id != 6) {
        fprintf(stderr, "ruleset-test: export mismatch\n");
        return 1;
    }
    fill_grid(&view);
    if (!rules->fits(&view)) {
        fprintf(stderr, "ruleset-test: 9x9 grid did not fit\n");
        return 1;
    }
    view.cell_count = 80;
    if (rules->fits(&view)) {
        fprintf(stderr, "ruleset-test: short grid fit\n");
        return 1;
    }
    fill_grid(&view);
    view.object_count = 1;
    view.objects[0].x = 5;
    view.objects[0].y = 1;
    memset(&step, 0, sizeof step);
    rc = rules->next_step(&view, 1, 1, 5, 1, &step);
    if (rc != 0 || step.action_id != PROTO_ACTION_D || step.x != 0 || step.y != 0 ||
        step.target_id != 1) {
        fprintf(stderr, "ruleset-test: first step rc %d action %u x %d y %d target %llu\n",
                rc, step.action_id, step.x, step.y, (unsigned long long)step.target_id);
        return 1;
    }
    rc = rules->next_step(&view, 4, 2, 5, 1, &step);
    if (rc != 1) {
        fprintf(stderr, "ruleset-test: adjacent cell returned %d\n", rc);
        return 1;
    }
    printf("ruleset-test ok\n");
    return 0;
}
