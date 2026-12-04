#include "build_info.h"

// Fallback for links that skip the generated build_id.c; the generated strong
// definition overrides this one.
__attribute__((weak)) const char avory_build_id[] = "unknown";
