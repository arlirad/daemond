#include "daemond.h"

#include "reply.h"
#include "stop.h"
#include "tty_spawn.h"
#include "units.h"
#include <daemon_protocol.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    SERVICE_MAX                = 32,
    SERVICE_STOP_GRACE_MS      = 2000,
    SERVICE_STOP_KILL_MS       = 1000,
    CONTROL_REQUEST_TIMEOUT_MS = 5000,
    CONTROL_CLIENT_MAX         = 16,
    /* A prerequisite that never becomes ready must not wedge the boot: after
     * this long a blocked service starts anyway, with one warning. */
    ORDERING_TIMEOUT_MS = 10000
};

struct service {
    struct unit unit;
    int         pid, pgid, restarts, enabled, start_on_exit, last_error;

    /* Ordering state: started is set once the unit has been spawned at least
     * once and gates its dependents; ordered records that the `after` decision
     * for this service is final (started, failed, or timed out). */
    int       started;
    int       ordered;
    long long waiting_since;
    int       wait_reported;
};

enum command_kind {
    CMD_STATUS,
    CMD_START,
    CMD_STOP,
    CMD_RESTART,
    CMD_VALIDATE,
    CMD_LIST,
    CMD_ENABLE,
    CMD_DISABLE
};

struct command {
    int  kind;
    char name[UNIT_NAME_MAX];
};

struct control_client {
    int       fd;
    size_t    length;
    long long deadline;
    char      request[DAEMON_PROTOCOL_MAX];
};

static volatile sig_atomic_t shutdown_pending;

struct file_identity {
    dev_t device;
    ino_t inode;
};

static struct {
    const char*          path;
    struct file_identity identity;
} bound_control_socket;

static void terminate_signal(int signal_number) {
    (void) signal_number;

    shutdown_pending = 1;
}

static int start_service(struct service* service) {
    if (service->pid >= 0 || service->unit.disabled)
        return 0;

    struct unit* unit = &service->unit;

    int directory = -1;

    if (unit->working_directory[0]) {
        directory = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0) {
            service->last_error = errno;

            return -1;
        }

        if (chdir(unit->working_directory) < 0) {
            const int error = errno;

            close(directory);

            service->last_error = error;

            errno = error;

            return -1;
        }
    }

    service->pid =
        unit->tty[0] ? spawn_on_tty(unit->tty, unit->exec, unit->argv,
                                    unit->envp[0] ? unit->envp : NULL)
                     : spawnve(unit->exec, unit->argv, unit->envp[0] ? unit->envp : NULL);
    service->pgid       = service->pid;
    service->last_error = service->pid < 0 ? errno : 0;

    if (directory >= 0) {
        if (fchdir(directory) < 0)
            fprintf(stderr, "daemond: cannot restore working directory: errno=%d\n",
                    errno);

        close(directory);
    }

    // A tty service is already a session and process-group leader from
    // setsid(); the parent must not try to move it into a group.
    if (service->pid >= 0 && !unit->tty[0] && setpgid(service->pid, service->pid) < 0) {
        /* A child which exited in this small race is still reaped normally. */
        if (errno != ESRCH) {
            int error = errno;

            service->last_error = error;

            kill(service->pid, SIGTERM);

            errno = error;

            return -1;
        }
    }

    service->start_on_exit = 0;

    if (service->pid >= 0) {
        service->started       = 1;
        service->waiting_since = 0;
    }

    return service->pid >= 0 ? 0 : -1;
}

static void report(const char* what, const struct service* service, int error);

/* A unit satisfies an `after` name when it is that unit or provides it. */
static int service_satisfies(const struct unit* unit, const char* name) {
    if (!strcmp(unit->name, name))
        return 1;

    for (int i = 0; i < unit->provides_count; ++i) {
        if (!strcmp(unit->provides_storage[i], name))
            return 1;
    }

    return 0;
}

/* A prerequisite has done its part once it has been started and, when it
 * announces readiness through a file, that file exists. */
static int service_ready(const struct service* dependency) {
    if (!dependency->started)
        return 0;

    if (!dependency->unit.ready_file[0])
        return 1;

    return access(dependency->unit.ready_file, F_OK) == 0;
}

static int service_dependencies_ready(const struct service* service,
                                      const struct service* services, int count) {
    for (int entry = 0; entry < service->unit.after_count; ++entry) {
        for (int i = 0; i < count; ++i) {
            if (!service_satisfies(&services[i].unit, service->unit.after_storage[entry]))
                continue;

            if (!service_ready(&services[i]))
                return 0;
        }
    }

    return 1;
}

/* Start every enabled service whose `after` prerequisites are satisfied.
 * Called at startup and from the main loop, which polls ready files every
 * iteration, so a service starts within one poll interval of its
 * prerequisites.  Returns the number of services that failed to start. */
static int start_ordered_services(struct service* services, int count, long long now) {
    int errors = 0;

    for (int i = 0; i < count; ++i) {
        struct service* service = &services[i];

        if (service->unit.disabled || !service->enabled)
            continue;

        if (service->pid >= 0 || service->ordered)
            continue;

        if (!service_dependencies_ready(service, services, count)) {
            if (service->waiting_since == 0 && now >= 0)
                service->waiting_since = now;

            const int timed_out = now >= 0 && service->waiting_since > 0 &&
                                  now - service->waiting_since >= ORDERING_TIMEOUT_MS;

            if (!timed_out)
                continue;

            if (!service->wait_reported) {
                fprintf(stderr,
                        "daemond: %s: dependencies not ready after %d ms; starting "
                        "anyway\n",
                        service->unit.name, ORDERING_TIMEOUT_MS);

                service->wait_reported = 1;
            }
        }

        service->ordered = 1;

        if (start_service(service) < 0) {
            report("cannot start service", service, service->last_error);

            ++errors;
        }
    }

    return errors;
}

/* Is any enabled service still waiting for its ordering decision?  The main
 * loop must stay resident for it even though it has no running child. */
static int services_ordering_pending(const struct service* services, int count) {
    for (int i = 0; i < count; ++i) {
        if (!services[i].unit.disabled && services[i].enabled && services[i].pid < 0 &&
            !services[i].ordered)
            return 1;
    }

    return 0;
}

static void report(const char* what, const struct service* service, int error) {
    const char* name = service->unit.name[0] ? service->unit.name : "?";

    if (error)
        fprintf(stderr, "daemond: %s: %s: errno=%d\n", what, name, error);
    else
        fprintf(stderr, "daemond: %s: %s\n", what, name);
}

static struct service* find_service(struct service* services, int count,
                                    const char* name) {
    for (int i = 0; i < count; ++i) {
        if (!strcmp(services[i].unit.name, name))
            return &services[i];
    }

    return NULL;
}

static int unit_file_path(char* path, size_t capacity, const char* directory,
                          int disabled, const char* name) {
    const int written = snprintf(path, capacity, "%s%s/%s.yaml", directory,
                                 disabled ? "/disabled" : "", name);

    return written >= 0 && (size_t) written < capacity ? 0 : -1;
}

/* Persist an enable or disable by moving the unit between the primary and
 * disabled directories.  A rename within the same configuration tree is
 * atomic, and refusing an existing destination keeps a stale duplicate from
 * being silently overwritten. */
static int move_unit_file(const char* directory, const char* name, int disabled) {
    char disabled_directory[UNIT_PATH_MAX];
    char source[UNIT_PATH_MAX];
    char target[UNIT_PATH_MAX];

    if (disabled) {
        if (snprintf(disabled_directory, sizeof disabled_directory, "%s/disabled",
                     directory) >= (int) sizeof disabled_directory) {
            errno = ENAMETOOLONG;

            return -1;
        }

        if (mkdir(disabled_directory, 0755) < 0 && errno != EEXIST)
            return -1;
    }

    if (unit_file_path(source, sizeof source, directory, !disabled, name) < 0 ||
        unit_file_path(target, sizeof target, directory, disabled, name) < 0) {
        errno = ENAMETOOLONG;

        return -1;
    }

    struct stat status;

    if (lstat(target, &status) == 0) {
        errno = EEXIST;

        return -1;
    }

    if (errno != ENOENT)
        return -1;

    return rename(source, target);
}

/* Stop one service and reap it, promoting to SIGKILL on the same deadline as
 * the global stop path. */
static int stop_service(struct service* service) {
    if (service->pid < 0)
        return 0;

    struct stop_process target;

    target.pid       = service->pid;
    target.pgid      = service->pgid;
    target.status    = 0;
    target.exited    = 0;
    target.escalated = 0;

    service->enabled       = 0;
    service->start_on_exit = 0;

    const int result =
        stop_processes(&target, 1, SERVICE_STOP_GRACE_MS, SERVICE_STOP_KILL_MS);

    if (!target.exited) {
        service->last_error = result < 0 ? errno : ETIMEDOUT;

        report("cannot stop service", service, service->last_error);

        return -1;
    }

    fprintf(stderr, "daemond: reaped service pid=%d status=%d\n", service->pid,
            target.status);

    if (target.escalated)
        fprintf(stderr, "daemond: service pid=%d ignored SIGTERM; sent SIGKILL\n",
                service->pid);

    service->pid = service->pgid = -1;
    service->start_on_exit       = 0;

    return result < 0 ? -1 : 0;
}

static int enable_service(struct service* services, int count, const char* name,
                          const char* directory) {
    struct service* service = find_service(services, count, name);

    if (!service) {
        errno = ENOENT;

        return -1;
    }

    if (service->unit.disabled) {
        if (move_unit_file(directory, name, 0) < 0)
            return -1;

        service->unit.disabled = 0;
    }

    service->enabled  = 1;
    service->restarts = 0;

    if (service->pid < 0 && start_service(service) < 0) {
        report("cannot start service", service, service->last_error);

        return -1;
    }

    return 0;
}

static int disable_service(struct service* services, int count, const char* name,
                           const char* directory) {
    struct service* service = find_service(services, count, name);

    if (!service) {
        errno = ENOENT;

        return -1;
    }

    if (!service->unit.disabled) {
        if (move_unit_file(directory, name, 1) < 0)
            return -1;

        service->unit.disabled = 1;
    }

    service->enabled       = 0;
    service->start_on_exit = 0;

    return stop_service(service);
}

static void reap_child(struct service* services, int count, int pid, int status) {
    for (int i = 0; i < count; ++i) {
        if (services[i].pid != pid)
            continue;

        fprintf(stderr, "daemond: reaped service pid=%d status=%d\n", pid, status);

        services[i].pid = services[i].pgid = -1;

        if (services[i].enabled && !services[i].unit.disabled &&
            (services[i].start_on_exit ||
             (services[i].unit.restart &&
              (!services[i].unit.failure_only || !WIFEXITED(status) ||
               WEXITSTATUS(status) != 0))) &&
            services[i].restarts < services[i].unit.max_restarts) {
            ++services[i].restarts;
            fprintf(stderr, "daemond: restarting service: %s attempt=%d\n",
                    services[i].unit.name, services[i].restarts);

            if (start_service(&services[i]) < 0) {
                services[i].last_error = errno;

                report("cannot restart service", &services[i], services[i].last_error);
            }
        }

        services[i].start_on_exit = 0;

        return;
    }
}

/* Stop every running service, escalating to SIGKILL when SIGTERM is ignored.
 * With restart set, services that were running are started again afterwards;
 * a stop failure leaves them stopped and is reported to the caller. */
static int stop_all_services(struct service* services, int count, int restart) {
    struct stop_process targets[SERVICE_MAX];

    int stop_error = 0;
    int stop_failed;

    for (int i = 0; i < count; ++i) {
        targets[i].pid       = services[i].pid;
        targets[i].pgid      = services[i].pgid;
        targets[i].status    = 0;
        targets[i].exited    = 0;
        targets[i].escalated = 0;

        services[i].enabled       = restart && !services[i].unit.disabled;
        services[i].start_on_exit = 0;
    }

    stop_failed =
        stop_processes(targets, count, SERVICE_STOP_GRACE_MS, SERVICE_STOP_KILL_MS) < 0;
    if (stop_failed)
        stop_error = errno;

    for (int i = 0; i < count; ++i) {
        if (services[i].pid < 0)
            continue;

        if (!targets[i].exited) {
            services[i].last_error = stop_error;

            report("cannot stop service", &services[i], services[i].last_error);
            continue;
        }

        fprintf(stderr, "daemond: reaped service pid=%d status=%d\n", services[i].pid,
                targets[i].status);

        if (targets[i].escalated)
            fprintf(stderr, "daemond: service pid=%d ignored SIGTERM; sent SIGKILL\n",
                    services[i].pid);

        services[i].pid = services[i].pgid = -1;
    }

    if (stop_failed) {
        errno = stop_error;

        return -1;
    }

    if (restart) {
        for (int i = 0; i < count; ++i) {
            if (services[i].unit.disabled || services[i].pid >= 0 || !targets[i].exited)
                continue;

            if (start_service(&services[i]) < 0) {
                services[i].last_error = errno;

                report("cannot restart service", &services[i], services[i].last_error);

                return -1;
            }
        }
    }

    return 0;
}

/* Capture the identity of the entry that names the socket we just bound.
 * readdir is deliberate: stat()ing a bound AF_UNIX path opens and closes the
 * endpoint, and on Astia that close unregisters the pathname.  The directory
 * entry's d_ino and the containing directory's st_dev are the values lstat()
 * would report, without touching the socket. */
static int capture_file_identity(const char* path, struct file_identity* identity) {
    char directory[PATH_MAX];

    const char* name = strrchr(path, '/');

    if (!name || !name[1]) {
        errno = EINVAL;

        return -1;
    }

    size_t length = (size_t) (name - path);
    if (!length)
        length = 1;

    if (length >= sizeof directory) {
        errno = ENAMETOOLONG;

        return -1;
    }

    memcpy(directory, path, length);

    directory[length] = '\0';

    ++name;

    struct stat status;

    if (lstat(directory, &status) < 0)
        return -1;

    DIR* handle = opendir(directory);
    if (!handle)
        return -1;

    ino_t inode = 0;

    int found = 0;

    for (;;) {
        errno = 0;

        struct dirent* entry = readdir(handle);

        if (!entry)
            break;

        if (strcmp(entry->d_name, name))
            continue;

        inode = (ino_t) entry->d_ino;
        found = 1;

        break;
    }

    const int read_error = errno;

    closedir(handle);

    if (!found) {
        errno = read_error ? read_error : ENOENT;

        return -1;
    }

    identity->device = status.st_dev;
    identity->inode  = inode;

    return 0;
}

static int file_identity_matches(const struct file_identity* identity,
                                 const struct stat*          status) {
    return status->st_dev == identity->device && status->st_ino == identity->inode;
}

/* A path is safe to bind only when it is absent or holds a stale socket that
 * belongs to this user.  Probe first so a live listener is never touched, then
 * remove only such a socket; never remove a non-socket or another user's node.
 * The lstat/unlink pair is not atomic on Linux, so another process of the same
 * user could still swap the entry between the two calls. */
static int claim_control_path(const char* path) {
    struct sockaddr_un address;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int flags = fcntl(fd, F_GETFL);

    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        int saved = errno;

        close(fd);

        errno = saved;

        return -1;
    }

    memset(&address, 0, sizeof address);

    address.sun_family = AF_UNIX;

    if (strlen(path) >= sizeof address.sun_path) {
        close(fd);

        errno = ENAMETOOLONG;

        return -1;
    }

    strcpy(address.sun_path, path);

    int connected =
        connect(fd, (struct sockaddr*) &address, (unsigned) (2 + strlen(path)));
    int saved = errno;

    close(fd);

    if (connected == 0 || saved == EINPROGRESS || saved == EAGAIN) {
        errno = EADDRINUSE;

        return -1;
    }

    if (saved != ECONNREFUSED && saved != ENOENT) {
        errno = saved;

        return -1;
    }

    struct stat status;

    if (lstat(path, &status) < 0)
        return errno == ENOENT ? 0 : -1;

    if (!S_ISSOCK(status.st_mode)) {
        errno = ENOTSOCK;

        return -1;
    }

    if (status.st_uid != geteuid()) {
        errno = EPERM;

        return -1;
    }

    if (saved != ECONNREFUSED) {
        errno = EADDRINUSE;

        return -1;
    }

    if (unlink(path) < 0 && errno != ENOENT)
        return -1;

    return 0;
}

/* Remove only the socket this process bound.  A replacement regular file or
 * symlink at the path is left alone.  Linux offers no unlink-if-inode, so a
 * replacement between lstat and unlink still races; that window is narrow and
 * unavoidable without filesystem support, and untrusted users cannot rename
 * our socket out of a sticky directory anyway. */
static void remove_control_socket(void) {
    if (!bound_control_socket.path)
        return;

    struct stat status;

    if (lstat(bound_control_socket.path, &status) < 0) {
        if (errno != ENOENT)
            fprintf(stderr, "daemond: cannot inspect control socket %s: errno=%d\n",
                    bound_control_socket.path, errno);

        return;
    }

    if (!file_identity_matches(&bound_control_socket.identity, &status)) {
        fprintf(stderr, "daemond: control socket %s was replaced; leaving it alone\n",
                bound_control_socket.path);

        return;
    }

    if (unlink(bound_control_socket.path) < 0 && errno != ENOENT)
        fprintf(stderr, "daemond: cannot remove control socket %s: errno=%d\n",
                bound_control_socket.path, errno);
}

static int open_control(void) {
    const char* paths[] = {DAEMON_SOCKET_PATH, DAEMON_SOCKET_FALLBACK};

    int error = 0;

    for (int i = 0; i < 2; ++i) {
        if (claim_control_path(paths[i]) < 0) {
            int saved = errno;
            if (saved == EADDRINUSE)
                fprintf(stderr, "daemond: control socket %s is already in use\n",
                        paths[i]);
            else if (saved == ENOTSOCK)
                fprintf(stderr, "daemond: refusing to replace non-socket %s\n", paths[i]);
            else if (saved == EPERM)
                fprintf(stderr,
                        "daemond: refusing to replace control socket %s owned by "
                        "another user\n",
                        paths[i]);
            else
                error = saved;

            errno = saved;

            if (saved == EADDRINUSE || saved == ENOTSOCK || saved == EPERM)
                return -1;

            continue;
        }

        struct sockaddr_un address;

        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) {
            error = errno;

            continue;
        }

        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
            error = errno;

            close(fd);
            continue;
        }

        memset(&address, 0, sizeof address);

        address.sun_family = AF_UNIX;

        if (strlen(paths[i]) >= sizeof address.sun_path) {
            error = ENAMETOOLONG;

            close(fd);
            continue;
        }

        strcpy(address.sun_path, paths[i]);

        if (bind(fd, (struct sockaddr*) &address, (unsigned) (2 + strlen(paths[i]))) ==
                0 &&
            listen(fd, 4) == 0) {
            struct file_identity identity;

            if (capture_file_identity(paths[i], &identity) < 0) {
                error = errno;

                close(fd);
                continue;
            }

            bound_control_socket.path     = paths[i];
            bound_control_socket.identity = identity;

            if (chmod(paths[i], 0600) == 0)
                return fd;

            error = errno;

            remove_control_socket();

            bound_control_socket.path = NULL;
        }
        else {
            error = errno;
        }

        close(fd);

        if (error == EADDRINUSE) {
            errno = error;

            return -1;
        }
    }

    if (error)
        errno = error;

    return -1;
}

static int write_all(int fd, const void* data, size_t length) {
    const char* bytes = (const char*) data;

    while (length) {
        long written = write(fd, bytes, (unsigned long) length);

        if (written < 0 && errno == EINTR)
            continue;

        if (written <= 0)
            return -1;

        bytes += written;
        length -= (size_t) written;
    }

    return 0;
}

static long long monotonic_ms(void) {
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;

    return (long long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

enum request_status {
    REQUEST_PENDING,
    REQUEST_CLOSED,
    REQUEST_COMPLETE,
    REQUEST_MALFORMED,
    REQUEST_FAILED
};

static void control_client_close(struct control_client* client) {
    if (client->fd >= 0)
        close(client->fd);

    client->fd     = -1;
    client->length = 0;
}

static struct control_client* control_client_adopt(struct control_client* clients, int fd,
                                                   long long now) {
    for (int i = 0; i < CONTROL_CLIENT_MAX; ++i) {
        if (clients[i].fd >= 0)
            continue;

        const int flags = fcntl(fd, F_GETFL);

        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || flags < 0 ||
            fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
            return NULL;

        clients[i].fd       = fd;
        clients[i].length   = 0;
        clients[i].deadline = now + CONTROL_REQUEST_TIMEOUT_MS;

        return &clients[i];
    }

    errno = EMFILE;

    return NULL;
}

static enum request_status receive_request(struct control_client* client) {
    for (;;) {
        const size_t room = sizeof client->request - 1 - client->length;

        ssize_t received;

        if (!room)
            return REQUEST_MALFORMED;

        received = recv(client->fd, client->request + client->length, room, 0);
        if (received < 0) {
            if (errno == EINTR)
                continue;

            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return REQUEST_PENDING;

            return REQUEST_FAILED;
        }

        if (received == 0)
            return client->length ? REQUEST_COMPLETE : REQUEST_CLOSED;

        for (ssize_t i = 0; i < received; ++i) {
            if (client->request[client->length + (size_t) i] == '\n' ||
                client->request[client->length + (size_t) i] == '\0') {
                client->length += (size_t) i + 1;

                return REQUEST_COMPLETE;
            }
        }

        client->length += (size_t) received;
    }
}

/* Requests arrive on the control socket, which the supervisor polls itself.
 * Handling them in the main loop keeps one process per supervisor: the old
 * helper fork inherited the daemond name and showed up as a second daemond in
 * `ps`. */
static void handle_request(int client, char* request, size_t length,
                           struct service* services, int count,
                           const char* unit_directory) {
    char reply[DAEMON_RESPONSE_MAX + 1];

    struct command command;

    request[length] = '\0';

    if (length && request[length - 1] == '\n')
        request[--length] = '\0';

    command.kind    = -1;
    command.name[0] = '\0';

    if (!strcmp(request, "STATUS"))
        command.kind = CMD_STATUS;
    else if (!strcmp(request, "START"))
        command.kind = CMD_START;
    else if (!strcmp(request, "STOP"))
        command.kind = CMD_STOP;
    else if (!strcmp(request, "RESTART"))
        command.kind = CMD_RESTART;
    else if (!strcmp(request, "CONFIG VALIDATE"))
        command.kind = CMD_VALIDATE;
    else if (!strcmp(request, "CONFIG LIST"))
        command.kind = CMD_LIST;
    else if (!strncmp(request, "ENABLE ", 7)) {
        const char* name = request + 7;

        if (unit_name_valid(name, strlen(name))) {
            command.kind = CMD_ENABLE;

            strcpy(command.name, name);
        }
    }
    else if (!strncmp(request, "DISABLE ", 8)) {
        const char* name = request + 8;

        if (unit_name_valid(name, strlen(name))) {
            command.kind = CMD_DISABLE;

            strcpy(command.name, name);
        }
    }

    reply[0] = '\0';

    size_t used = 0;

    if (command.kind == CMD_STATUS) {
        int overflow = 0;

        char count_line[64];

        snprintf(count_line, sizeof count_line, "OK services=%d\n", count);

        if (reply_append_literal(reply, sizeof reply, &used, count_line) < 0)
            overflow = 1;

        for (int i = 0; i < count; ++i) {
            char status_line[128];

            const char* state =
                services[i].unit.disabled
                    ? "disabled"
                    : (services[i].pid >= 0 && services[i].enabled
                           ? "running"
                           : (!services[i].started && services[i].waiting_since
                                  ? "waiting"
                                  : "stopped"));

            snprintf(status_line, sizeof status_line,
                     " state=%s restart=%d pid=%d pgid=%d error=%d\n", state,
                     services[i].restarts, services[i].pid, services[i].pgid,
                     services[i].last_error);

            if (reply_append_literal(reply, sizeof reply, &used, "service=") < 0)
                overflow = 1;

            if (reply_append_field(reply, sizeof reply, &used, services[i].unit.name) < 0)
                overflow = 1;

            if (reply_append_literal(reply, sizeof reply, &used, status_line) < 0)
                overflow = 1;
        }

        if (overflow)
            snprintf(reply, sizeof reply, "ERR reply exceeds %d bytes\n",
                     DAEMON_RESPONSE_MAX);
    }
    else if (command.kind == CMD_LIST) {
        int overflow = 0;

        if (reply_append_literal(reply, sizeof reply, &used, "OK ") < 0)
            overflow = 1;

        for (int i = 0; i < count; ++i) {
            if (reply_append_field(reply, sizeof reply, &used, services[i].unit.name) < 0)
                overflow = 1;

            if (reply_append_literal(reply, sizeof reply, &used, "\n") < 0)
                overflow = 1;
        }

        if (overflow)
            snprintf(reply, sizeof reply, "ERR reply exceeds %d bytes\n",
                     DAEMON_RESPONSE_MAX);
    }
    else if (command.kind == CMD_VALIDATE) {
        strcpy(reply, "OK valid\n");
    }
    else if (command.kind == CMD_STOP || command.kind == CMD_RESTART) {
        const int restart = command.kind == CMD_RESTART;

        /* STOP is the explicit shutdown request, including for a resident
         * supervisor whose only units are disabled. */
        if (command.kind == CMD_STOP)
            shutdown_pending = 1;

        if (stop_all_services(services, count, restart) < 0) {
            fprintf(stderr, "daemond: cannot stop services: errno=%d\n", errno);

            strcpy(reply, "ERR stop failed\n");
        }
        else {
            strcpy(reply, restart ? "OK restarting\n" : "OK stopped\n");
        }
    }
    else if (command.kind == CMD_START) {
        for (int i = 0; i < count; ++i) {
            if (services[i].unit.disabled)
                continue;

            services[i].enabled       = 1;
            services[i].start_on_exit = services[i].pid >= 0;

            /* An explicit start reopens the ordering decision for a unit
             * that already went through it in an earlier lifetime. */
            if (services[i].pid < 0) {
                services[i].ordered       = 0;
                services[i].waiting_since = 0;
                services[i].wait_reported = 0;
            }
        }

        const int errors = start_ordered_services(services, count, monotonic_ms());

        strcpy(reply, errors ? "ERR start failed\n" : "OK started\n");
    }
    else if (command.kind == CMD_ENABLE || command.kind == CMD_DISABLE) {
        const int enable = command.kind == CMD_ENABLE;

        if (!find_service(services, count, command.name)) {
            strcpy(reply, "ERR unknown unit\n");
        }
        else {
            const int result =
                enable ? enable_service(services, count, command.name, unit_directory)
                       : disable_service(services, count, command.name, unit_directory);

            if (result == 0) {
                strcpy(reply, enable ? "OK enabled\n" : "OK disabled\n");
            }
            else {
                fprintf(stderr, "daemond: cannot %s service: %s: errno=%d\n",
                        enable ? "enable" : "disable", command.name, errno);

                strcpy(reply, enable ? "ERR enable failed\n" : "ERR disable failed\n");
            }
        }
    }
    else {
        strcpy(reply, "ERR malformed request\n");
    }

    used = strlen(reply);

    reply_terminate_line(reply, sizeof reply, &used);

    if (write_all(client, reply, strlen(reply)) < 0)
        fprintf(stderr, "daemond: control reply failed: errno=%d\n", errno);
}

static void serve_control_client(struct control_client* client, struct service* services,
                                 int count, long long now, const char* unit_directory) {
    const enum request_status status = receive_request(client);
    if (status == REQUEST_PENDING) {
        if (now >= client->deadline) {
            fprintf(stderr, "daemond: control request timed out\n");

            control_client_close(client);
        }

        return;
    }

    if (status == REQUEST_CLOSED) {
        control_client_close(client);

        return;
    }

    if (status == REQUEST_FAILED) {
        fprintf(stderr, "daemond: control request failed: errno=%d\n", errno);

        control_client_close(client);

        return;
    }

    if (status == REQUEST_MALFORMED) {
        (void) write_all(client->fd, "ERR malformed request\n",
                         sizeof "ERR malformed request\n" - 1);

        control_client_close(client);

        return;
    }

    handle_request(client->fd, client->request, client->length, services, count,
                   unit_directory);
    control_client_close(client);
}

int astia_daemon_run(const char* unit_directory) {
    const char* directory = unit_directory ? unit_directory : "/etc/daemond";

    static struct unit    units[SERVICE_MAX];
    static struct service services[SERVICE_MAX];

    struct control_client clients[CONTROL_CLIENT_MAX];

    int count = 0, failures = 0, control = -1;

    memset(services, 0, sizeof services);

    if (units_load(directory, units, SERVICE_MAX, &count) < 0)
        return -1;

    for (int i = 0; i < count; ++i) {
        services[i].unit          = units[i];
        services[i].pid           = -1;
        services[i].pgid          = -1;
        services[i].enabled       = !units[i].disabled;
        services[i].start_on_exit = 0;
        services[i].last_error    = 0;
        services[i].restarts      = 0;

        unit_rebind(&services[i].unit);
    }

    int active = 0;

    for (int i = 0; i < count; ++i) {
        if (!services[i].unit.disabled)
            ++active;
    }

    if (!count)
        fprintf(stderr, "daemond: no services configured; idling\n");
    else if (!active)
        fprintf(stderr, "daemond: no enabled services; idling\n");

    control = open_control();
    if (control < 0) {
        fprintf(stderr, "daemond: control socket failed: errno=%d (%s)\n", errno,
                strerror(errno));

        return -1;
    }

    signal(SIGTERM, terminate_signal);
    signal(SIGINT, terminate_signal);
    fprintf(stderr, "daemond: started\n");

    failures += start_ordered_services(services, count, monotonic_ms());

    for (int i = 0; i < CONTROL_CLIENT_MAX; ++i) {
        clients[i].fd = -1;
    }

    for (;;) {
        int status, pid;

        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
            reap_child(services, count, pid, status);
        }

        if (services_ordering_pending(services, count))
            failures += start_ordered_services(services, count, monotonic_ms());

        int running = 0, active = 0;

        for (int i = 0; i < count; ++i) {
            if (services[i].pid >= 0)
                ++running;

            if (!services[i].unit.disabled)
                ++active;
        }

        if (shutdown_pending) {
            if (stop_all_services(services, count, 0) < 0) {
                fprintf(stderr, "daemond: cannot stop all services: errno=%d\n", errno);

                ++failures;
            }

            break;
        }
        else if (active > 0 && running == 0 &&
                 !services_ordering_pending(services, count)) {
            /* Every enabled service has exited and none was restarted.  A
             * configuration with no enabled services stays resident so
             * `daemonctl enable` can start one later. */
            break;
        }

        long long now = monotonic_ms();
        if (now >= 0) {
            for (int i = 0; i < CONTROL_CLIENT_MAX; ++i) {
                if (clients[i].fd >= 0 && now >= clients[i].deadline) {
                    fprintf(stderr, "daemond: control request timed out\n");

                    control_client_close(&clients[i]);
                }
            }
        }

        struct pollfd watch[CONTROL_CLIENT_MAX + 1];

        int watch_client[CONTROL_CLIENT_MAX + 1];
        int watched = 0;

        watch[watched].fd      = control;
        watch[watched].events  = POLLIN;
        watch[watched].revents = 0;

        ++watched;

        int timeout = 200;

        for (int i = 0; i < CONTROL_CLIENT_MAX; ++i) {
            if (clients[i].fd < 0)
                continue;

            watch[watched].fd      = clients[i].fd;
            watch[watched].events  = POLLIN;
            watch[watched].revents = 0;
            watch_client[watched]  = i;

            ++watched;

            if (now >= 0) {
                const long long remaining = clients[i].deadline - now;
                const int       bounded   = remaining > 0 ? (int) remaining : 0;

                if (bounded < timeout)
                    timeout = bounded;
            }
        }

        const int ready = poll(watch, (unsigned) watched, timeout);
        if (ready < 0) {
            if (errno == EINTR)
                continue;

            fprintf(stderr, "daemond: control poll failed: errno=%d\n", errno);

            shutdown_pending = 1;

            continue;
        }

        if (ready == 0)
            continue;

        for (int i = 1; i < watched; ++i) {
            if (!watch[i].revents)
                continue;

            serve_control_client(&clients[watch_client[i]], services, count,
                                 monotonic_ms(), directory);
        }

        if (shutdown_pending)
            continue;

        if (watch[0].revents & (POLLERR | POLLHUP)) {
            fprintf(stderr, "daemond: control socket error revents=0x%x\n",
                    watch[0].revents);

            shutdown_pending = 1;

            continue;
        }

        if (!(watch[0].revents & POLLIN))
            continue;

        const int client = accept(control, 0, 0);
        if (client < 0) {
            if (errno != EINTR)
                fprintf(stderr, "daemond: control accept failed: errno=%d\n", errno);

            continue;
        }

        struct control_client* slot =
            control_client_adopt(clients, client, monotonic_ms());
        if (!slot) {
            fprintf(stderr, "daemond: control client rejected: errno=%d\n", errno);

            close(client);

            continue;
        }

        serve_control_client(slot, services, count, monotonic_ms(), directory);
    }

    for (int i = 0; i < CONTROL_CLIENT_MAX; ++i) {
        control_client_close(&clients[i]);
    }

    close(control);
    remove_control_socket();

    if (failures)
        fprintf(stderr, "daemond: shutdown with failures\n");
    else
        fprintf(stderr, "daemond: clean shutdown\n");

    return failures ? -1 : 0;
}

int main(void) {
    return astia_daemon_run("/etc/daemond") == 0 ? 0 : 1;
}
