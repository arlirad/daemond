#pragma once

/* Start `exec` in a new session on `tty`, with the terminal as stdin,
 * stdout and stderr, the way a getty does.  `tty` must be a /dev node.
 * Returns the child pid, or -1 when the fork itself failed. */
int spawn_on_tty(const char* tty, const char* exec, char* const argv[],
                 char* const envp[]);
