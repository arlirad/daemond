#include "check.h"
#include "daemond.h"

#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* A child that has already exec'd cannot be moved into a process group by
 * its parent: setpgid() fails with EACCES.  That is not a service failure -
 * the child is healthy - so the supervisor must not kill it. */
int main(void) {
    const pid_t pid = fork();

    if (pid == 0) {
        execl("/bin/sleep", "sleep", "30", (char*) 0);
        _exit(127);
    }

    CHECK(pid > 0);

    /* Let the child replace its image so the parent-side call races like
     * the real spawn path. */
    const struct timespec settle = {0, 200000000};

    nanosleep(&settle, 0);

    errno          = 0;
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
