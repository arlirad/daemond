#pragma once

/* The small output helpers daemonctl needs.  The supervisor itself does not
 * use this header; daemonctl is a normal user program and keeps its own copy
 * of the coreutils-style diagnostics so this repository does not depend on
 * the coreutils build. */

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

#define CU_STDIN 0
#define CU_STDOUT 1
#define CU_STDERR 2

static int cu_write_all(int fd, const void* data, size_t length) {
    const char* bytes = (const char*) data;

    while (length != 0) {
        long written = write(fd, bytes, (unsigned long) length);

        if (written < 0 && errno == EINTR)
            continue;

        if (written == 0) {
            errno = EPIPE;

            return -1;
        }

        if (written < 0)
            return -1;

        bytes += written;
        length -= (size_t) written;
    }

    return 0;
}

static int cu_puts_fd(int fd, const char* text) {
    return cu_write_all(fd, text, __builtin_strlen(text));
}

static int cu_usage(const char* name, const char* synopsis) {
    cu_puts_fd(CU_STDERR, "usage: ");
    cu_puts_fd(CU_STDERR, name);

    if (synopsis[0] != '\0') {
        cu_puts_fd(CU_STDERR, " ");
        cu_puts_fd(CU_STDERR, synopsis);
    }

    cu_puts_fd(CU_STDERR, "\n");

    return 2;
}

static int cu_error(const char* name, const char* detail) {
    cu_write_all(CU_STDERR, name, __builtin_strlen(name));
    cu_write_all(CU_STDERR, ": ", 2);
    cu_write_all(CU_STDERR, detail, __builtin_strlen(detail));
    cu_write_all(CU_STDERR, "\n", 1);

    return 1;
}
