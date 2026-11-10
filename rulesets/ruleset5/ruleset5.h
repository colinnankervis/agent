/* ruleset5 agent policy. Exported symbols are agent_ruleset5_export and
   the three note hooks. The hooks stay null until the worker sets them.
   A null hook is a no-op, so a program that links only this archive
   never needs the worker. */
#ifndef AGENT_RULESET5_H
#define AGENT_RULESET5_H

#include "ruleset_contract.h"

const struct agent_ruleset *agent_ruleset5_export(void);

void agent_ruleset5_on_afford_begin(void (*fn)(void));
void agent_ruleset5_on_afford(void (*fn)(uint64_t actor_id, const struct agent_afford *act));
void agent_ruleset5_on_cargo(void (*fn)(uint64_t account));

#endif
