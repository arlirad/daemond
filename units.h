#pragma once

#include <stddef.h>

enum {
    UNIT_NAME_MAX          = 64,
    UNIT_PATH_MAX          = 160,
    UNIT_ARG_MAX           = 16,
    UNIT_ENV_MAX           = 16,
    UNIT_VALUE_MAX         = 128,
    UNIT_AFTER_MAX         = 8,
    UNIT_PROVIDES_MAX      = 8,
    UNIT_DEFAULT_RESTARTS  = 3,
    UNIT_RESTART_LIMIT_MAX = 16
};

enum unit_mode {
    UNIT_MODE_PROSE,
    UNIT_MODE_ARGS,
    UNIT_MODE_ENVIRONMENT,
    UNIT_MODE_AFTER,
    UNIT_MODE_PROVIDES
};

/* One /etc/daemond/<name>.yaml unit.  The struct owns every string it points
 * at, so a loaded unit has no lifetime beyond the loader's array. */
struct unit {
    char name[UNIT_NAME_MAX];
    char exec[UNIT_PATH_MAX];

    char  arg_storage[UNIT_ARG_MAX][UNIT_VALUE_MAX];
    char* argv[UNIT_ARG_MAX + 2];
    int   argc;

    char  env_storage[UNIT_ENV_MAX][UNIT_VALUE_MAX];
    char* envp[UNIT_ENV_MAX + 1];
    int   envc;

    char working_directory[UNIT_PATH_MAX];

    /* `after` is ordering-only: the service starts once every unit named or
     * providing one of these names has been started.  A prerequisite that
     * declares ready-file also has to create it first. */
    char after_storage[UNIT_AFTER_MAX][UNIT_NAME_MAX];
    int  after_count;

    /* Group aliases this unit satisfies for other units' `after` lists. */
    char provides_storage[UNIT_PROVIDES_MAX][UNIT_NAME_MAX];
    int  provides_count;

    /* Optional absolute path the unit creates once it is ready to serve;
     * dependents wait for it (bounded by daemond's ordering timeout). */
    char ready_file[UNIT_PATH_MAX];

    /* Optional controlling terminal (a /dev node).  The service starts in its
     * own session with this tty as stdin/stdout/stderr, like a getty. */
    char tty[UNIT_PATH_MAX];

    int restart;
    int failure_only;
    int max_restarts;

    /* A unit installed under <directory>/disabled/ is loaded and listed but
     * never started until the supervisor moves it back and enables it. */
    int disabled;
};

/* A unit name is a filename component, so it is limited to letters, digits,
 * '.', '_' and '-' and must be shorter than UNIT_NAME_MAX.  Nothing that
 * could separate a path or forge a protocol line is accepted. */
int unit_name_valid(const char* name, size_t length);

/* Load every *.yaml unit from `directory` and `<directory>/disabled`, sorted by
 * unit name.  A missing directory is an empty configuration; a missing
 * disabled subdirectory is normal.  A malformed unit, an unsafe unit name, the
 * same name in both directories, an `after` name no unit satisfies or an
 * ordering cycle is an error that leaves the daemon unable to start. */
int units_load(const char* directory, struct unit* units, int capacity, int* count);

/* Rebuild argv/envp after the unit was copied or moved; the vectors point at
 * the unit's own storage and must not survive a struct relocation. */
void unit_rebind(struct unit* unit);
