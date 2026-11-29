#include "reply.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(int condition, const char* expression, int line) {
    if (condition)
        return;

    fprintf(stderr, "FAIL reply_test.c:%d: %s\n", line, expression);

    ++failures;
}

#define CHECK(condition) check((condition) != 0, #condition, __LINE__)

static void test_field_escapes_line_breaks(void) {
    char buffer[64];

    size_t used = 0;

    buffer[0] = '\0';

    reply_append_literal(buffer, sizeof buffer, &used, "service=");
    reply_append_field(buffer, sizeof buffer, &used, "evil\nservice=x");

    CHECK(!strcmp(buffer, "service=evil\\x0aservice=x"));
    CHECK(strchr(buffer, '\n') == NULL);
    CHECK(strchr(buffer, '\r') == NULL);
}

static void test_field_escapes_every_control_byte(void) {
    char buffer[16];

    for (int byte = 1; byte < 0x20; ++byte) {
        const char input[] = {(char) byte, '\0'};

        char expected[8];

        size_t used = 0;

        snprintf(expected, sizeof expected, "\\x%02x", byte);

        buffer[0] = '\0';

        reply_append_field(buffer, sizeof buffer, &used, input);

        CHECK(!strcmp(buffer, expected));
    }

    const char delete_input[] = {(char) 0x7f, '\0'};

    size_t used = 0;

    buffer[0] = '\0';

    reply_append_field(buffer, sizeof buffer, &used, delete_input);

    CHECK(!strcmp(buffer, "\\x7f"));
}

static void test_field_keeps_printable_text(void) {
    char buffer[64];

    size_t used = 0;

    buffer[0] = '\0';

    reply_append_field(buffer, sizeof buffer, &used, "valid-name_1.2");

    CHECK(!strcmp(buffer, "valid-name_1.2"));
    CHECK(used == strlen("valid-name_1.2"));
}

static void test_field_truncation_never_leaks_control(void) {
    char buffer[7];

    size_t used = 0;

    buffer[0] = '\0';

    reply_append_field(buffer, sizeof buffer, &used, "\n\n");

    CHECK(strchr(buffer, '\n') == NULL);
    CHECK(used == sizeof buffer - 1);
}

static void test_literal_is_bounded(void) {
    char buffer[5];

    size_t used = 0;

    buffer[0] = '\0';

    reply_append_literal(buffer, sizeof buffer, &used, "abcdef");
    CHECK(!strcmp(buffer, "abcd"));
    CHECK(used == 4);

    reply_append_literal(buffer, sizeof buffer, &used, "more");
    CHECK(!strcmp(buffer, "abcd"));
}

static void test_escape_copy(void) {
    char escaped[16];

    CHECK(reply_escape(escaped, sizeof escaped, "a\tb") == 6);
    CHECK(!strcmp(escaped, "a\\x09b"));
    CHECK(reply_escape(escaped, 0, "a") == 0);
}

int main(void) {
    test_field_escapes_line_breaks();
    test_field_escapes_every_control_byte();
    test_field_keeps_printable_text();
    test_field_truncation_never_leaks_control();
    test_literal_is_bounded();
    test_escape_copy();

    if (failures) {
        fprintf(stderr, "reply_test: %d failure(s)\n", failures);

        return 1;
    }

    printf("reply_test: passed\n");

    return 0;
}
