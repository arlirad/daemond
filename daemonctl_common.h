#pragma once

/* daemonctl is a normal user program: its diagnostics come from the shared
 * userspace helper library. */

#include <astia/utils/help.h>
#include <astia/utils/io.h>

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
