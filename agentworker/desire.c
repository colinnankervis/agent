/* Inbound desires are queued for lisp-main. Outbound inspects are
 * queued for the socket thread. This file does not enter Lisp.
 */
#include "desire.h"
#include "layer.h"
#include "view/view.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define DESIRE_Q 8u
#define INSPECT_Q 4u
#define REQUEST_Q 8u

struct queued_bytes {
	uint32_t nbytes;
	uint8_t *bytes;
};

struct request_pod {
	uint64_t actor_id;
	uint64_t from_account;
	uint8_t kind;
	uint16_t token_len;
	uint8_t token[PROTO_INSPECT_TOKEN_MAX];
};

struct desire_slot {
	pthread_mutex_t mu;
	struct queued_bytes desire[DESIRE_Q];
	uint32_t desire_n;
	struct queued_bytes inspect[INSPECT_Q];
	uint32_t inspect_n;
	struct request_pod request[REQUEST_Q];
	uint32_t request_n;
};

static struct desire_slot slots[AGENT_SLOT_MAX];
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_mutex_t fn_mu = PTHREAD_MUTEX_INITIALIZER;
static agent_desire_fn bound;
static agent_inspect_request_fn request_bound;

static void init_slots(void)
{
	uint32_t i;

	for (i = 0; i < AGENT_SLOT_MAX; i++)
		pthread_mutex_init(&slots[i].mu, NULL);
}

static int slot_ok(int slot)
{
	pthread_once(&once, init_slots);
	return slot >= 0 && slot < AGENT_SLOT_MAX;
}

int agent_desire_bind(void *fn)
{
	pthread_mutex_lock(&fn_mu);
	bound = (agent_desire_fn)fn;
	pthread_mutex_unlock(&fn_mu);
	return 0;
}

int agent_inspect_request_bind(void *fn)
{
	pthread_mutex_lock(&fn_mu);
	request_bound = (agent_inspect_request_fn)fn;
	pthread_mutex_unlock(&fn_mu);
	return 0;
}

int agent_inspect_request_offer(int slot, const void *payload, uint32_t nbytes)
{
	struct desire_slot *s;
	struct request_pod pod;
	const uint8_t *p;
	const uint8_t *end;
	const uint8_t *token = NULL;
	uint16_t token_len = 0;
	uint64_t from_account = 0;
	uint64_t actor_id = 0;
	uint8_t kind;

	if (!slot_ok(slot) || payload == NULL || !proto_inspect_request_ok(payload, nbytes))
		return 1;
	if (!proto_inspect_request_ids(payload, nbytes, &from_account, &actor_id))
		return 1;
	if (!agent_roster_has(slot, actor_id))
		return 1;
	p = (const uint8_t *)payload;
	end = p + nbytes;
	kind = p[16];
	p += 17;
	if (!proto_cursor_u16(&p, end, &token_len) ||
	    !proto_cursor_span(&p, end, token_len, &token))
		return 1;
	memset(&pod, 0, sizeof pod);
	pod.actor_id = actor_id;
	pod.from_account = from_account;
	pod.kind = kind;
	pod.token_len = token_len;
	if (token_len != 0 && token != NULL)
		memcpy(pod.token, token, token_len);
	s = &slots[slot];
	pthread_mutex_lock(&s->mu);
	if (s->request_n >= REQUEST_Q) {
		pthread_mutex_unlock(&s->mu);
		return 1;
	}
	s->request[s->request_n] = pod;
	s->request_n++;
	pthread_mutex_unlock(&s->mu);
	return 0;
}

void agent_inspect_request_drain_one(int slot)
{
	agent_inspect_request_fn fn;
	struct request_pod pod;
	struct desire_slot *s;
	uint32_t i;
	int have = 0;

	if (!slot_ok(slot))
		return;
	pthread_mutex_lock(&fn_mu);
	fn = request_bound;
	pthread_mutex_unlock(&fn_mu);
	if (fn == NULL)
		return;
	s = &slots[slot];
	pthread_mutex_lock(&s->mu);
	if (s->request_n > 0) {
		pod = s->request[0];
		for (i = 1; i < s->request_n; i++)
			s->request[i - 1] = s->request[i];
		s->request_n--;
		memset(&s->request[s->request_n], 0, sizeof s->request[0]);
		have = 1;
	}
	pthread_mutex_unlock(&s->mu);
	if (!have)
		return;
	agent_alien_slot_set(slot);
	fn(pod.actor_id, pod.from_account, pod.kind, pod.token, pod.token_len);
}

int agent_desire_offer(int slot, const void *payload, uint32_t nbytes)
{
	struct proto_desire_view view;
	struct desire_slot *s;
	uint8_t *copy;

	if (!slot_ok(slot) || payload == NULL || !proto_desire_open(payload, nbytes, &view))
		return 1;
	if (!agent_roster_has(slot, view.to_actor_id))
		return 1;
	copy = malloc(nbytes == 0 ? 1u : nbytes);
	if (copy == NULL)
		return 1;
	if (nbytes != 0)
		memcpy(copy, payload, nbytes);
	s = &slots[slot];
	pthread_mutex_lock(&s->mu);
	if (s->desire_n >= DESIRE_Q) {
		pthread_mutex_unlock(&s->mu);
		free(copy);
		return 1;
	}
	s->desire[s->desire_n].bytes = copy;
	s->desire[s->desire_n].nbytes = nbytes;
	s->desire_n++;
	pthread_mutex_unlock(&s->mu);
	return 0;
}

static void deliver_one(agent_desire_fn fn, const uint8_t *payload, uint32_t nbytes)
{
	struct proto_desire_view view;
	uint16_t *lens = NULL;
	const uint8_t **ptrs = NULL;
	uint16_t i;

	if (fn == NULL || !proto_desire_open(payload, nbytes, &view))
		return;
	if (view.constraint_n > 0) {
		lens = calloc(view.constraint_n, sizeof *lens);
		ptrs = calloc(view.constraint_n, sizeof *ptrs);
		if (lens == NULL || ptrs == NULL) {
			free(lens);
			free(ptrs);
			return;
		}
		for (i = 0; i < view.constraint_n; i++) {
			const uint8_t *bytes = NULL;
			uint16_t len = 0;

			if (!proto_desire_symbol(&view, i, &bytes, &len)) {
				free(lens);
				free(ptrs);
				return;
			}
			lens[i] = len;
			ptrs[i] = bytes;
		}
	}
	fn(view.token, view.token_len, view.goal, view.goal_len, view.constraint_n, lens,
	   (const uint8_t *const *)ptrs, view.compulsion);
	free(lens);
	free(ptrs);
}

void agent_desire_drain(void)
{
	agent_desire_fn fn;
	int slot;

	pthread_mutex_lock(&fn_mu);
	fn = bound;
	pthread_mutex_unlock(&fn_mu);
	if (fn == NULL)
		return;
	for (slot = 0; slot < AGENT_SLOT_MAX; slot++) {
		struct queued_bytes local[DESIRE_Q];
		uint32_t n;
		uint32_t i;

		if (!slot_ok(slot))
			return;
		pthread_mutex_lock(&slots[slot].mu);
		n = slots[slot].desire_n;
		if (n > DESIRE_Q)
			n = DESIRE_Q;
		memcpy(local, slots[slot].desire, n * sizeof local[0]);
		slots[slot].desire_n = 0;
		memset(slots[slot].desire, 0, sizeof slots[slot].desire);
		pthread_mutex_unlock(&slots[slot].mu);
		for (i = 0; i < n; i++) {
			deliver_one(fn, local[i].bytes, local[i].nbytes);
			free(local[i].bytes);
		}
	}
}

static int queue_inspect(int slot, const uint8_t *rec, uint32_t n)
{
	struct desire_slot *s = &slots[slot];

	pthread_mutex_lock(&s->mu);
	if (s->inspect_n >= INSPECT_Q) {
		pthread_mutex_unlock(&s->mu);
		return -1;
	}
	s->inspect[s->inspect_n].bytes = (uint8_t *)rec;
	s->inspect[s->inspect_n].nbytes = n;
	s->inspect_n++;
	pthread_mutex_unlock(&s->mu);
	agent_command_kick(slot);
	return 0;
}

int agent_inspect(uint64_t actor_id, uint64_t to_account, int kind, const void *token,
		  unsigned token_len, const void *body, unsigned body_len)
{
	int slot = agent_current_slot();
	uint8_t *rec;
	uint32_t n;
	uint16_t token_n;
	uint16_t body_n;

	if (!slot_ok(slot))
		return -1;
	if (kind < 0 || kind > 3 || token_len > PROTO_INSPECT_TOKEN_MAX || body_len > 65535u)
		return -1;
	if ((uint64_t)21u + (uint64_t)token_len + (uint64_t)body_len > AGENT_ENVELOPE_MAX)
		return -1;
	if ((token_len > 0 && token == NULL) || (body_len > 0 && body == NULL))
		return -1;
	if (!agent_roster_has(slot, actor_id))
		return -1;
	n = 21u + (uint32_t)token_len + (uint32_t)body_len;
	rec = malloc(n == 0 ? 1u : n);
	if (rec == NULL)
		return -1;
	memset(rec, 0, n);
	memcpy(rec, &actor_id, 8u);
	memcpy(rec + 8, &to_account, 8u);
	rec[16] = (uint8_t)kind;
	token_n = (uint16_t)token_len;
	body_n = (uint16_t)body_len;
	memcpy(rec + 17, &token_n, 2u);
	if (token_len != 0)
		memcpy(rec + 19, token, token_len);
	memcpy(rec + 19 + token_len, &body_n, 2u);
	if (body_len != 0)
		memcpy(rec + 21 + token_len, body, body_len);
	if (queue_inspect(slot, rec, n) != 0) {
		free(rec);
		return -1;
	}
	return 0;
}

int agent_inspect_slot(int slot, uint64_t actor_id, uint64_t to_account, int kind,
		       const void *token, unsigned token_len, const void *body,
		       unsigned body_len)
{
	if (!slot_ok(slot))
		return -1;
	agent_alien_slot_set(slot);
	return agent_inspect(actor_id, to_account, kind, token, token_len, body, body_len);
}

int agent_inspect_pop(int slot, void *out, uint32_t cap, uint32_t *nbytes)
{
	struct desire_slot *s;
	uint8_t *copy;
	uint32_t n;
	uint32_t i;

	if (nbytes == NULL || !slot_ok(slot))
		return 0;
	s = &slots[slot];
	pthread_mutex_lock(&s->mu);
	if (s->inspect_n == 0) {
		pthread_mutex_unlock(&s->mu);
		return 0;
	}
	copy = s->inspect[0].bytes;
	n = s->inspect[0].nbytes;
	for (i = 1; i < s->inspect_n; i++)
		s->inspect[i - 1] = s->inspect[i];
	s->inspect_n--;
	memset(&s->inspect[s->inspect_n], 0, sizeof s->inspect[0]);
	pthread_mutex_unlock(&s->mu);
	if (n > cap || out == NULL) {
		free(copy);
		return -1;
	}
	if (n != 0)
		memcpy(out, copy, n);
	free(copy);
	*nbytes = n;
	return 1;
}
