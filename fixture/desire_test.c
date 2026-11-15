/* No SBCL. Stubs the roster and the command kick. */
#include "desire.h"
#include "view/view.h"

#include <stdio.h>
#include <string.h>

static int failed;
static int cur;
static uint64_t admitted[8][4];
static int admitted_n[8];
static int kicks;

static void expect(const char *name, int cond)
{
	if (cond)
		return;
	fprintf(stderr, "fail: %s\n", name);
	failed = 1;
}

int agent_roster_has(int slot, uint64_t actor_id)
{
	int i;

	if (slot < 0 || slot >= 8 || actor_id == 0)
		return 0;
	for (i = 0; i < admitted_n[slot]; i++) {
		if (admitted[slot][i] == actor_id)
			return 1;
	}
	return 0;
}

int agent_current_slot(void)
{
	return cur;
}

void agent_alien_slot_set(int slot)
{
	cur = slot;
}

void agent_command_kick(int slot)
{
	(void)slot;
	kicks++;
}

static void admit(int slot, uint64_t actor)
{
	admitted[slot][admitted_n[slot]++] = actor;
}

struct got {
	int calls;
	uint8_t token[64];
	uint16_t token_len;
	uint8_t goal[64];
	uint16_t goal_len;
	uint16_t n;
	uint16_t lens[4];
	uint8_t sym[4][8];
	uint8_t compulsion;
};

static struct got got;

static void on_desire(const uint8_t *token, uint16_t token_len, const uint8_t *goal,
		      uint16_t goal_len, uint16_t constraint_n, const uint16_t *lens,
		      const uint8_t *const *ptrs, uint8_t compulsion)
{
	uint16_t i;

	got.calls++;
	got.token_len = token_len;
	if (token_len != 0 && token != NULL)
		memcpy(got.token, token, token_len);
	got.goal_len = goal_len;
	if (goal_len != 0 && goal != NULL)
		memcpy(got.goal, goal, goal_len);
	got.n = constraint_n;
	got.compulsion = compulsion;
	for (i = 0; i < constraint_n && i < 4; i++) {
		got.lens[i] = lens[i];
		if (lens[i] != 0 && ptrs[i] != NULL)
			memcpy(got.sym[i], ptrs[i], lens[i] > 8 ? 8 : lens[i]);
	}
}

static uint32_t put_desire(unsigned char *rec, uint64_t actor, uint8_t compulsion)
{
	memset(rec, 0, 64);
	memcpy(rec + 8, &actor, 8);
	rec[16] = compulsion;
	rec[17] = 2;
	rec[19] = 'g';
	rec[20] = 'o';
	rec[21] = 1;
	rec[23] = 'z';
	rec[24] = 1;
	rec[26] = 3;
	rec[28] = 'a';
	rec[29] = 0;
	rec[30] = 'b';
	return 31;
}

int main(void)
{
	unsigned char rec[64];
	unsigned char out[64];
	uint32_t n = 0;
	uint32_t rec_n;
	uint64_t from;
	const char *tok = "t";
	const char *body = "seen";
	int i;

	expect("empty roster writes nothing",
	       agent_inspect(9, 4, 0, tok, 1, body, 4) != 0);
	expect("empty roster popped nothing", agent_inspect_pop(0, out, sizeof out, &n) == 0);

	admit(0, 9);
	expect("other id writes nothing", agent_inspect(8, 4, 0, tok, 1, body, 4) != 0);
	expect("bad kind writes nothing", agent_inspect(9, 4, 9, tok, 1, body, 4) != 0);
	expect("bad token writes nothing", agent_inspect(9, 4, 0, tok, 65, body, 4) != 0);
	expect("account 0 is queued", agent_inspect(9, 0, 1, NULL, 0, body, 4) == 0);
	n = 0;
	expect("account 0 popped", agent_inspect_pop(0, out, sizeof out, &n) == 1);
	memcpy(&from, out, 8);
	expect("from is the passed actor", from == 9 && n >= 8);

	kicks = 0;
	expect("admitted inspect queues", agent_inspect(9, 15, 0, tok, 1, body, 4) == 0);
	expect("inspect kicked", kicks == 1);
	n = 0;
	expect("inspect popped", agent_inspect_pop(0, out, sizeof out, &n) == 1);
	memcpy(&from, out, 8);
	expect("popped from_actor_id", from == 9);
	expect("inspect bytes", proto_inspect_ok(out, n) == 1);

	expect("slot form uses that connection",
	       agent_inspect_slot(1, 9, 15, 0, tok, 1, body, 4) != 0);
	admit(1, 3);
	expect("slot form queues the named body",
	       agent_inspect_slot(1, 3, 15, 2, tok, 1, body, 4) == 0);
	n = 0;
	expect("slot 1 pop", agent_inspect_pop(1, out, sizeof out, &n) == 1);
	memcpy(&from, out, 8);
	expect("slot form from_actor_id", from == 3 && cur == 1);

	agent_alien_slot_set(0);
	for (i = 0; i < 4; i++)
		expect("fill inspect", agent_inspect(9, 15, 0, tok, 1, body, 4) == 0);
	expect("full queue writes nothing", agent_inspect(9, 15, 0, tok, 1, body, 4) != 0);
	for (i = 0; i < 4; i++)
		expect("drain full", agent_inspect_pop(0, out, sizeof out, &n) == 1);
	expect("full queue stopped", agent_inspect_pop(0, out, sizeof out, &n) == 0);

	rec_n = put_desire(rec, 9, 2);
	expect("unbound offer stays queued", agent_desire_offer(0, rec, rec_n) == 0);
	agent_desire_drain();
	expect("unbound drain does not call", got.calls == 0);
	expect("bind", agent_desire_bind((void *)on_desire) == 0);
	agent_desire_drain();
	expect("bound drain calls", got.calls == 1);
	expect("token", got.token_len == 2 && got.token[0] == 'g' && got.token[1] == 'o');
	expect("goal length", got.goal_len == 1);
	expect("constraint keeps a zero",
	       got.n == 1 && got.lens[0] == 3 && got.sym[0][0] == 'a' && got.sym[0][1] == 0 &&
		       got.sym[0][2] == 'b');
	expect("compulsion", got.compulsion == 2);

	rec_n = put_desire(rec, 9, 0);
	expect("admitted desire queued", agent_desire_offer(0, rec, rec_n) == 0);
	rec_n = put_desire(rec, 8, 0);
	expect("wrong actor dropped", agent_desire_offer(0, rec, rec_n) == 1);
	got.calls = 0;
	agent_desire_drain();
	expect("only the admitted desire", got.calls == 1);

	rec_n = put_desire(rec, 9, 0);
	for (i = 0; i < 8; i++)
		expect("fill desire", agent_desire_offer(0, rec, rec_n) == 0);
	expect("desire queue full drops", agent_desire_offer(0, rec, rec_n) == 1);
	got.calls = 0;
	agent_desire_drain();
	expect("eight desires", got.calls == 8);

	return failed ? 1 : 0;
}
