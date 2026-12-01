#include "daemon_protocol.h"
#include "daemonctl_common.h"
#include "daemonctl_path.h"
#include <sys/socket.h>
#include <sys/un.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* The supervisor publishes a service only after its control socket is
 * listening, but a service can still lose the race against the socket
 * becoming connectable.  Retry that short transient window instead of
 * reporting a hard failure; the bound is short enough that a genuinely
 * absent daemon still fails promptly. */
enum { CONNECT_ATTEMPTS = 80, CONNECT_INTERVAL_NSEC = 25 * 1000 * 1000 };

/* Replies grow on demand so a normal status line still costs one small
 * allocation; DAEMON_RESPONSE_MAX is the hard bound. */
enum { RESPONSE_INITIAL_CAPACITY = 512 };

_Static_assert(RESPONSE_INITIAL_CAPACITY <= DAEMON_RESPONSE_MAX,
               "initial response capacity must not exceed the protocol limit");

enum response_status { RESPONSE_OK, RESPONSE_FAILED, RESPONSE_TOO_LARGE };

_Static_assert(sizeof(DAEMON_SOCKET_PATH) - 1 <
                   sizeof(((struct sockaddr_un*) 0)->sun_path),
               "primary daemon socket path must fit in sun_path");
_Static_assert(sizeof(DAEMON_SOCKET_FALLBACK) - 1 <
                   sizeof(((struct sockaddr_un*) 0)->sun_path),
               "fallback daemon socket path must fit in sun_path");

static int command_errno(const char* name, const char* detail, int error) {
    char message[96];

    snprintf(message, sizeof message, "%s (errno=%d)", detail, error);

    return cu_error(name, message);
}

/* Unit names are filename components in /etc/daemond, so reject anything the
 * supervisor would refuse (or that could forge a protocol line) before it
 * reaches the request buffer. */
static int daemon_unit_name_valid(const char* name) {
    const size_t length = __builtin_strlen(name);

    if (length == 0 || length >= 64)
        return 0;

    if ((length == 1 && name[0] == '.') ||
        (length == 2 && name[0] == '.' && name[1] == '.'))
        return 0;

    for (size_t index = 0; index < length; ++index) {
        const unsigned char byte = (unsigned char) name[index];

        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' ||
              byte == '-'))
            return 0;
    }

    return 1;
}

static int transient_connect_error(int error) {
    return error == ENOENT || error == ECONNREFUSED || error == EAGAIN;
}

/* Every attempt owns its descriptor: POSIX leaves the socket state
 * unspecified after a failed connect(), so it cannot be reused. */
static int connect_path(const char* path, int* error) {
    struct sockaddr_un address;

    size_t path_length;

    unsigned int length;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0) {
        *error = errno;

        return -1;
    }

    if (cu_daemonctl_socket_address(&address, path, &path_length) != 0) {
        *error = errno;

        close(fd);

        return -1;
    }

    /* The kernel decodes a.len - 2 path bytes and terminates the result
     * itself, so len counts the path only: counting the trailing NUL here
     * puts an embedded NUL in the payload, which a strict decoder rejects. */
    length = (unsigned int) (offsetof(struct sockaddr_un, sun_path) + path_length);

    if (connect(fd, (struct sockaddr*) &address, length) == 0)
        return fd;

    *error = errno;

    close(fd);

    return -1;
}

static int connect_daemon(int* last_error) {
    static const char* const paths[] = {DAEMON_SOCKET_PATH, DAEMON_SOCKET_FALLBACK};

    int error = ECONNREFUSED;

    for (int attempt = 0; attempt < CONNECT_ATTEMPTS; ++attempt) {
        int retry = 1;

        for (unsigned int index = 0; index < sizeof paths / sizeof paths[0]; ++index) {
            int attempt_error = 0;

            int fd = connect_path(paths[index], &attempt_error);
            if (fd >= 0)
                return fd;

            error = attempt_error;

            if (!transient_connect_error(attempt_error))
                retry = 0;
        }

        if (!retry)
            break;

        if (attempt + 1 < CONNECT_ATTEMPTS) {
            struct timespec pause = {0, CONNECT_INTERVAL_NSEC};

            while (nanosleep(&pause, NULL) != 0 && errno == EINTR) {
            }
        }
    }

    *last_error = error;

    return -1;
}

static int response_too_large(const char* name) {
    char detail[96];

    snprintf(detail, sizeof detail, "daemon response exceeds %d bytes",
             DAEMON_RESPONSE_MAX);

    return cu_error(name, detail);
}

/* Replies carry several LF-terminated records, so the peer close is the
 * framing boundary.  Grow until it arrives, but refuse to read past the
 * documented limit instead of returning a clipped reply as success. */
static enum response_status receive_response(int fd, char** response, size_t* length,
                                             int* error) {
    size_t capacity = RESPONSE_INITIAL_CAPACITY;

    char* buffer = malloc(capacity + 1);
    if (!buffer) {
        *error = ENOMEM;

        return RESPONSE_FAILED;
    }

    size_t used = 0;

    for (;;) {
        if (used == capacity) {
            if (capacity == DAEMON_RESPONSE_MAX) {
                char extra;

                ssize_t received;

                do {
                    received = recv(fd, &extra, 1, 0);
                } while (received < 0 && errno == EINTR);

                if (received < 0) {
                    *error = errno;

                    free(buffer);

                    return RESPONSE_FAILED;
                }

                if (received == 0)
                    break;

                free(buffer);

                return RESPONSE_TOO_LARGE;
            }

            size_t grown_capacity = capacity * 2;
            if (grown_capacity > DAEMON_RESPONSE_MAX)
                grown_capacity = DAEMON_RESPONSE_MAX;

            char* grown = realloc(buffer, grown_capacity + 1);
            if (!grown) {
                *error = ENOMEM;

                free(buffer);

                return RESPONSE_FAILED;
            }

            buffer   = grown;
            capacity = grown_capacity;

            continue;
        }

        ssize_t received = recv(fd, buffer + used, capacity - used, 0);
        if (received < 0) {
            if (errno == EINTR)
                continue;

            *error = errno;

            free(buffer);

            return RESPONSE_FAILED;
        }

        if (received == 0)
            break;

        used += (size_t) received;
    }

    buffer[used] = '\0';

    *response = buffer;
    *length   = used;

    return RESPONSE_OK;
}

static int command(const char* name, const char* request) {
    char* response = NULL;

    int    error  = 0;
    size_t n      = 0;
    size_t length = __builtin_strlen(request);
    int    fd     = connect_daemon(&error);

    if (fd < 0)
        return command_errno(name, "daemon unavailable", error);

    {
        const char* cursor = request;

        size_t remaining = length;

        while (remaining) {
            long written = send(fd, cursor, (unsigned long) remaining, 0);
            if (written <= 0) {
                error = written == 0 ? EPIPE : errno;

                close(fd);

                return command_errno(name, "daemon request failed", error);
            }

            cursor += written;
            remaining -= (size_t) written;
        }
    }

    const enum response_status read_status = receive_response(fd, &response, &n, &error);
    if (read_status != RESPONSE_OK) {
        close(fd);

        if (read_status == RESPONSE_TOO_LARGE)
            return response_too_large(name);

        return command_errno(name, "daemon response failed", error);
    }

    close(fd);

    if (n == 0) {
        free(response);

        return command_errno(name, "daemon response failed", ECONNRESET);
    }

    if (__builtin_strncmp(response, "OK ", 3) != 0 &&
        __builtin_strncmp(response, "OK\n", 3) != 0) {
        cu_puts_fd(CU_STDERR, response + 4 < response + n ? response + 4 : response);

        free(response);

        return 1;
    }

    int status = 0;

    if (n > 3 && cu_write_all(CU_STDOUT, response + 3, n - 3) != 0)
        status = cu_error("daemonctl", strerror(errno));

    free(response);

    return status;
}

int main(int argc, char** argv) {
    const char* request = 0;

    char request_buffer[DAEMON_PROTOCOL_MAX];

    if (argc == 2 && __builtin_strcmp(argv[1], "status") == 0)
        request = "STATUS\n";
    else if (argc == 2 && __builtin_strcmp(argv[1], "start") == 0)
        request = "START\n";
    else if (argc == 2 && __builtin_strcmp(argv[1], "stop") == 0)
        request = "STOP\n";
    else if (argc == 2 && __builtin_strcmp(argv[1], "restart") == 0)
        request = "RESTART\n";
    else if (argc == 2 && __builtin_strcmp(argv[1], "validate") == 0)
        request = "CONFIG VALIDATE\n";
    else if (argc == 2 && __builtin_strcmp(argv[1], "list") == 0)
        request = "CONFIG LIST\n";
    else if (argc == 3 && __builtin_strcmp(argv[1], "config") == 0 &&
             __builtin_strcmp(argv[2], "validate") == 0)
        request = "CONFIG VALIDATE\n";
    else if (argc == 3 && __builtin_strcmp(argv[1], "config") == 0 &&
             __builtin_strcmp(argv[2], "list") == 0)
        request = "CONFIG LIST\n";
    else if (argc == 3 && (__builtin_strcmp(argv[1], "enable") == 0 ||
                           __builtin_strcmp(argv[1], "disable") == 0)) {
        const int enable = __builtin_strcmp(argv[1], "enable") == 0;

        if (!daemon_unit_name_valid(argv[2])) {
            (void) cu_error("daemonctl", "invalid unit name");

            return 2;
        }

        const int written = snprintf(request_buffer, sizeof request_buffer,
                                     "%s %s\n", enable ? "ENABLE" : "DISABLE",
                                     argv[2]);

        if (written < 0 || written >= (int) sizeof request_buffer) {
            (void) cu_error("daemonctl", "unit name too long");

            return 2;
        }

        request = request_buffer;
    }
    else
        return cu_usage("daemonctl",
                        "status|start|stop|restart|validate|list|enable NAME|disable "
                        "NAME");

    return command("daemonctl", request);
}
