/* Pool thread copies the published view, drops map_mu, asks the
   ruleset for one action, then enqueues that POD. The socket thread
   owns the fd and is the only sender. */
#include "layer.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define CMD_CAP 32

static pthread_mutex_t send_mu = PTHREAD_MUTEX_INITIALIZER;
static struct agent_outbound queue[CMD_CAP];
static uint32_t q_head;
static uint32_t q_count;
static int cmd_fd = -1;

static int enqueue_outbound(const struct agent_outbound *item) {
    uint64_t one = 1;
    if (!item) {
        return 3;
    }
    pthread_mutex_lock(&send_mu);
    if (q_count >= CMD_CAP) {
        pthread_mutex_unlock(&send_mu);
        return 3;
    }
    queue[(q_head + q_count) % CMD_CAP] = *item;
    q_count++;
    pthread_mutex_unlock(&send_mu);
    if (cmd_fd >= 0) {
        ssize_t wr = write(cmd_fd, &one, sizeof one);
        if (wr < 0 && errno != EAGAIN) {
            return 0;
        }
    }
    return 0;
}

void agent_command_init(void) {
    if (cmd_fd >= 0) {
        return;
    }
    cmd_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
}

int agent_command_fd(void) {
    return cmd_fd;
}

int agent_command_enqueue(const struct proto_action *action) {
    struct agent_outbound item;
    if (!action) {
        return 3;
    }
    memset(&item, 0, sizeof item);
    item.action = *action;
    return enqueue_outbound(&item);
}

static int enqueue_text(const struct proto_action *action, const uint8_t *text, uint32_t n) {
    struct agent_outbound item;
    if (!action || text == NULL || n == 0 || n > PROTO_CAPABILITY_MAX) {
        return 3;
    }
    memset(&item, 0, sizeof item);
    item.capability = 1;
    item.action = *action;
    item.text_len = n;
    memcpy(item.text, text, n);
    return enqueue_outbound(&item);
}

int agent_command_pop(struct agent_outbound *out) {
    if (!out) {
        return 0;
    }
    pthread_mutex_lock(&send_mu);
    if (q_count == 0) {
        pthread_mutex_unlock(&send_mu);
        return 0;
    }
    *out = queue[q_head];
    q_head = (q_head + 1) % CMD_CAP;
    q_count--;
    pthread_mutex_unlock(&send_mu);
    return 1;
}

static int find_object(const struct agent_observed *view, uint64_t object_id,
                       int32_t *x, int32_t *y) {
    uint32_t i;
    for (i = 0; i < view->object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (view->objects[i].object_id != object_id) {
            continue;
        }
        *x = view->objects[i].x;
        *y = view->objects[i].y;
        return 1;
    }
    return 0;
}

static int find_self(const struct agent_observed *view, int32_t *x, int32_t *y) {
    uint64_t account = agent_session_account();
    uint32_t i;
    for (i = 0; i < view->object_count && i < PROTO_VIEW_MAX_OBJECTS; i++) {
        if (view->objects[i].actor_id != account) {
            continue;
        }
        *x = view->objects[i].x;
        *y = view->objects[i].y;
        return 1;
    }
    return 0;
}

static int fill_token(struct proto_action *action, const char *token) {
    size_t n;
    if (token == NULL) {
        return 0;
    }
    n = strlen(token);
    if (n == 0 || n > PROTO_RESUME_TOKEN_MAX) {
        return 0;
    }
    action->token_len = (uint16_t)n;
    memcpy(action->resume_token, token, n);
    return 1;
}

static int queue_action(struct proto_action *action, const char *token) {
    action->seq = 0;
    action->actor_id = agent_session_account();
    action->token_len = 0;
    action->reserved1 = 0;
    memset(action->resume_token, 0, sizeof action->resume_token);
    if (!fill_token(action, token)) {
        return -1;
    }
    return agent_command_enqueue(action);
}

int agent_command_move_to(uint64_t object_id) {
    (void)object_id;
    return 2;
}

int agent_command_move_to_token(uint64_t object_id, const char *token) {
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int32_t sx = 0;
    int32_t sy = 0;
    int32_t tx = 0;
    int32_t ty = 0;
    int rc;
    if (agent_view_copy(&view) != 0) {
        return 2;
    }
    if (!find_object(&view, object_id, &tx, &ty) || !find_self(&view, &sx, &sy)) {
        return 2;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return 2;
    }
    memset(&step, 0, sizeof step);
    rc = rules->next_step(&view, sx, sy, tx, ty, &step);
    if (rc == 1) {
        return 1;
    }
    if (rc != 0) {
        return 2;
    }
    rc = queue_action(&step, token);
    if (rc < 0) {
        return 2;
    }
    return rc;
}

int agent_command_harvest(uint64_t object_id) {
    (void)object_id;
    return 4;
}

int agent_command_harvest_token(uint64_t object_id, const char *token) {
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int rc;
    if (agent_view_copy(&view) != 0) {
        return 4;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return 4;
    }
    memset(&step, 0, sizeof step);
    rc = rules->fill_harvest(&view, object_id, &step);
    if (rc != 0) {
        return 4;
    }
    rc = queue_action(&step, token);
    if (rc < 0) {
        return 4;
    }
    return rc == 0 ? 0 : 3;
}

int agent_command_deposit(uint64_t object_id) {
    (void)object_id;
    return 4;
}

int agent_command_deposit_token(uint64_t object_id, const char *token) {
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    int rc;
    if (agent_view_copy(&view) != 0) {
        return 4;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return 4;
    }
    memset(&step, 0, sizeof step);
    rc = rules->fill_deposit(&view, object_id, &step);
    if (rc != 0) {
        return 4;
    }
    rc = queue_action(&step, token);
    if (rc < 0) {
        return 4;
    }
    return rc == 0 ? 0 : 3;
}

int agent_command_capability(const char *text, const char *affordance,
                             uint64_t target, const char *token) {
    int move = affordance != NULL && strcmp(affordance, "move-to") == 0;
    int harvest = affordance != NULL && strcmp(affordance, "harvest") == 0;
    int deposit = affordance != NULL && strcmp(affordance, "deposit") == 0;
    int bad = move ? 2 : 4;
    struct agent_observed view;
    struct proto_action step;
    const struct agent_ruleset *rules;
    size_t n;
    int rc;
    if (!move && !harvest && !deposit) {
        return 4;
    }
    if (text == NULL || token == NULL) {
        return bad;
    }
    n = strlen(text);
    if (n == 0 || n > PROTO_CAPABILITY_MAX ||
        !proto_capability_bytes_ok((const uint8_t *)text, (uint32_t)n)) {
        return bad;
    }
    memset(&step, 0, sizeof step);
    if (!fill_token(&step, token)) {
        return bad;
    }
    if (agent_view_copy(&view) != 0) {
        return bad;
    }
    rules = agent_ruleset_for(view.ruleset_id);
    if (!rules) {
        return bad;
    }
    if (move) {
        int32_t sx = 0;
        int32_t sy = 0;
        int32_t tx = 0;
        int32_t ty = 0;
        struct proto_action probed;
        if (!find_object(&view, target, &tx, &ty) || !find_self(&view, &sx, &sy)) {
            return 2;
        }
        memset(&probed, 0, sizeof probed);
        rc = rules->next_step(&view, sx, sy, tx, ty, &probed);
        if (rc == 1) {
            return 1;
        }
        if (rc != 0) {
            return 2;
        }
    } else if (harvest) {
        struct proto_action probed;
        memset(&probed, 0, sizeof probed);
        if (rules->fill_harvest(&view, target, &probed) != 0) {
            return 4;
        }
    } else {
        struct proto_action probed;
        memset(&probed, 0, sizeof probed);
        if (rules->fill_deposit(&view, target, &probed) != 0) {
            return 4;
        }
    }
    step.seq = 0;
    step.actor_id = agent_session_account();
    step.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
    step.reserved1 = 0;
    rc = enqueue_text(&step, (const uint8_t *)text, (uint32_t)n);
    if (rc == 3) {
        return 3;
    }
    return rc == 0 ? 0 : bad;
}
