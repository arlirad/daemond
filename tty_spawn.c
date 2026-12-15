#include "tty_spawn.h"

#include <sys/ioctl.h>

#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;

int spawn_on_tty(const char* tty, const char* exec, char* const argv[],
                 char* const envp[]) {
    const int pid = fork();

    if (pid != 0)
        return pid;

    if (setsid() < 0)
        _exit(127);

    const int terminal = open(tty, O_RDWR | O_NOCTTY);

    if (terminal < 0)
        _exit(127);

    if (ioctl(terminal, TIOCSCTTY, 0) < 0)
        _exit(127);

    if (dup2(terminal, STDIN_FILENO) < 0 || dup2(terminal, STDOUT_FILENO) < 0 ||
        dup2(terminal, STDERR_FILENO) < 0)
        _exit(127);

    if (terminal > STDERR_FILENO)
        close(terminal);

    execve(exec, argv, envp != NULL ? envp : environ);

    _exit(127);
}
