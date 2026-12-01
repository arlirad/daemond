#include <daemon_protocol.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int cu_daemonctl_main(int argc, char** argv);

enum {
    WRITE_OK,
    WRITE_FAIL_EIO,
    WRITE_FAIL_EPIPE,
    WRITE_FAIL_ZERO,
    WRITE_PARTIAL_THEN_FAIL
};

typedef struct {
    char   data[DAEMON_RESPONSE_MAX + 2];
    size_t length;
} capture_buffer;

static capture_buffer stdout_capture;
static size_t         stdout_calls;
static capture_buffer stderr_capture;
static int            write_mode;
static const char*    reply_data;
static size_t         reply_length;
static size_t         reply_chunk;

static void capture_append(capture_buffer* capture, const void* data, size_t size) {
    size_t room = sizeof capture->data - 1 - capture->length;

    if (size > room)
        size = room;

    memcpy(capture->data + capture->length, data, size);

    capture->length += size;
    capture->data[capture->length] = '\0';
}

ssize_t daemonctl_test_write(int fd, const void* data, size_t length) {
    if (fd == 2) {
        capture_append(&stderr_capture, data, length);

        return (ssize_t) length;
    }

    if (fd != 1)
        return write(fd, data, length);

    ++stdout_calls;

    switch (write_mode) {
    case WRITE_FAIL_EIO:
        errno = EIO;

        return -1;
    case WRITE_FAIL_EPIPE:
        errno = EPIPE;

        return -1;
    case WRITE_FAIL_ZERO:
        errno = 0;

        return 0;
    case WRITE_PARTIAL_THEN_FAIL:
        if (stdout_calls == 1 && length != 0) {
            size_t partial = length - 1;

            capture_append(&stdout_capture, data, partial);

            return (ssize_t) partial;
        }

        errno = EIO;

        return -1;
    default:
        capture_append(&stdout_capture, data, length);

        return (ssize_t) length;
    }
}

static int listen_at(const char* path) {
    struct sockaddr_un address;

    size_t path_length = strlen(path);

    if (path_length >= sizeof address.sun_path)
        return -1;

    (void) unlink(path);

    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;

    memset(&address, 0, sizeof address);

    address.sun_family = AF_UNIX;

    memcpy(address.sun_path, path, path_length + 1);

    unsigned int length =
        (unsigned int) (offsetof(struct sockaddr_un, sun_path) + path_length);

    if (bind(listener, (struct sockaddr*) &address, length) != 0 ||
        listen(listener, 1) != 0) {
        close(listener);

        return -1;
    }

    return listener;
}

static int serve_reply(int listener, const char* request) {
    char   buffer[DAEMON_PROTOCOL_MAX];
    size_t length = 0;

    int client = accept(listener, NULL, NULL);
    if (client < 0)
        return 1;

    while (length + 1 < sizeof buffer) {
        ssize_t got = read(client, buffer + length, sizeof buffer - 1 - length);

        if (got < 0 && errno == EINTR)
            continue;

        if (got <= 0)
            break;

        length += (size_t) got;

        if (memchr(buffer, '\n', length) != NULL)
            break;
    }

    int matched = length == strlen(request) && memcmp(buffer, request, length) == 0;

    size_t offset = 0;

    const size_t chunk = reply_chunk ? reply_chunk : reply_length;

    while (offset < reply_length) {
        size_t  step = reply_length - offset;
        ssize_t written;

        if (step > chunk)
            step = chunk;

        written = write(client, reply_data + offset, step);

        if (written < 0 && errno == EINTR)
            continue;

        if (written <= 0)
            break;

        offset += (size_t) written;

        if (reply_chunk && offset < reply_length) {
            struct timespec delay = {0, 1000 * 1000};

            while (nanosleep(&delay, NULL) != 0 && errno == EINTR) {
            }
        }
    }

    close(client);

    return matched ? 0 : 1;
}

typedef struct {
    const char* name;
    int         mode;
    int         expected_status;
    const char* expected_stdout;
    const char* expected_stderr;
    size_t      expected_calls;
    const char* response;
    size_t      response_length;
    size_t      chunk_size;
    size_t      filler;
    char        fill;
    const char* command;
    const char* operand;
    const char* request;
} write_case;

static size_t generated_reply(size_t filler, char fill, char* response, char* expected) {
    memcpy(response, "OK ", 3);
    memset(response + 3, fill, filler);

    response[3 + filler] = '\n';
    response[4 + filler] = '\0';

    memset(expected, fill, filler);

    expected[filler]     = '\n';
    expected[filler + 1] = '\0';

    return filler + 4;
}

static int run_case(int listener, const write_case* test) {
    char response_buffer[DAEMON_RESPONSE_MAX + 2];
    char expected_buffer[DAEMON_RESPONSE_MAX + 2];

    const char* expected = test->expected_stdout;

    size_t expected_length = test->expected_stdout ? strlen(test->expected_stdout) : 0;

    if (test->response) {
        reply_data   = test->response;
        reply_length = test->response_length;
    }
    else if (test->filler) {
        reply_data = response_buffer;
        reply_length =
            generated_reply(test->filler, test->fill, response_buffer, expected_buffer);

        if (!expected) {
            expected        = expected_buffer;
            expected_length = strlen(expected_buffer);
        }
    }
    else {
        reply_data   = "OK hello\n";
        reply_length = strlen(reply_data);
    }

    reply_chunk = test->chunk_size;

    stdout_capture.length  = 0;
    stdout_capture.data[0] = '\0';
    stdout_calls           = 0;
    stderr_capture.length  = 0;
    stderr_capture.data[0] = '\0';
    write_mode             = test->mode;

    pid_t server = fork();
    if (server < 0) {
        printf("%s: fork failed\n", test->name);

        return 1;
    }

    if (server == 0)
        _Exit(serve_reply(listener, test->request ? test->request : "STATUS\n"));

    char* argv[4] = {(char*) "daemonctl",
                     (char*) (test->command ? test->command : "status"), 0, 0};
    int   argc    = 2;

    if (test->operand) {
        argv[2] = (char*) test->operand;
        argc    = 3;
    }

    int status = cu_daemonctl_main(argc, argv);

    write_mode = WRITE_OK;

    int server_status = 0;

    if (waitpid(server, &server_status, 0) != server || !WIFEXITED(server_status) ||
        WEXITSTATUS(server_status) != 0) {
        printf("%s: daemon server failed\n", test->name);

        return 1;
    }

    if (status != test->expected_status) {
        printf("%s: status %d, expected %d\n", test->name, status, test->expected_status);

        return 1;
    }

    if (stdout_capture.length != expected_length ||
        memcmp(stdout_capture.data, expected, stdout_capture.length) != 0) {
        printf("%s: unexpected stdout (%s)\n", test->name, stdout_capture.data);

        return 1;
    }

    if (strstr(stderr_capture.data, test->expected_stderr) == NULL) {
        printf("%s: missing stderr report\n", test->name);

        return 1;
    }

    if (stdout_calls != test->expected_calls) {
        printf("%s: %zu stdout writes, expected %zu\n", test->name, stdout_calls,
               test->expected_calls);

        return 1;
    }

    return 0;
}

int main(void) {
    int listener = listen_at(DAEMON_SOCKET_PATH);
    if (listener < 0) {
        printf("daemonctl write test failed: listen\n");

        return 1;
    }

    write_case cases[] = {
        {"success", .mode = WRITE_OK, .expected_status = 0, .expected_stdout = "hello\n",
         .expected_stderr = "", .expected_calls = 1},
        {"eio", .mode = WRITE_FAIL_EIO, .expected_status = 1, .expected_stdout = "",
         .expected_stderr = "daemonctl: Input/output error", .expected_calls = 1},
        {"epipe", .mode = WRITE_FAIL_EPIPE, .expected_status = 1, .expected_stdout = "",
         .expected_stderr = "daemonctl: Broken pipe", .expected_calls = 1},
        {"zero progress", .mode = WRITE_FAIL_ZERO, .expected_status = 1,
         .expected_stdout = "", .expected_stderr = "daemonctl: Broken pipe",
         .expected_calls = 1},
        {"partial then failure", .mode = WRITE_PARTIAL_THEN_FAIL, .expected_status = 1,
         .expected_stdout = "hello", .expected_stderr = "daemonctl: Input/output error",
         .expected_calls = 2},
        {"two kilobyte reply", .mode = WRITE_OK, .expected_status = 0,
         .expected_stderr = "", .expected_calls = 1, .filler = 2044, .fill = 'a'},
        {"reply at limit", .mode = WRITE_OK, .expected_status = 0, .expected_stderr = "",
         .expected_calls = 1, .filler = DAEMON_RESPONSE_MAX - 4, .fill = 'b'},
        {"reply over limit", .mode = WRITE_OK, .expected_status = 1,
         .expected_stdout = "", .expected_stderr = "daemon response exceeds",
         .expected_calls = 0, .filler = DAEMON_RESPONSE_MAX - 3, .fill = 'c'},
        {"reply in several reads", .mode = WRITE_OK, .expected_status = 0,
         .expected_stdout = "one\ntwo\n", .expected_stderr = "", .expected_calls = 1,
         .response = "OK one\ntwo\n", .response_length = 11, .chunk_size = 4},
        {"enable", .mode = WRITE_OK, .expected_status = 0,
         .expected_stdout = "enabled\n", .expected_stderr = "", .expected_calls = 1,
         .response = "OK enabled\n", .response_length = 11, .command = "enable",
         .operand = "sshd", .request = "ENABLE sshd\n"},
        {"disable", .mode = WRITE_OK, .expected_status = 0,
         .expected_stdout = "disabled\n", .expected_stderr = "", .expected_calls = 1,
         .response = "OK disabled\n", .response_length = 12, .command = "disable",
         .operand = "sshd", .request = "DISABLE sshd\n"},
    };

    int status = 0;

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        if (run_case(listener, &cases[i]) != 0) {
            status = 1;

            break;
        }
    }

    if (status == 0) {
        stdout_capture.length  = 0;
        stdout_capture.data[0] = '\0';
        stderr_capture.length  = 0;
        stderr_capture.data[0] = '\0';

        char* argv[] = {"daemonctl", "enable", "bad/name"};

        if (cu_daemonctl_main(3, argv) != 2) {
            printf("invalid unit name: unexpected status\n");

            status = 1;
        }
        else if (stdout_capture.length != 0 ||
                 strstr(stderr_capture.data, "invalid unit name") == NULL) {
            printf("invalid unit name: unexpected output\n");

            status = 1;
        }
    }

    close(listener);
    (void) unlink(DAEMON_SOCKET_PATH);

    if (status == 0)
        printf("daemonctl write tests ok\n");

    return status;
}
