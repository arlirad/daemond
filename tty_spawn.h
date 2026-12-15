#pragma once

#include <sys/ioctl.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;

/* One line on the inherited stderr (or on the tty once it is installed),
 * naming the step that failed so a silent exit 127 is diagnosable. */
static inline void spawn_report(const char* stage) {
    char message[128];

    const int used =
        snprintf(message, sizeof message, "getty: %s failed: errno=%d\n", stage, errno);

    if (used > 0)
        (void) write(STDERR_FILENO, message,
                     (size_t) used < sizeof message ? (size_t) used : sizeof message - 1);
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

    if (setsid() < 0) {
        spawn_report("setsid");
        _exit(127);
    }

    const int terminal = open(tty, O_RDWR | O_NOCTTY);
    if (terminal < 0) {
        spawn_report("open");
        _exit(127);
    }

    if (ioctl(terminal, TIOCSCTTY, 0) < 0) {
        spawn_report("TIOCSCTTY");
        _exit(127);
    }

    if (dup2(terminal, STDIN_FILENO) < 0 || dup2(terminal, STDOUT_FILENO) < 0 ||
        dup2(terminal, STDERR_FILENO) < 0) {
        spawn_report("dup2");
        _exit(127);
    }

    if (terminal > STDERR_FILENO)
        close(terminal);

    execve(exec, argv, envp != NULL ? envp : environ);

    spawn_report("execve");

    _exit(127);
}
