#include "check.h"
#include "daemond.h"
#include <sys/wait.h>

#include <signal.h>
#include <unistd.h>

/* A child that has already exec'd cannot be moved into a process group by
 * its parent: setpgid() fails with EACCES.  That is not a service failure -
 * the child is healthy - so the supervisor must not kill it. */
int main(void) {
    int ready[2];

    CHECK(pipe(ready) == 0);

    const pid_t pid = fork();
    if (pid == 0) {
        close(ready[0]);
        dup2(ready[1], 3);
        close(ready[1]);

        /* The shell is the exec'd image; it reports through the pipe that
         * the exec happened, then stays alive like a service. */
        execl("/bin/sh", "sh", "-c", "echo ready >&3; exec sleep 30", (char*) 0);
        _exit(127);
    }

    CHECK(pid > 0);

    close(ready[1]);

    char token = 0;

    CHECK(read(ready[0], &token, 1) == 1);
    close(ready[0]);

    errno = 0;

    const int result = setpgid(pid, pid);
    const int error  = errno;

    CHECK(result < 0);
    CHECK(error == EACCES);
    CHECK(service_process_group_error(error) == 0);
    CHECK(service_process_group_error(ESRCH) == 0);
    CHECK(service_process_group_error(EPERM) != 0);

    kill(pid, SIGKILL);
    waitpid(pid, 0, 0);

    return failures != 0;
}
