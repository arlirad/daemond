#pragma once

#include <sys/ioctl.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;

/* One line naming the step that failed, written to the supervisor's stderr
 * (kept in `diagnostics` across the tty dup2) and to the current stderr. */
static inline void spawn_fail(int diagnostics, const char* stage) {
    char message[128];

    const int used =
        snprintf(message, sizeof message, "getty: %s failed: errno=%d\n", stage, errno);

    if (used <= 0)
        return;

    const size_t length =
        (size_t) used < sizeof message ? (size_t) used : sizeof message - 1;

    if (diagnostics >= 0)
        (void) write(diagnostics, message, length);

    if (diagnostics != STDERR_FILENO)
        (void) write(STDERR_FILENO, message, length);
}

/* Start `exec` in a new session on `tty`, with the terminal as stdin,
 * stdout and stderr, the way a getty does.  `tty` must be a /dev node.
 * Returns the child pid, or -1 when the fork itself failed.  Header-inline
 * so the supervisor and its host test share one definition without a
 * separate object in every image that links daemond. */
static inline int spawn_on_tty(const char* tty, const char* exec, char* const argv[],
                               char* const envp[]) {
    const int pid = fork();
    if (pid != 0)
        return pid;

    // Keep the supervisor's stderr reachable after the tty replaces fd 2, so
    // a failed exec is still visible in the serial log.
    const int diagnostics = dup(STDERR_FILENO);
    if (diagnostics >= 0)
        (void) fcntl(diagnostics, F_SETFD, FD_CLOEXEC);

    if (setsid() < 0) {
        spawn_fail(diagnostics, "setsid");
        _exit(127);
    }

    const int terminal = open(tty, O_RDWR | O_NOCTTY);
    if (terminal < 0) {
        spawn_fail(diagnostics, "open");
        _exit(127);
    }

    if (ioctl(terminal, TIOCSCTTY, 0) < 0) {
        spawn_fail(diagnostics, "TIOCSCTTY");
        _exit(127);
    }

    if (dup2(terminal, STDIN_FILENO) < 0 || dup2(terminal, STDOUT_FILENO) < 0 ||
        dup2(terminal, STDERR_FILENO) < 0) {
        spawn_fail(diagnostics, "dup2");
        _exit(127);
    }

    if (terminal > STDERR_FILENO)
        close(terminal);

    execve(exec, argv, envp != NULL ? envp : environ);

    spawn_fail(diagnostics, "execve");

    _exit(127);
}
