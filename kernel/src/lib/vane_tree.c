/*
 * VANE Tree core translation unit.
 *
 * The hot core is header-instantiated (see vane_tree.h); this TU
 * provides the standalone generic-layout instantiation used by host
 * unit tests and proves the header compiles without an adapter.
 */
#define VANE_GENERIC 1
#include "vane_tree.h"

bool vane_tree_validate_default(const struct vane_tree *t, uint32_t *count_out)
{
    return vane_validate_core(t, count_out);
}
