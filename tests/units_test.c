#include "check.h"
#include "units.h"
#include <sys/stat.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* fault_path;
static long        fault_skip;
static FILE*       fault_stream;
static int         fault_hits;
static int         fault_error;

FILE* __real_fopen(const char* path, const char* mode);
int   __real_fgetc(FILE* file);
int   __real_ferror(FILE* file);

FILE* __wrap_fopen(const char* path, const char* mode) {
    FILE* file = __real_fopen(path, mode);

    if (file && fault_path && !strcmp(path, fault_path))
        fault_stream = file;

    return file;
}

int __wrap_fgetc(FILE* file) {
    if (file && file == fault_stream) {
        if (fault_skip == 0) {
            ++fault_hits;

            fault_error = 1;
            errno       = EIO;

            return EOF;
        }

        --fault_skip;
    }

    return __real_fgetc(file);
}

int __wrap_ferror(FILE* file) {
    if (fault_error) {
        fault_error = 0;

        return 1;
    }

    return __real_ferror(file);
}

static char root[160];

static void make_root(void) {
    const char* temporary = getenv("TMPDIR");

    if (temporary == NULL || *temporary == '\0')
        temporary = "/tmp";

    if (snprintf(root, sizeof root, "%s/astia-units-test-%d", temporary,
                 (int) getpid()) >= (int) sizeof root) {
        fprintf(stderr, "units_test: root path is too long\n");
        exit(2);
    }

    char command[200];

    if (snprintf(command, sizeof command, "rm -rf %s", root) >= (int) sizeof command) {
        fprintf(stderr, "units_test: cleanup command is too long\n");
        exit(2);
    }

    (void) system(command);
    CHECK(mkdir(root, 0700) == 0);
}

static int write_data(const char* name, const char* data, size_t size) {
    char path[240];

    snprintf(path, sizeof path, "%s/%s", root, name);

    FILE* file = fopen(path, "w");
    if (!file)
        return -1;

    const int written = fwrite(data, 1, size, file) == size;

    fclose(file);

    return written ? 0 : -1;
}

static int write_file(const char* name, const char* text) {
    return write_data(name, text, strlen(text));
}

static int load(struct unit* units, int capacity, int* count) {
    return units_load(root, units, capacity, count);
}

static void remove_root(void) {
    char command[200];

    if (snprintf(command, sizeof command, "rm -rf %s", root) >= (int) sizeof command) {
        fprintf(stderr, "units_test: cleanup command is too long\n");
        exit(2);
    }

    (void) system(command);
}

static void remove_file(const char* name) {
    char path[240];

    snprintf(path, sizeof path, "%s/%s", root, name);
    (void) unlink(path);
}

static void test_duplicate_restart_keys(void) {
    struct unit units[2];

    int count = 0;

    CHECK(write_file("dup.yaml", "exec: /bin/true\n"
                                 "restart: always\n"
                                 "restart: always\n") == 0);
    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 1);
    CHECK(count == 1 && units[0].failure_only == 0);
    CHECK(count == 1 && units[0].max_restarts == UNIT_DEFAULT_RESTARTS);
    remove_file("dup.yaml");

    CHECK(write_file("dup.yaml", "exec: /bin/true\n"
                                 "restart: on-failure\n"
                                 "restart: always\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 1);
    CHECK(count == 1 && units[0].failure_only == 0);
    remove_file("dup.yaml");

    CHECK(write_file("dup.yaml", "exec: /bin/true\n"
                                 "restart: always\n"
                                 "restart: on-failure\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 1);
    CHECK(count == 1 && units[0].failure_only == 1);
    remove_file("dup.yaml");

    CHECK(write_file("dup.yaml", "exec: /bin/true\n"
                                 "restart: on-failure\n"
                                 "restart: no\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 0);
    CHECK(count == 1 && units[0].failure_only == 0);
    CHECK(count == 1 && units[0].max_restarts == 0);
    remove_file("dup.yaml");
}

static void test_reload_clears_stale_flags(void) {
    struct unit units[2];

    int count = 0;

    CHECK(write_file("reload.yaml", "exec: /bin/true\nrestart: on-failure\n") == 0);
    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 1);
    CHECK(count == 1 && units[0].failure_only == 1);

    CHECK(write_file("reload.yaml", "exec: /bin/true\nrestart: always\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 1);
    CHECK(count == 1 && units[0].failure_only == 0);

    CHECK(write_file("reload.yaml", "exec: /bin/true\nrestart: no\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && units[0].restart == 0);
    CHECK(count == 1 && units[0].failure_only == 0);
    remove_file("reload.yaml");
}

static void test_parse(void) {
    CHECK(write_file("README", "ignored\n") == 0);
    CHECK(write_file("aaa.yaml", "description: \"quoted description # not a comment\"\n"
                                 "exec: '/bin/echo'\n"
                                 "args:\n"
                                 "    - \"hello world\"\n"
                                 "    - plain\n"
                                 "restart: on-failure\n"
                                 "restart-limit: 2\n"
                                 "working-directory: /tmp\n"
                                 "tty: /dev/ttv0\n"
                                 "environment:\n"
                                 "    PATH: /bin:/usr/bin\n"
                                 "    EMPTY: \"\"\n") == 0);
    CHECK(write_file("zzz.yaml", "exec: /bin/true\n") == 0);

    struct unit units[4];

    int count = 0;

    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 2);

    if (count != 2) {
        remove_root();

        return;
    }

    CHECK(!strcmp(units[0].name, "aaa"));
    CHECK(!strcmp(units[0].exec, "/bin/echo"));
    CHECK(units[0].argc == 2);
    CHECK(!strcmp(units[0].argv[0], "/bin/echo"));
    CHECK(!strcmp(units[0].argv[1], "hello world"));
    CHECK(!strcmp(units[0].argv[2], "plain"));
    CHECK(units[0].argv[3] == NULL);
    CHECK(units[0].restart == 1);
    CHECK(units[0].failure_only == 1);
    CHECK(units[0].max_restarts == 2);
    CHECK(!strcmp(units[0].working_directory, "/tmp"));
    CHECK(!strcmp(units[0].tty, "/dev/ttv0"));
    CHECK(units[0].envc == 2);
    CHECK(!strcmp(units[0].envp[0], "PATH=/bin:/usr/bin"));
    CHECK(!strcmp(units[0].envp[1], "EMPTY="));
    CHECK(units[0].envp[2] == NULL);

    CHECK(!strcmp(units[1].name, "zzz"));
    CHECK(units[1].argc == 0);
    CHECK(units[1].restart == 0);
    CHECK(units[1].max_restarts == 0);
}

static void test_scalar_quoting(void) {
    struct unit units[2];

    int count = 0;

    CHECK(write_file("quote.yaml", "# note: a comment line with a colon\n"
                                   "description: it's fine\n"
                                   "exec: \"/bin/true\"\n"
                                   "args:\n"
                                   "    - don't stop # note\n"
                                   "    - 'tis plain # note\n"
                                   "    - \"hash # literal\"\n"
                                   "    - plain # comment\n"
                                   "    - \"say \\\"hi\\\" # literal\"\n"
                                   "    - 'it''s # literal'\n"
                                   "    - a#b\n"
                                   "working-directory: '/tmp'\n"
                                   "environment:\n"
                                   "    HASH: \"a # b\"\n") == 0);
    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1);

    if (count == 1) {
        CHECK(!strcmp(units[0].exec, "/bin/true"));
        CHECK(!strcmp(units[0].working_directory, "/tmp"));
        CHECK(units[0].argc == 7);
        CHECK(!strcmp(units[0].argv[1], "don't stop"));
        CHECK(!strcmp(units[0].argv[2], "'tis plain"));
        CHECK(!strcmp(units[0].argv[3], "hash # literal"));
        CHECK(!strcmp(units[0].argv[4], "plain"));
        CHECK(!strcmp(units[0].argv[5], "say \"hi\" # literal"));
        CHECK(!strcmp(units[0].argv[6], "it's # literal"));
        CHECK(!strcmp(units[0].argv[7], "a#b"));
        CHECK(units[0].envc == 1);
        CHECK(!strcmp(units[0].envp[0], "HASH=a # b"));
    }

    remove_file("quote.yaml");

    CHECK(write_file("quote.yaml", "exec: '/bin/true' # trailing\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && !strcmp(units[0].exec, "/bin/true"));
    remove_file("quote.yaml");

    CHECK(write_file("quote.yaml", "exec: /bin/true # trailing\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && !strcmp(units[0].exec, "/bin/true"));
    remove_file("quote.yaml");
}

static void test_default_restarts(void) {
    CHECK(write_file("only.yaml", "exec: /bin/true\nrestart: always\n") == 0);

    struct unit units[2];

    int count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1);
    CHECK(count == 1 && units[0].restart == 1);
    CHECK(count == 1 && units[0].max_restarts == UNIT_DEFAULT_RESTARTS);

    char path[240];

    snprintf(path, sizeof path, "%s/only.yaml", root);
    unlink(path);
}

static void test_rejected(const char* text) {
    CHECK(write_file("bad.yaml", text) == 0);

    struct unit units[2];

    int count = 0;

    CHECK(load(units, 2, &count) < 0);

    char path[240];

    snprintf(path, sizeof path, "%s/bad.yaml", root);
    unlink(path);
}

static void test_name_charset(void) {
    CHECK(unit_name_valid("valid-name_1.2", sizeof "valid-name_1.2" - 1));
    CHECK(!unit_name_valid("", 0));
    CHECK(!unit_name_valid("bad\nname", sizeof "bad\nname" - 1));
    CHECK(!unit_name_valid("bad\rname", sizeof "bad\rname" - 1));
    CHECK(!unit_name_valid("bad name", sizeof "bad name" - 1));
    CHECK(!unit_name_valid("bad/name", sizeof "bad/name" - 1));
    CHECK(!unit_name_valid(".", 1));
    CHECK(!unit_name_valid("..", 2));
    CHECK(!unit_name_valid("bad\0name", sizeof "bad\0name" - 1));
    CHECK(!unit_name_valid("bad\x01name", sizeof "bad\x01name" - 1));
    CHECK(!unit_name_valid("bad\\name", sizeof "bad\\name" - 1));
}

static void test_name_length(void) {
    char name[UNIT_NAME_MAX + 1];

    memset(name, 'a', sizeof name);

    name[sizeof name - 1] = '\0';

    CHECK(unit_name_valid(name, UNIT_NAME_MAX - 1));
    CHECK(!unit_name_valid(name, UNIT_NAME_MAX));

    CHECK(write_file("valid.yaml", "exec: /bin/true\n") == 0);

    struct unit units[2];

    int count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && !strcmp(units[0].name, "valid"));
    remove_file("valid.yaml");

    char filename[UNIT_NAME_MAX + 8];

    memset(filename, 'b', UNIT_NAME_MAX - 1);

    filename[UNIT_NAME_MAX - 1] = '\0';

    strcat(filename, ".yaml");

    CHECK(write_file(filename, "exec: /bin/true\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) == 0);
    CHECK(count == 1 && strlen(units[0].name) == UNIT_NAME_MAX - 1);
    remove_file(filename);

    memset(filename, 'c', UNIT_NAME_MAX);

    filename[UNIT_NAME_MAX] = '\0';

    strcat(filename, ".yaml");

    CHECK(write_file(filename, "exec: /bin/true\n") == 0);

    count = 0;

    CHECK(load(units, 2, &count) < 0);
    remove_file(filename);
}

static void test_name_rejected_on_load(const char* filename) {
    CHECK(write_file(filename, "exec: /bin/true\n") == 0);

    struct unit units[2];

    int count = 0;

    CHECK(load(units, 2, &count) < 0);
    remove_file(filename);
}

static void test_name_validation_on_load(void) {
    test_name_rejected_on_load("bad\nname.yaml");
    test_name_rejected_on_load("bad\rname.yaml");
    test_name_rejected_on_load("bad name.yaml");
    test_name_rejected_on_load("...yaml");
}

static void reset_fault(void) {
    fault_path   = NULL;
    fault_skip   = 0;
    fault_stream = NULL;
    fault_hits   = 0;
    fault_error  = 0;
}

static void test_read_error_rejected(void) {
    reset_fault();
    CHECK(write_file("good.yaml", "exec: /bin/false\n") == 0);
    CHECK(write_file("bad.yaml", "exec: /bin/true\nrestart: always\n") == 0);

    char path[240];

    snprintf(path, sizeof path, "%s/bad.yaml", root);

    struct unit units[2];
    struct unit untouched;

    memset(&untouched, 0x5a, sizeof untouched);
    memset(units, 0x5a, sizeof units);

    fault_path = path;
    fault_skip = (long) strlen("exec: /bin/true\n");

    int count = 0;

    CHECK(load(units, 2, &count) < 0);
    CHECK(fault_hits == 1);
    CHECK(count == 0 || count == 1);

    if (count == 0) {
        CHECK(!memcmp(&units[0], &untouched, sizeof untouched));
        CHECK(!memcmp(&units[1], &untouched, sizeof untouched));
    }
    else {
        CHECK(!strcmp(units[0].name, "good"));
        CHECK(!strcmp(units[0].exec, "/bin/false"));
        CHECK(!memcmp(&units[1], &untouched, sizeof untouched));
    }

    reset_fault();
    remove_file("good.yaml");
    remove_file("bad.yaml");
}

static void test_final_line_without_newline(void) {
    struct unit units[1];

    int count = 0;

    CHECK(write_file("line.yaml", "exec: /bin/true\n") == 0);
    CHECK(load(units, 1, &count) == 0);
    CHECK(count == 1 && !strcmp(units[0].exec, "/bin/true"));

    CHECK(write_file("line.yaml", "exec: /bin/true") == 0);

    count = 0;

    CHECK(load(units, 1, &count) == 0);
    CHECK(count == 1 && !strcmp(units[0].exec, "/bin/true"));

    remove_file("line.yaml");
}

static int load_captured(struct unit* units, int capacity, int* count, char* log,
                         size_t log_size) {
    char path[240];

    snprintf(path, sizeof path, "%s/stderr.log", root);

    fflush(stderr);

    FILE* capture = fopen(path, "w");
    if (!capture)
        return -1;

    const int saved = dup(fileno(stderr));

    if (saved < 0 || dup2(fileno(capture), fileno(stderr)) < 0) {
        if (saved >= 0)
            close(saved);

        fclose(capture);

        return -1;
    }

    const int result = load(units, capacity, count);

    fflush(stderr);
    dup2(saved, fileno(stderr));
    close(saved);
    fclose(capture);

    FILE* file = fopen(path, "r");

    log[0] = '\0';

    if (file) {
        size_t got = fread(log, 1, log_size - 1, file);

        log[got] = '\0';

        fclose(file);
    }

    return result;
}

static void check_line_length(size_t content, int newline, int accepted) {
    const char header[] = "exec: /bin/true\n";
    const char prefix[] = "description: ";
    char       text[600];

    size_t used = sizeof header - 1;

    memcpy(text, header, used);
    memcpy(text + used, prefix, sizeof prefix - 1);
    memset(text + used + sizeof prefix - 1, 'a', content - (sizeof prefix - 1));

    used += content;

    if (newline)
        text[used++] = '\n';

    CHECK(write_data("line.yaml", text, used) == 0);

    struct unit units[1];

    char log[512];

    int count = 0;

    const int result = load_captured(units, 1, &count, log, sizeof log);

    CHECK((result == 0) == accepted);
    CHECK(count == (accepted ? 1 : 0));

    if (accepted)
        CHECK(count == 1 && !strcmp(units[0].exec, "/bin/true"));
    else
        CHECK(strstr(log, "line too long") != NULL);

    remove_file("line.yaml");
}

static void test_line_length_boundary(void) {
    check_line_length(300, 1, 1);
    check_line_length(510, 0, 1);
    check_line_length(510, 1, 1);
    check_line_length(511, 0, 1);
    check_line_length(511, 1, 1);
    check_line_length(512, 0, 0);
    check_line_length(512, 1, 0);
}

static void test_empty_file_rejected(void) {
    struct unit units[1];

    int count = 1;

    CHECK(write_file("empty.yaml", "") == 0);
    CHECK(load(units, 1, &count) < 0);
    CHECK(count == 0);

    remove_file("empty.yaml");
}

static void test_nul_byte_rejected(void) {
    static const char text[] = "exec: /bin/true\0\n";

    struct unit units[1];

    int count = 0;

    CHECK(write_data("nul.yaml", text, sizeof text - 1) == 0);
    CHECK(load(units, 1, &count) < 0);
    CHECK(count == 0);

    remove_file("nul.yaml");
}

static void test_missing_directory(void) {
    struct unit units[1];

    int count = 1;

    CHECK(units_load("/tmp/astia-units-test-missing", units, 1, &count) == 0);
    CHECK(count == 0);
}

static void test_disabled_units(void) {
    char disabled[240];

    snprintf(disabled, sizeof disabled, "%s/disabled", root);

    CHECK(mkdir(disabled, 0700) == 0);

    CHECK(write_file("enabled.yaml", "exec: /bin/true\n") == 0);
    CHECK(write_file("disabled/off.yaml", "exec: /bin/false\n") == 0);

    struct unit units[4];

    int count = 0;

    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 2);
    CHECK(count == 2 && !strcmp(units[0].name, "enabled"));
    CHECK(count == 2 && units[0].disabled == 0);
    CHECK(count == 2 && !strcmp(units[1].name, "off"));
    CHECK(count == 2 && units[1].disabled == 1);
    CHECK(count == 2 && !strcmp(units[1].exec, "/bin/false"));

    remove_file("enabled.yaml");
    remove_file("disabled/off.yaml");

    CHECK(write_file("same.yaml", "exec: /bin/true\n") == 0);
    CHECK(write_file("disabled/same.yaml", "exec: /bin/false\n") == 0);

    count = 0;

    CHECK(load(units, 4, &count) < 0);

    remove_file("same.yaml");
    remove_file("disabled/same.yaml");

    CHECK(write_file("disabled/bad.yaml", "exec: relative\n") == 0);

    count = 0;

    CHECK(load(units, 4, &count) < 0);

    remove_file("disabled/bad.yaml");
    CHECK(rmdir(disabled) == 0);
}

static void test_ordering_keys(void) {
    struct unit units[4];

    int count = 0;

    CHECK(write_file("devd.yaml", "exec: /bin/true\n"
                                  "ready-file: /run/devd.ready\n"
                                  "provides:\n"
                                  "  - devices\n") == 0);
    CHECK(write_file("dhcpcd.yaml", "exec: /bin/true\n"
                                    "after:\n"
                                    "  - devices\n"
                                    "  - devd\n") == 0);

    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 2);

    /* Sorted by name: devd first, dhcpcd second. */
    CHECK(count == 2 && !strcmp(units[0].name, "devd"));
    CHECK(count == 2 && units[0].provides_count == 1);
    CHECK(count == 2 && !strcmp(units[0].provides_storage[0], "devices"));
    CHECK(count == 2 && !strcmp(units[0].ready_file, "/run/devd.ready"));
    CHECK(count == 2 && !strcmp(units[1].name, "dhcpcd"));
    CHECK(count == 2 && units[1].after_count == 2);
    CHECK(count == 2 && !strcmp(units[1].after_storage[0], "devices"));
    CHECK(count == 2 && !strcmp(units[1].after_storage[1], "devd"));

    remove_file("devd.yaml");
    remove_file("dhcpcd.yaml");

    /* An after name nothing satisfies is a typo, not a silent no-op. */
    CHECK(write_file("a.yaml", "exec: /bin/true\nafter:\n  - nowhere\n") == 0);

    count = 0;

    CHECK(load(units, 4, &count) < 0);

    remove_file("a.yaml");

    /* Mutual ordering can never start either unit. */
    CHECK(write_file("a.yaml", "exec: /bin/true\nafter:\n  - b\n") == 0);
    CHECK(write_file("b.yaml", "exec: /bin/true\nafter:\n  - a\n") == 0);

    count = 0;

    CHECK(load(units, 4, &count) < 0);

    remove_file("a.yaml");
    remove_file("b.yaml");

    /* A unit that provides its own prerequisite is a cycle too. */
    CHECK(write_file("a.yaml", "exec: /bin/true\nprovides:\n  - group\n"
                               "after:\n  - group\n") == 0);

    count = 0;

    CHECK(load(units, 4, &count) < 0);

    remove_file("a.yaml");

    /* A shared alias is ordered against every provider. */
    CHECK(write_file("a.yaml", "exec: /bin/true\nprovides:\n  - group\n") == 0);
    CHECK(write_file("b.yaml", "exec: /bin/true\nprovides:\n  - group\n") == 0);
    CHECK(write_file("c.yaml", "exec: /bin/true\nafter:\n  - group\n") == 0);

    count = 0;

    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 3);

    remove_file("a.yaml");
    remove_file("b.yaml");
    remove_file("c.yaml");
}

static void test_rebind_leaves_no_stale_slots(void) {
    struct unit unit;

    memset(&unit, 0, sizeof unit);

    snprintf(unit.exec, sizeof unit.exec, "/bin/true");

    unit.argc = 3;

    snprintf(unit.arg_storage[0], sizeof unit.arg_storage[0], "a");
    snprintf(unit.arg_storage[1], sizeof unit.arg_storage[1], "b");
    snprintf(unit.arg_storage[2], sizeof unit.arg_storage[2], "c");

    unit_rebind(&unit);

    CHECK(strcmp(unit.argv[1], "a") == 0);
    CHECK(strcmp(unit.argv[2], "b") == 0);
    CHECK(strcmp(unit.argv[3], "c") == 0);
    CHECK(unit.argv[4] == NULL);

    // A reload with fewer arguments must not expose the previous slots: the
    // ppc64 sshd saw a stale lone 0x60 entry as an extra argument.
    unit.argc = 1;

    unit_rebind(&unit);

    CHECK(strcmp(unit.argv[1], "a") == 0);
    CHECK(unit.argv[2] == NULL);
    CHECK(unit.arg_storage[1][0] == '\0');
    CHECK(unit.arg_storage[2][0] == '\0');
}

static void test_flow_lists(void) {
    struct unit units[4];

    int count = 0;

    CHECK(write_file("block.yaml", "exec: /bin/true\n"
                                   "args:\n"
                                   "  - one\n"
                                   "  - two words\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 2);
    CHECK(strcmp(units[0].arg_storage[0], "one") == 0);
    CHECK(strcmp(units[0].arg_storage[1], "two words") == 0);
    remove_file("block.yaml");

    count = 0;

    CHECK(write_file("flow.yaml", "exec: /bin/true\n"
                                  "args: [ one, \"two words\", three ]\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 3);
    CHECK(strcmp(units[0].arg_storage[0], "one") == 0);
    CHECK(strcmp(units[0].arg_storage[1], "two words") == 0);
    CHECK(strcmp(units[0].arg_storage[2], "three") == 0);
    remove_file("flow.yaml");

    count = 0;

    CHECK(write_file("quoted-block.yaml", "exec: /bin/true\nargs:\n  - \"'x'\"\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 1);
    CHECK(strcmp(units[0].arg_storage[0], "'x'") == 0);
    remove_file("quoted-block.yaml");

    count = 0;

    CHECK(write_file("quoted-flow.yaml", "exec: /bin/true\nargs: [ \"'x'\" ]\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 1);
    CHECK(strcmp(units[0].arg_storage[0], "'x'") == 0);
    remove_file("quoted-flow.yaml");

    count = 0;

    CHECK(write_file("seed.yaml", "exec: /bin/sh\nargs: [ /bin/seed-root ]\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 1);
    CHECK(strcmp(units[0].arg_storage[0], "/bin/seed-root") == 0);
    remove_file("seed.yaml");

    // A backtick is an ordinary byte: the parser must never interpret it
    // (a stray '`' argv entry seen on ppc64 came from the unit content, not
    // from here).
    count = 0;

    CHECK(write_file("backtick-block.yaml", "exec: /bin/true\nargs:\n  - `-D`\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 1);
    CHECK(strcmp(units[0].arg_storage[0], "`-D`") == 0);
    remove_file("backtick-block.yaml");

    count = 0;

    CHECK(write_file("backtick-flow.yaml", "exec: /bin/true\nargs: [ `-D`, -e, ` ]\n") ==
          0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 1);
    CHECK(units[0].argc == 3);
    CHECK(strcmp(units[0].arg_storage[0], "`-D`") == 0);
    CHECK(strcmp(units[0].arg_storage[1], "-e") == 0);
    CHECK(strcmp(units[0].arg_storage[2], "`") == 0);
    remove_file("backtick-flow.yaml");

    count = 0;

    CHECK(write_file("group.yaml", "exec: /bin/true\nprovides: [ group ]\n") == 0);
    CHECK(write_file("dependent.yaml", "exec: /bin/true\nafter: [ group ]\n") == 0);
    CHECK(load(units, 4, &count) == 0);
    CHECK(count == 2);

    int group     = -1;
    int dependent = -1;

    for (int index = 0; index < count; ++index) {
        if (strcmp(units[index].name, "group") == 0)
            group = index;

        if (strcmp(units[index].name, "dependent") == 0)
            dependent = index;
    }

    CHECK(group >= 0 && units[group].provides_count == 1);
    CHECK(group >= 0 && strcmp(units[group].provides_storage[0], "group") == 0);
    CHECK(dependent >= 0 && units[dependent].after_count == 1);
    CHECK(dependent >= 0 && strcmp(units[dependent].after_storage[0], "group") == 0);
    remove_file("group.yaml");
    remove_file("dependent.yaml");
}

int main(void) {
    make_root();
    test_parse();

    char command[200];

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_scalar_quoting();

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_default_restarts();

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_duplicate_restart_keys();

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_reload_clears_stale_flags();

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_rejected("exec: /bin/true\nmemory-limit: 1G\n");
    test_rejected("restart: always\n");
    test_rejected("exec: bin/true\n");
    test_rejected("exec: /bin/true\nexec: /bin/false\n");
    test_rejected("exec: /bin/true\nrestart: sometimes\n");
    test_rejected("exec: /bin/true\nrestart-limit: 99\n");
    test_rejected("exec: /bin/true\ntty: ttv0\n");
    test_rejected("exec: /bin/true\ntty: /tmp/console\n");
    test_rejected("exec: /bin/true\nargs:\n\t- value\n");
    test_rejected("exec: /bin/true\nready-file: run/devd.ready\n");
    test_rejected("exec: /bin/true\nafter: devd\n");
    test_rejected("exec: /bin/true\nafter:\n  - bad name\n");
    test_rejected("exec: /bin/true\nprovides:\n  - bad/name\n");
    test_rejected("exec: /bin/true\n  stray\n");

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_name_charset();
    test_name_length();
    test_name_validation_on_load();

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_read_error_rejected();
    test_final_line_without_newline();
    test_line_length_boundary();
    test_empty_file_rejected();
    test_nul_byte_rejected();

    snprintf(command, sizeof command, "rm -rf %s/*", root);
    (void) system(command);

    test_ordering_keys();
    test_disabled_units();
    test_flow_lists();
    test_rebind_leaves_no_stale_slots();
    test_missing_directory();
    remove_root();

    if (failures) {
        fprintf(stderr, "units_test: %d failure(s)\n", failures);

        return 1;
    }

    printf("units_test: passed\n");

    return 0;
}
