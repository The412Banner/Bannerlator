#ifndef DDNATV_ROOT_ALIAS_H
#define DDNATV_ROOT_ALIAS_H

static inline int ddnatv_alias_starts_with(const char *path, const char *prefix) {
    for (; *prefix; path++, prefix++) {
        if (*path != *prefix) return 0;
    }
    return 1;
}

// Android's primary-user paths have two spellings for the very same app directory.
// Match only the active guest root, not neighboring directories or another user.
static inline const char *ddnatv_root_alias_suffix(const char *path, const char *root) {
    const char *primary = "/data/user/0/";
    const char *canonical = "/data/data/";
    if (ddnatv_alias_starts_with(root, canonical) && ddnatv_alias_starts_with(path, primary)) {
        root += sizeof("/data/data/") - 1;
        path += sizeof("/data/user/0/") - 1;
    } else if (ddnatv_alias_starts_with(root, primary) && ddnatv_alias_starts_with(path, canonical)) {
        root += sizeof("/data/user/0/") - 1;
        path += sizeof("/data/data/") - 1;
    } else {
        return 0;
    }
    if (!*root) return 0;
    for (; *root; path++, root++) {
        if (*path != *root) return 0;
    }
    if (*path && *path != '/') return 0;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1] == '.' && p[2] == '.' && (p[3] == '/' || !p[3])) return 0;
    }
    return path;
}

#endif
