#pragma once

/* Inspect both separators before stripping the guest mount prefix. */
static inline int ps3_guest_parent_component(const char* path)
{
    if (!path) return 1;
    while (*path) {
        const char* start = path;
        while (*path && *path != '/' && *path != '\\') ++path;
        if (path - start == 2 && start[0] == '.' && start[1] == '.') return 1;
        if (*path) ++path;
    }
    return 0;
}
