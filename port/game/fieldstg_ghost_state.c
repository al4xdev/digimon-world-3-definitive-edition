#include "../../src/fieldstg/fieldstg_ghost_state.h"
#include "../../src/fieldstg/fieldstg_ghost.h"

/*
 * Keep Local Ghost data outside the replaceable FIELDSTG overlay. The map
 * tracks and animation buffers must survive stage transitions and battles.
 */
static FieldstgGhostState fieldstg_ghost_persistent_state;

FieldstgGhostState *fieldstg_ghost_state_get(void) {
    return &fieldstg_ghost_persistent_state;
}

/* Adapter contract: callers outside FIELDSTG reset the persistent Ghost state through the port layer, while the
 * overlay continues to own the actual reset implementation. */
void def_fieldstg_ghost_reset(void) {
    fieldstg_ghost_reset();
}
