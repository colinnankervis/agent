/* Which connection a call is for. The socket thread sets io_slot once
   and leaves it. A Lisp thread leaves io_slot at -1 and the slot
   wrappers set alien_slot for that call. */
#include "layer.h"

static __thread int io_slot = -1;
static __thread int alien_slot;

static int clamp_slot(int slot) {
    if (slot < 0) {
        return 0;
    }
    if (slot >= AGENT_SLOT_MAX) {
        return AGENT_SLOT_MAX - 1;
    }
    return slot;
}

void agent_io_slot_set(int slot) {
    io_slot = slot;
}

void agent_alien_slot_set(int slot) {
    alien_slot = clamp_slot(slot);
}

int agent_current_slot(void) {
    if (io_slot >= 0) {
        return clamp_slot(io_slot);
    }
    return clamp_slot(alien_slot);
}
