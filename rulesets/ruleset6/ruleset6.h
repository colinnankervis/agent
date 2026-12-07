/* ruleset6 agent policy. Exported symbols are agent_ruleset6_export and
   the four note hooks. The hooks stay null until the worker sets them.
   A null hook is a no-op, so a program that links only this archive
   never needs the worker. */
#ifndef AGENT_RULESET6_H
#define AGENT_RULESET6_H

#include "ruleset_contract.h"

const struct agent_ruleset *agent_ruleset6_export(void);

void agent_ruleset6_on_afford_begin(void (*fn)(void));
void agent_ruleset6_on_afford(void (*fn)(uint64_t actor_id, const struct agent_afford *act));
void agent_ruleset6_on_cargo(void (*fn)(uint64_t account));
/* One container pack from the snapshot section. count 0 passes NULL
 * item pointers. A null hook still consumes the bytes.
 */
void agent_ruleset6_on_container(void (*fn)(uint64_t object_id, uint32_t count, uint32_t cap,
					    const uint64_t *item_id, const uint32_t *item_kind,
					    const int32_t *item_qty));

#endif
