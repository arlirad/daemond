#pragma once

#include <stdio.h>

/* Shared failure counter for the host tests; one test binary is one
 * translation unit, so a static definition in the header is enough. */
static int failures;

static void check(int condition, const char* expression, int line) {
    if (condition)
        return;

    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, line, expression);

    ++failures;
}

#define CHECK(condition) check((condition) != 0, #condition, __LINE__)
