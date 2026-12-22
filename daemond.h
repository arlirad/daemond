#pragma once

#include <errno.h>

/* Entry point for the native service supervisor.  The daemon owns the
 * non-shell /etc/daemond YAML units, service process groups, reaping and
 * restart policy; init only starts and waits for it. */
int astia_daemon_run(const char* unit_directory);

/* Whether a failed parent-side setpgid() on a freshly spawned child is
 * fatal.  ESRCH (the child already exited) and EACCES (it already
 * performed exec()) both leave a healthy service behind: the group move is
 * simply no longer possible, so the child must not be killed for it. */
static inline int service_process_group_error(int error) {
    return error != ESRCH && error != EACCES;
}
