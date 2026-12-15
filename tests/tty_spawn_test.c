#include "tty_spawn.h"
#include <sys/wait.h>

#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int failures;

static void check(int condition, const char* expression, int line) {
    if (condition)
        return;

    fprintf(stderr, "FAIL tty_spawn_test.c:%d: %s\n", line, expression);

    ++failures;
}

#define CHECK(condition) check((condition) != 0, #condition, __LINE__)

/* The child half: runs with the pty already as its controlling terminal and
 * prints what the session looks like from inside. */
static int report(void) {
    char name[128] = {0};

    const int tty = isatty(STDIN_FILENO);

    if (ttyname_r(STDIN_FILENO, name, sizeof name) != 0)
        name[0] = '\0';

    printf("tty=%d sid=%d pgrp=%d fg=%d name=%s\n", tty, (int) getsid(0), (int) getpgrp(),
           (int) tcgetpgrp(STDIN_FILENO), name);
    fflush(stdout);

    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "tty-report") == 0)
        return report();

    const int master = posix_openpt(O_RDWR | O_NOCTTY);

    CHECK(master >= 0);
    CHECK(grantpt(master) == 0);
    CHECK(unlockpt(master) == 0);

    char* slave_name = ptsname(master);

    CHECK(slave_name != NULL);

    char self[512] = {0};

    CHECK(readlink("/proc/self/exe", self, sizeof self - 1) > 0);

    char* child_argv[] = {self, (char*) "tty-report", NULL};
    char* child_envp[] = {NULL};

    const int pid = spawn_on_tty(slave_name, self, child_argv, child_envp);

    CHECK(pid > 0);

    char          buffer[256] = {0};
    struct pollfd descriptor  = {master, POLLIN, 0};

    CHECK(poll(&descriptor, 1, 5000) > 0);

    const ssize_t got = read(master, buffer, sizeof buffer - 1);

    CHECK(got > 0);

    int status = 0;

    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    int  tty = 0, sid = 0, pgrp = 0, foreground = 0;
    char name[128] = {0};

    if (got > 0) {
        (void) sscanf(buffer, "tty=%d sid=%d pgrp=%d fg=%d name=%127s", &tty, &sid, &pgrp,
                      &foreground, name);
    }

    CHECK(tty == 1);
    CHECK(sid == pid);
    CHECK(pgrp == pid);
    CHECK(foreground == pid);
    CHECK(strstr(name, "pts") != NULL);

    close(master);

    printf("tty_spawn_test: %s\n", failures == 0 ? "ok" : "failed");

    return failures == 0 ? 0 : 1;
}
