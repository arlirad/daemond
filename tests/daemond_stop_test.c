#include "daemond.h"
#include <daemon_protocol.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    REPLY_BYTES          = 4096,
    LIST_NAME_MAX        = 64,
    LIST_UNITS_MAX       = 32,
    START_TIMEOUT_MS     = 5000,
    REPLY_TIMEOUT_MS     = 10000,
    DAEMON_TIMEOUT_MS    = 10000,
    POLL_INTERVAL_MS     = 20,
    STOP_GRACE_MARGIN_MS = 1500,
    SLOW_CLIENT_BOUND_MS = 2000,
    SLOW_DEADLINE_MIN_MS = 4000,
    SLOW_DEADLINE_MAX_MS = 8000
};

static int failures;

static void check(int condition, const char* expression, int line) {
    if (condition)
        return;

    fprintf(stderr, "FAIL daemond_stop_test.c:%d: %s\n", line, expression);

    ++failures;
}

#define CHECK(condition) check((condition) != 0, #condition, __LINE__)

static long long monotonic_ms(void) {
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;

    return (long long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void sleep_ms(long milliseconds) {
    struct timespec delay;

    delay.tv_sec  = milliseconds / 1000;
    delay.tv_nsec = (milliseconds % 1000) * 1000000L;

    (void) nanosleep(&delay, 0);
}

static int spawn_daemon(const char* rc_path) {
    int daemon = fork();
    if (daemon == 0) {
        int result = astia_daemon_run(rc_path);

        _exit(result == 0 ? 0 : 1);
    }

    return daemon;
}

static int open_listener(const char* path) {
    struct sockaddr_un address;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    memset(&address, 0, sizeof address);

    address.sun_family = AF_UNIX;

    strcpy(address.sun_path, path);

    if (bind(fd, (struct sockaddr*) &address,
             (unsigned) (offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1)) <
            0 ||
        listen(fd, 4) < 0) {
        close(fd);

        return -1;
    }

    return fd;
}

static int service_main(int argc, char** argv) {
    if (argc < 2 || (strcmp(argv[1], "ignore") && strcmp(argv[1], "graceful")))
        return -1;

    if (!strcmp(argv[1], "ignore")) {
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
    }

    for (;;) {
        sleep(1);
    }
}

static int try_connect(void) {
    struct sockaddr_un address;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (fd < 0)
        return -1;

    memset(&address, 0, sizeof address);

    address.sun_family = AF_UNIX;

    strcpy(address.sun_path, DAEMON_SOCKET_PATH);

    if (connect(fd, (struct sockaddr*) &address,
                (unsigned) (offsetof(struct sockaddr_un, sun_path) +
                            strlen(DAEMON_SOCKET_PATH) + 1)) < 0) {
        close(fd);

        return -1;
    }

    return fd;
}

static int connect_control(long timeout_ms) {
    long long deadline = monotonic_ms() + timeout_ms;

    for (;;) {
        int fd = try_connect();
        if (fd >= 0)
            return fd;

        if (monotonic_ms() >= deadline)
            return -1;

        sleep_ms(POLL_INTERVAL_MS);
    }
}

static int send_all_flags(int fd, const char* text, size_t size, int flags) {
    while (size) {
        long written = send(fd, text, size, flags);
        if (written <= 0)
            return -1;

        text += written;
        size -= (size_t) written;
    }

    return 0;
}

static int send_all(int fd, const char* text) {
    return send_all_flags(fd, text, strlen(text), 0);
}

static int read_reply(int fd, char* buffer, size_t size) {
    size_t used = 0;

    while (used + 1 < size) {
        struct pollfd ready = {fd, POLLIN, 0};

        int result = poll(&ready, 1, REPLY_TIMEOUT_MS);

        if (result <= 0)
            return -1;

        long received = recv(fd, buffer + used, size - 1 - used, 0);

        if (received < 0 && errno == EINTR)
            continue;

        if (received <= 0)
            break;

        used += (size_t) received;
        buffer[used] = '\0';
    }

    return used ? 0 : -1;
}

static int wait_for_close(int fd, long timeout_ms, long long* elapsed_ms) {
    const long long started  = monotonic_ms();
    const long long deadline = started + timeout_ms;

    for (;;) {
        const long long now = monotonic_ms();
        if (now >= deadline)
            return -1;

        struct pollfd ready = {fd, POLLIN, 0};

        const int result = poll(&ready, 1, (int) (deadline - now));

        if (result < 0) {
            if (errno == EINTR)
                continue;

            return -1;
        }

        if (result == 0)
            return -1;

        char byte;

        const long received = recv(fd, &byte, 1, 0);

        if (received == 0) {
            *elapsed_ms = monotonic_ms() - started;

            return 0;
        }

        if (received < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
            return -1;
    }
}

static int request(const char* text, char* reply, size_t size, long long* elapsed_ms) {
    int fd = connect_control(START_TIMEOUT_MS);
    if (fd < 0)
        return -1;

    *elapsed_ms = monotonic_ms();

    int result = send_all(fd, text);

    if (result == 0)
        result = read_reply(fd, reply, size);

    *elapsed_ms = monotonic_ms() - *elapsed_ms;

    close(fd);

    return result;
}

static int parse_service_pid(const char* reply) {
    const char* cursor = reply;

    while ((cursor = strstr(cursor, "pid=")) != NULL) {
        int pid = atoi(cursor + 4);
        if (pid > 0)
            return pid;

        cursor += 4;
    }

    return -1;
}

static int wait_for_service(int previous_pid) {
    long long deadline = monotonic_ms() + START_TIMEOUT_MS;

    for (;;) {
        char reply[REPLY_BYTES];

        int fd = try_connect();

        if (fd >= 0) {
            int pid = -1;

            if (send_all(fd, "STATUS\n") == 0 && read_reply(fd, reply, sizeof reply) == 0)
                pid = parse_service_pid(reply);

            close(fd);

            if (pid > 0 && pid != previous_pid)
                return pid;
        }

        if (monotonic_ms() >= deadline)
            return -1;

        sleep_ms(POLL_INTERVAL_MS);
    }
}

static int wait_for_child(int pid, long timeout_ms, int* status) {
    long long deadline = monotonic_ms() + timeout_ms;

    for (;;) {
        int result = waitpid(pid, status, WNOHANG);
        if (result == pid)
            return 1;

        if (result < 0 && errno != EINTR)
            return 0;

        if (monotonic_ms() >= deadline)
            return 0;

        sleep_ms(POLL_INTERVAL_MS);
    }
}

static void remove_case(const char* directory) {
    char unit_path[PATH_MAX];

    snprintf(unit_path, sizeof unit_path, "%s/unit.yaml", directory);

    unlink(unit_path);
    rmdir(directory);
}

static int prepare_empty_case(const char* tag, char* rc_path, size_t rc_size) {
    snprintf(rc_path, rc_size, "/tmp/astia-daemond-%s-%d", tag, (int) getpid());

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);

    return mkdir(rc_path, 0700);
}

static int move_bound_socket(char* moved, size_t size) {
    snprintf(moved, size, "%s.replaced.%d", DAEMON_SOCKET_PATH, (int) getpid());

    unlink(moved);

    return rename(DAEMON_SOCKET_PATH, moved);
}

static int create_file_with(const char* path, const char* contents) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return -1;

    const size_t length  = strlen(contents);
    const int    written = write(fd, contents, length) == (long) length;
    const int    closed  = close(fd) == 0;

    return written && closed ? 0 : -1;
}

static int read_file_matches(const char* path, const char* contents) {
    char buffer[64];

    const size_t length = strlen(contents);

    if (length + 1 > sizeof buffer)
        return 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;

    const long received = read(fd, buffer, sizeof buffer - 1);

    close(fd);

    if (received != (long) length)
        return 0;

    buffer[length] = '\0';

    return !strcmp(buffer, contents);
}

static int prepare_case(const char* self, const char* mode, char* rc_path, size_t rc_size,
                        char* service_path, size_t service_size) {
    snprintf(rc_path, rc_size, "/tmp/astia-daemond-stop-%d-%s", (int) getpid(), mode);

    /* The supervisor's STATUS line is bounded, so keep the unit path short
     * instead of exposing the build-tree depth in the service name. */
    snprintf(service_path, service_size, "/tmp/astia-daemond-svc-%d-%s", (int) getpid(),
             mode);

    remove_case(rc_path);
    unlink(service_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);

    if (mkdir(rc_path, 0700) < 0)
        return -1;

    if (symlink(self, service_path) < 0) {
        remove_case(rc_path);

        return -1;
    }

    char unit_path[PATH_MAX];

    snprintf(unit_path, sizeof unit_path, "%s/unit.yaml", rc_path);

    FILE* file = fopen(unit_path, "w");
    if (!file) {
        unlink(service_path);
        remove_case(rc_path);

        return -1;
    }

    fprintf(file, "exec: %s\nargs:\n  - %s\n", service_path,
            strcmp(mode, "graceful") ? "ignore" : "graceful");
    fclose(file);

    return 0;
}

static void run_case(const char* self, const char* mode) {
    char      rc_path[PATH_MAX];
    char      service_path[PATH_MAX];
    char      reply[REPLY_BYTES] = "";
    long long elapsed            = 0;
    int       service_pid;
    int       daemon;
    int       exited;
    int       status = 0;
    int       prepared;

    prepared = prepare_case(self, mode, rc_path, sizeof rc_path, service_path,
                            sizeof service_path);

    CHECK(prepared == 0);

    if (prepared < 0)
        return;

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0)
        return;

    service_pid = wait_for_service(0);

    CHECK(service_pid > 0);

    if (service_pid > 0 && !strcmp(mode, "restart")) {
        int restarted;

        CHECK(request("RESTART\n", reply, sizeof reply, &elapsed) == 0);
        CHECK(!strcmp(reply, "OK restarting\n"));
        CHECK(elapsed >= STOP_GRACE_MARGIN_MS);

        restarted = wait_for_service(service_pid);

        CHECK(restarted > 0);
        CHECK(kill(service_pid, 0) < 0 && errno == ESRCH);

        service_pid = restarted;
    }

    if (service_pid > 0 && strcmp(mode, "restart")) {
        CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
        CHECK(!strcmp(reply, "OK stopped\n"));

        if (strcmp(mode, "graceful"))
            CHECK(elapsed >= STOP_GRACE_MARGIN_MS);
        else
            CHECK(elapsed < STOP_GRACE_MARGIN_MS);
    }

    if (service_pid > 0 && !strcmp(mode, "restart")) {
        CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
        CHECK(!strcmp(reply, "OK stopped\n"));
    }

    if (service_pid > 0)
        CHECK(kill(service_pid, 0) < 0 && errno == ESRCH);

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    fprintf(stderr, "daemond_stop_test: %s case done\n", mode);

    unlink(service_path);
    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static int prepare_protocol_case(char* rc_path, size_t rc_size) {
    snprintf(rc_path, rc_size, "/tmp/astia-daemond-protocol-%d", (int) getpid());

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);

    return mkdir(rc_path, 0700);
}

static void remove_named_units(const char* directory, const char* const* names,
                               int count) {
    char unit_path[PATH_MAX];

    for (int i = 0; i < count; ++i) {
        snprintf(unit_path, sizeof unit_path, "%s/%s.yaml", directory, names[i]);
        unlink(unit_path);
    }

    rmdir(directory);
}

static int prepare_named_units(const char* self, const char* tag,
                               const char* const* names, int count, char* rc_path,
                               size_t rc_size, char* service_path, size_t service_size) {
    snprintf(rc_path, rc_size, "/tmp/astia-daemond-list-%s-%d", tag, (int) getpid());
    snprintf(service_path, service_size, "/tmp/astia-daemond-list-svc-%s-%d", tag,
             (int) getpid());

    remove_named_units(rc_path, names, count);
    unlink(service_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);

    if (mkdir(rc_path, 0700) < 0)
        return -1;

    if (symlink(self, service_path) < 0) {
        rmdir(rc_path);

        return -1;
    }

    for (int i = 0; i < count; ++i) {
        char unit_path[PATH_MAX];

        if (snprintf(unit_path, sizeof unit_path, "%s/%s.yaml", rc_path, names[i]) >=
            (int) sizeof unit_path) {
            remove_named_units(rc_path, names, count);
            unlink(service_path);

            return -1;
        }

        FILE* file = fopen(unit_path, "w");
        if (!file) {
            remove_named_units(rc_path, names, count);
            unlink(service_path);

            return -1;
        }

        const int failed =
            fprintf(file, "exec: %s\nargs:\n  - graceful\n", service_path) < 0;

        if (fclose(file) != 0 || failed) {
            remove_named_units(rc_path, names, count);
            unlink(service_path);

            return -1;
        }
    }

    return 0;
}

static void build_list_reply(char* out, size_t size, const char* const* names,
                             int count) {
    int used = snprintf(out, size, "OK ");

    for (int i = 0; i < count && used >= 0 && (size_t) used < size; ++i) {
        used += snprintf(out + used, size - (size_t) used, "%s\n", names[i]);
    }
}

static void repeated_name(char* out, size_t length, char fill) {
    memset(out, fill, length);

    out[length] = '\0';
}

static void run_list_case(const char* self, const char* tag, const char* const* names,
                          int count) {
    char rc_path[PATH_MAX];
    char service_path[PATH_MAX];
    char reply[REPLY_BYTES] = "";

    char wanted[REPLY_BYTES * 2];

    long long elapsed = 0;
    int       daemon;
    int       exited;
    int       fd;
    int       status = 0;
    const int prepared =
        prepare_named_units(self, tag, names, count, rc_path, sizeof rc_path,
                            service_path, sizeof service_path);

    CHECK(prepared == 0);

    if (prepared < 0)
        return;

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        unlink(service_path);
        remove_named_units(rc_path, names, count);
        unlink(DAEMON_SOCKET_PATH);
        unlink(DAEMON_SOCKET_FALLBACK);

        return;
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        CHECK(send_all(fd, "CONFIG LIST\n") == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(reply[0] != '\0');

        if (reply[0] != '\0')
            CHECK(reply[strlen(reply) - 1] == '\n');

        build_list_reply(wanted, sizeof wanted, names, count);
        CHECK(!strcmp(reply, wanted));

        close(fd);
    }

    reply[0] = '\0';

    CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    fprintf(stderr, "daemond_stop_test: list %s case done\n", tag);

    unlink(service_path);
    remove_named_units(rc_path, names, count);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_list_cases(const char* self) {
    const char* one[] = {"unit"};

    run_list_case(self, "one", one, 1);

    char max_storage[LIST_UNITS_MAX][LIST_NAME_MAX];

    const char* max[LIST_UNITS_MAX];

    for (int i = 0; i < LIST_UNITS_MAX; ++i) {
        const char fill = i < 10 ? (char) ('0' + i) : (char) ('A' + i - 10);

        repeated_name(max_storage[i], LIST_NAME_MAX - 1, fill);

        max[i] = max_storage[i];
    }

    char max_reply[REPLY_BYTES];

    build_list_reply(max_reply, sizeof max_reply, max, LIST_UNITS_MAX);

    CHECK(strlen(max_reply) == (size_t) 3 + (size_t) LIST_UNITS_MAX * LIST_NAME_MAX);
    CHECK(strlen(max_reply) < DAEMON_RESPONSE_MAX);

    run_list_case(self, "max", max, LIST_UNITS_MAX);
}

static void run_slow_client_case(void) {
    char      rc_path[PATH_MAX];
    char      reply[REPLY_BYTES] = "";
    long long elapsed            = 0;
    int       daemon;
    int       exited;
    int       slow;
    int       status = 0;

    CHECK(prepare_empty_case("slow", rc_path, sizeof rc_path) == 0);

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        remove_case(rc_path);

        return;
    }

    slow = connect_control(START_TIMEOUT_MS);

    CHECK(slow >= 0);

    if (slow >= 0) {
        CHECK(send_all_flags(slow, "S", 1, MSG_NOSIGNAL) == 0);

        CHECK(request("STATUS\n", reply, sizeof reply, &elapsed) == 0);
        CHECK(!strcmp(reply, "OK services=0\n"));
        CHECK(elapsed < SLOW_CLIENT_BOUND_MS);

        CHECK(wait_for_close(slow, SLOW_DEADLINE_MAX_MS, &elapsed) == 0);
        CHECK(elapsed >= SLOW_DEADLINE_MIN_MS);
        CHECK(elapsed < SLOW_DEADLINE_MAX_MS);

        close(slow);
    }

    reply[0] = '\0';

    CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    fprintf(stderr, "daemond_stop_test: slow client case done\n");

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_protocol_case(void) {
    char      rc_path[PATH_MAX];
    char      reply[REPLY_BYTES] = "";
    char      oversized[DAEMON_PROTOCOL_MAX + 64];
    long long elapsed = 0;
    int       daemon;
    int       exited;
    int       fd;
    int       status   = 0;
    const int prepared = prepare_protocol_case(rc_path, sizeof rc_path);

    CHECK(prepared == 0);

    if (prepared < 0)
        return;

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0)
        return;

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        CHECK(send_all(fd, "ST") == 0);
        sleep_ms(100);
        CHECK(send_all(fd, "ATUS\n") == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(!strcmp(reply, "OK services=0\n"));

        close(fd);
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        reply[0] = '\0';

        CHECK(send_all(fd, "STATUS") == 0);
        CHECK(shutdown(fd, SHUT_WR) == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(!strcmp(reply, "OK services=0\n"));

        close(fd);
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        reply[0] = '\0';

        CHECK(send_all(fd, "CONFIG LIST\n") == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(!strcmp(reply, "OK \n"));
        CHECK(reply[0] != '\0');

        if (reply[0] != '\0')
            CHECK(reply[strlen(reply) - 1] == '\n');

        close(fd);
    }

    memset(oversized, 'A', sizeof oversized - 1);

    oversized[sizeof oversized - 1] = '\n';

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        reply[0] = '\0';

        CHECK(send_all_flags(fd, oversized, sizeof oversized, MSG_NOSIGNAL) == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(!strcmp(reply, "ERR malformed request\n"));

        close(fd);
    }

    CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    fprintf(stderr, "daemond_stop_test: protocol case done\n");

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_live_socket_case(void) {
    char rc_path[PATH_MAX];

    struct stat before = {0};
    struct stat after  = {0};

    int listener;
    int daemon;
    int exited;
    int status = 0;

    CHECK(prepare_empty_case("live", rc_path, sizeof rc_path) == 0);

    listener = open_listener(DAEMON_SOCKET_PATH);

    CHECK(listener >= 0);

    if (listener < 0) {
        remove_case(rc_path);

        return;
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &before) == 0);

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        close(listener);
        remove_case(rc_path);

        return;
    }

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &after) == 0);
    CHECK(S_ISSOCK(after.st_mode));
    CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);

    int probe = try_connect();

    CHECK(probe >= 0);

    if (probe >= 0)
        close(probe);

    fprintf(stderr, "daemond_stop_test: live socket case done\n");

    close(listener);
    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
}

static void run_stale_socket_case(void) {
    char rc_path[PATH_MAX];
    char reply[REPLY_BYTES] = "";

    struct stat status = {0};

    long long elapsed = 0;
    int       listener;
    int       daemon;
    int       exited;
    int       fd;
    int       wait_status = 0;

    CHECK(prepare_empty_case("stale", rc_path, sizeof rc_path) == 0);

    listener = open_listener(DAEMON_SOCKET_PATH);

    CHECK(listener >= 0);

    if (listener < 0) {
        remove_case(rc_path);

        return;
    }

    close(listener);

    CHECK(lstat(DAEMON_SOCKET_PATH, &status) == 0);
    CHECK(S_ISSOCK(status.st_mode));

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        remove_case(rc_path);
        unlink(DAEMON_SOCKET_PATH);

        return;
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0)
        close(fd);

    CHECK(lstat(DAEMON_SOCKET_PATH, &status) == 0);
    CHECK(S_ISSOCK(status.st_mode));

    CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &wait_status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &wait_status);
    }
    else {
        CHECK(WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0);
    }

    fprintf(stderr, "daemond_stop_test: stale socket case done\n");

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_regular_file_case(void) {
    char rc_path[PATH_MAX];
    char contents[8] = "";

    struct stat before = {0};
    struct stat after  = {0};

    int daemon;
    int exited;
    int fd;
    int status = 0;

    CHECK(prepare_empty_case("regular", rc_path, sizeof rc_path) == 0);

    fd = open(DAEMON_SOCKET_PATH, O_WRONLY | O_CREAT | O_EXCL, 0600);

    CHECK(fd >= 0);

    if (fd >= 0) {
        CHECK(write(fd, "keep\n", 5) == 5);
        close(fd);
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &before) == 0);
    CHECK(S_ISREG(before.st_mode));

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        remove_case(rc_path);
        unlink(DAEMON_SOCKET_PATH);

        return;
    }

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &after) == 0);
    CHECK(S_ISREG(after.st_mode));
    CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);

    fd = open(DAEMON_SOCKET_PATH, O_RDONLY);

    CHECK(fd >= 0);

    if (fd >= 0) {
        CHECK(read(fd, contents, sizeof contents - 1) == 5);
        CHECK(!strcmp(contents, "keep\n"));

        close(fd);
    }

    fprintf(stderr, "daemond_stop_test: regular file case done\n");

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_replaced_file_case(void) {
    char rc_path[PATH_MAX];
    char moved[PATH_MAX];
    char reply[REPLY_BYTES] = "";

    struct stat before = {0};
    struct stat after  = {0};

    int daemon;
    int exited;
    int fd;
    int status = 0;

    CHECK(prepare_empty_case("replaced-file", rc_path, sizeof rc_path) == 0);

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        remove_case(rc_path);

        return;
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd < 0) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);
        remove_case(rc_path);

        return;
    }

    CHECK(move_bound_socket(moved, sizeof moved) == 0);
    CHECK(create_file_with(DAEMON_SOCKET_PATH, "keep\n") == 0);
    CHECK(lstat(DAEMON_SOCKET_PATH, &before) == 0);
    CHECK(S_ISREG(before.st_mode));

    CHECK(send_all(fd, "STOP\n") == 0);
    CHECK(read_reply(fd, reply, sizeof reply) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    close(fd);

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &after) == 0);
    CHECK(S_ISREG(after.st_mode));
    CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);
    CHECK(read_file_matches(DAEMON_SOCKET_PATH, "keep\n"));

    fprintf(stderr, "daemond_stop_test: replaced file case done\n");

    unlink(DAEMON_SOCKET_PATH);
    unlink(moved);
    remove_case(rc_path);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_replaced_symlink_case(void) {
    char rc_path[PATH_MAX];
    char moved[PATH_MAX];
    char target[PATH_MAX];
    char resolved[PATH_MAX];
    char reply[REPLY_BYTES] = "";

    struct stat before = {0};
    struct stat after  = {0};

    ssize_t length = -1;

    int daemon;
    int exited;
    int fd;
    int status = 0;

    snprintf(target, sizeof target, "/tmp/astia-daemond-outside-%d", (int) getpid());

    unlink(target);

    CHECK(prepare_empty_case("replaced-link", rc_path, sizeof rc_path) == 0);
    CHECK(create_file_with(target, "outside\n") == 0);

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        unlink(target);
        remove_case(rc_path);

        return;
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd < 0) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);
        unlink(target);
        remove_case(rc_path);

        return;
    }

    CHECK(move_bound_socket(moved, sizeof moved) == 0);
    CHECK(symlink(target, DAEMON_SOCKET_PATH) == 0);
    CHECK(lstat(DAEMON_SOCKET_PATH, &before) == 0);
    CHECK(S_ISLNK(before.st_mode));

    CHECK(send_all(fd, "STOP\n") == 0);
    CHECK(read_reply(fd, reply, sizeof reply) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    close(fd);

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &after) == 0);
    CHECK(S_ISLNK(after.st_mode));
    CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);

    length = readlink(DAEMON_SOCKET_PATH, resolved, sizeof resolved - 1);

    CHECK(length == (ssize_t) strlen(target));

    if (length >= 0) {
        resolved[length] = '\0';

        CHECK(!strcmp(resolved, target));
    }

    CHECK(read_file_matches(target, "outside\n"));

    fprintf(stderr, "daemond_stop_test: replaced symlink case done\n");

    unlink(DAEMON_SOCKET_PATH);
    unlink(target);
    unlink(moved);
    remove_case(rc_path);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_clean_unlink_case(void) {
    char rc_path[PATH_MAX];
    char reply[REPLY_BYTES] = "";

    struct stat status = {0};

    int daemon;
    int exited;
    int fd;
    int wait_status = 0;

    CHECK(prepare_empty_case("clean", rc_path, sizeof rc_path) == 0);

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        remove_case(rc_path);

        return;
    }

    fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        CHECK(send_all(fd, "STOP\n") == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(!strcmp(reply, "OK stopped\n"));

        close(fd);
    }

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &wait_status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &wait_status);
    }
    else {
        CHECK(WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0);
    }

    errno = 0;

    CHECK(lstat(DAEMON_SOCKET_PATH, &status) < 0 && errno == ENOENT);

    fprintf(stderr, "daemond_stop_test: clean unlink case done\n");

    remove_case(rc_path);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_foreign_symlink_case(void) {
    char rc_path[PATH_MAX];
    char target[PATH_MAX];

    struct stat before = {0};
    struct stat after  = {0};

    int daemon;
    int exited;
    int wait_status = 0;

    snprintf(target, sizeof target, "/tmp/astia-daemond-foreign-%d", (int) getpid());

    unlink(target);

    CHECK(prepare_empty_case("foreign-link", rc_path, sizeof rc_path) == 0);
    CHECK(create_file_with(target, "outside\n") == 0);
    CHECK(symlink(target, DAEMON_SOCKET_PATH) == 0);
    CHECK(lstat(DAEMON_SOCKET_PATH, &before) == 0);
    CHECK(S_ISLNK(before.st_mode));

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        unlink(DAEMON_SOCKET_PATH);
        unlink(target);
        remove_case(rc_path);

        return;
    }

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &wait_status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &wait_status);
    }
    else {
        CHECK(WIFEXITED(wait_status) && WEXITSTATUS(wait_status) != 0);
    }

    CHECK(lstat(DAEMON_SOCKET_PATH, &after) == 0);
    CHECK(S_ISLNK(after.st_mode));
    CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);
    CHECK(read_file_matches(target, "outside\n"));

    fprintf(stderr, "daemond_stop_test: foreign symlink case done\n");

    unlink(DAEMON_SOCKET_PATH);
    unlink(target);
    remove_case(rc_path);
    unlink(DAEMON_SOCKET_FALLBACK);
}

static void run_disabled_case(const char* self) {
    char rc_path[128];
    char disabled_directory[160];
    char enabled_unit[160];
    char disabled_unit[160];
    char service_path[PATH_MAX];
    char reply[REPLY_BYTES] = "";

    long long elapsed = 0;
    int       daemon;
    int       exited;
    int       service_pid;
    int       status = 0;

    snprintf(rc_path, sizeof rc_path, "/tmp/astia-daemond-disabled-%d", (int) getpid());
    snprintf(service_path, sizeof service_path, "/tmp/astia-daemond-disabled-svc-%d",
             (int) getpid());
    snprintf(disabled_directory, sizeof disabled_directory, "%s/disabled", rc_path);
    snprintf(enabled_unit, sizeof enabled_unit, "%s/svc.yaml", rc_path);
    snprintf(disabled_unit, sizeof disabled_unit, "%s/disabled/svc.yaml", rc_path);

    remove_case(rc_path);
    unlink(service_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);

    CHECK(mkdir(rc_path, 0700) == 0);
    CHECK(mkdir(disabled_directory, 0700) == 0);
    CHECK(symlink(self, service_path) == 0);

    FILE* file = fopen(disabled_unit, "w");

    CHECK(file != NULL);

    if (!file) {
        remove_case(rc_path);
        unlink(service_path);

        return;
    }

    CHECK(fprintf(file, "exec: %s\nargs:\n  - graceful\n", service_path) > 0);
    CHECK(fclose(file) == 0);

    daemon = spawn_daemon(rc_path);

    CHECK(daemon > 0);

    if (daemon <= 0) {
        unlink(disabled_unit);
        rmdir(disabled_directory);
        remove_case(rc_path);
        unlink(service_path);

        return;
    }

    int fd = connect_control(START_TIMEOUT_MS);

    CHECK(fd >= 0);

    if (fd >= 0) {
        CHECK(send_all(fd, "STATUS\n") == 0);
        CHECK(read_reply(fd, reply, sizeof reply) == 0);
        CHECK(strstr(reply, "service=svc state=disabled") != NULL);

        close(fd);
    }

    CHECK(request("CONFIG LIST\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK svc\n"));

    CHECK(request("ENABLE missing\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "ERR unknown unit\n"));

    CHECK(request("ENABLE bad/name\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "ERR malformed request\n"));

    CHECK(request("ENABLE svc\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK enabled\n"));
    CHECK(access(enabled_unit, F_OK) == 0);
    CHECK(access(disabled_unit, F_OK) < 0 && errno == ENOENT);

    service_pid = wait_for_service(0);

    CHECK(service_pid > 0);

    CHECK(request("DISABLE svc\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK disabled\n"));
    CHECK(access(disabled_unit, F_OK) == 0);
    CHECK(access(enabled_unit, F_OK) < 0 && errno == ENOENT);

    if (service_pid > 0)
        CHECK(kill(service_pid, 0) < 0 && errno == ESRCH);

    CHECK(request("DISABLE svc\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK disabled\n"));

    CHECK(request("STOP\n", reply, sizeof reply, &elapsed) == 0);
    CHECK(!strcmp(reply, "OK stopped\n"));

    exited = wait_for_child(daemon, DAEMON_TIMEOUT_MS, &status);

    CHECK(exited);

    if (!exited) {
        kill(daemon, SIGKILL);
        (void) wait_for_child(daemon, 1000, &status);
    }
    else {
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    fprintf(stderr, "daemond_stop_test: disabled case done\n");

    unlink(disabled_unit);
    rmdir(disabled_directory);
    remove_case(rc_path);
    unlink(service_path);
    unlink(DAEMON_SOCKET_PATH);
    unlink(DAEMON_SOCKET_FALLBACK);
}

int main(int argc, char** argv) {
    char self[PATH_MAX];
    int  mode = service_main(argc, argv);

    if (mode >= 0)
        return mode;

    if (!realpath(argv[0], self)) {
        fprintf(stderr, "daemond_stop_test: cannot resolve %s\n", argv[0]);

        return 1;
    }

    run_protocol_case();
    run_disabled_case(self);
    run_slow_client_case();
    run_list_cases(self);
    run_live_socket_case();
    run_stale_socket_case();
    run_regular_file_case();
    run_replaced_file_case();
    run_replaced_symlink_case();
    run_clean_unlink_case();
    run_foreign_symlink_case();
    run_case(self, "graceful");
    run_case(self, "ignore");
    run_case(self, "restart");

    if (failures) {
        fprintf(stderr, "daemond_stop_test: %d failure(s)\n", failures);

        return 1;
    }

    printf("daemond_stop_test: passed\n");

    return 0;
}
