#pragma once

// "<git hash>[-dirty] <UTC build time>", e.g. "2883fa9f1c-dirty 2026-12-01 14:03 UTC".
// The real definition is generated at link time (obj-<arch>/build_id.c) so
// it is fresh for every relink without forcing any other object to rebuild.
extern const char avory_build_id[];
