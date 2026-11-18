/* Desire and inspect for one worker process.
 * The socket thread offers and pops. lisp-main drains.
 * Lisp does not see a raw constraint region.
 */
#ifndef AGENT_DESIRE_H
#define AGENT_DESIRE_H

#include "agent.h"

#include <stdint.h>

/* Public record cap: one ring payload minus the address header. */
#define AGENT_ENVELOPE_MAX (16384u - 16u - 16u)

/* 0 queued. 1 dropped. The socket stays up either way. */
int agent_desire_offer(int slot, const void *payload, uint32_t nbytes);

/* lisp-main only. Leaves the queue in place until a callback is bound. */
void agent_desire_drain(void);

/* 0 queued. 1 dropped. The socket stays up either way. */
int agent_inspect_request_offer(int slot, const void *payload, uint32_t nbytes);

/* lisp-main only. One POD for this slot. An unbound handler leaves it. */
void agent_inspect_request_drain_one(int slot);

/* 1 copied one public inspect record. 0 the queue is empty.
 * -1 the record did not fit and was discarded.
 */
int agent_inspect_pop(int slot, void *out, uint32_t cap, uint32_t *nbytes);

#endif
