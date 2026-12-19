#include "units.h"

#include "reply.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { UNIT_LINE_MAX = 511 };

enum line_status { LINE_OK, LINE_EOF, LINE_ERROR, LINE_TOO_LONG, LINE_NUL };

enum unit_key {
    KEY_NONE,
    KEY_DESCRIPTION,
    KEY_EXEC,
    KEY_ARGS,
    KEY_RESTART,
    KEY_RESTART_LIMIT,
    KEY_ENVIRONMENT,
    KEY_WORKING_DIRECTORY,
    KEY_TTY,
    KEY_AFTER,
    KEY_PROVIDES,
    KEY_READY_FILE
};

struct parser {
    struct unit* unit;
    const char*  name;
    int          line_number;
    int          mode;
    int          exec_set;
    int          limit_set;
    int          working_directory_set;
};

/* Last matching key wins: every assignment rewrites both derived bits so the
 * effective policy never mixes values from earlier occurrences. */
struct restart_policy {
    const char* name;
    int         restart;
    int         failure_only;
};

static const struct restart_policy restart_policies[] = {
    {"no", 0, 0},
    {"always", 1, 0},
    {"on-failure", 1, 1},
};

static char* trim(char* text) {
    while (*text == ' ' || *text == '\t') {
        ++text;
    }

    char* end = text + strlen(text);

    while (end > text && (end[-1] == ' ' || end[-1] == '\t')) {
        --end;
    }

    *end = '\0';

    return text;
}

static int is_blank(char character) {
    return character == ' ' || character == '\t';
}

/* The value of a line follows its key separator, or the dash of a block list
 * item.  A quote only opens a quoted scalar when it is the first non-blank
 * character of that value; an apostrophe in a plain scalar is literal. */
static char* value_start(char* line) {
    char* cursor = line;

    while (is_blank(*cursor)) {
        ++cursor;
    }

    if (*cursor == '-' && (!cursor[1] || is_blank(cursor[1])))
        return cursor + 1;

    char* colon = strchr(cursor, ':');

    return colon ? colon + 1 : NULL;
}

/* Points just past the closing quote of the scalar opened at `open`, or NULL
 * when the scalar does not close on this line.  `\` escapes the next byte in
 * a double-quoted scalar and `''` is a literal apostrophe in a single-quoted
 * one. */
static char* quoted_end(char* open) {
    const char quote = *open;

    for (char* cursor = open + 1; *cursor; ++cursor) {
        if (quote == '"' && *cursor == '\\' && cursor[1]) {
            ++cursor;

            continue;
        }

        if (*cursor != quote)
            continue;

        if (quote == '\'' && cursor[1] == '\'') {
            ++cursor;

            continue;
        }

        return cursor + 1;
    }

    return NULL;
}

/* A '#' starts a comment at the beginning of a line or after a blank, except
 * inside a quoted scalar, where it is literal. */
static void strip_comment(char* line) {
    char* first = line;

    while (is_blank(*first)) {
        ++first;
    }

    if (*first == '#') {
        *first = '\0';

        return;
    }

    char* cursor = line;
    char* value  = value_start(line);

    if (value) {
        cursor = value;

        while (is_blank(*cursor)) {
            ++cursor;
        }

        if (*cursor == '"' || *cursor == '\'') {
            char* end = quoted_end(cursor);
            if (end)
                cursor = end;
        }
    }

    for (; *cursor; ++cursor) {
        if (*cursor == '#' && (cursor == line || is_blank(cursor[-1]))) {
            *cursor = '\0';

            return;
        }
    }
}

/* Strips matching outer quotes and resolves their YAML escapes in place:
 * `''` in single quotes, and `\\`, `\"`, `\n`, `\t` and `\r` in double
 * quotes.  Text without a closing quote is a plain scalar and is untouched. */
static char* unquote(char* text) {
    const char quote = *text;

    if (quote != '"' && quote != '\'')
        return text;

    char* end = quoted_end(text);

    if (!end || *end != '\0')
        return text;

    char* out = text + 1;

    for (char* in = text + 1; in < end - 1; ++in) {
        if (quote == '"' && *in == '\\' && in + 1 < end - 1) {
            switch (*++in) {
            case 'n':
                *out++ = '\n';

                break;
            case 't':
                *out++ = '\t';

                break;
            case 'r':
                *out++ = '\r';

                break;
            case '"':
                *out++ = '"';

                break;
            case '\\':
                *out++ = '\\';

                break;
            default:
                *out++ = '\\';
                *out++ = *in;

                break;
            }

            continue;
        }

        if (quote == '\'' && *in == '\'' && in + 1 < end - 1 && in[1] == '\'') {
            *out++ = '\'';

            ++in;

            continue;
        }

        *out++ = *in;
    }

    *out = '\0';

    return text + 1;
}

static int scalar(char* text, char* out, size_t capacity) {
    text = unquote(trim(text));

    if (!*text || strlen(text) >= capacity)
        return -1;

    strcpy(out, text);

    return 0;
}

static int parse_restart(const char* value, struct unit* unit) {
    for (size_t i = 0; i < sizeof restart_policies / sizeof restart_policies[0]; ++i) {
        if (strcmp(value, restart_policies[i].name))
            continue;

        unit->restart      = restart_policies[i].restart;
        unit->failure_only = restart_policies[i].failure_only;

        return 0;
    }

    return -1;
}

static int parse_restart_limit(const char* value, struct unit* unit) {
    char* end = NULL;

    long limit = strtol(value, &end, 10);

    if (*value == '\0' || *end != '\0' || limit < 0 || limit > 16)
        return -1;

    unit->max_restarts = (int) limit;

    return 0;
}

static enum unit_key key_for(const char* key) {
    if (!strcmp(key, "description"))
        return KEY_DESCRIPTION;

    if (!strcmp(key, "exec"))
        return KEY_EXEC;

    if (!strcmp(key, "args"))
        return KEY_ARGS;

    if (!strcmp(key, "restart"))
        return KEY_RESTART;

    if (!strcmp(key, "restart-limit"))
        return KEY_RESTART_LIMIT;

    if (!strcmp(key, "environment"))
        return KEY_ENVIRONMENT;

    if (!strcmp(key, "working-directory"))
        return KEY_WORKING_DIRECTORY;

    if (!strcmp(key, "tty"))
        return KEY_TTY;

    if (!strcmp(key, "after"))
        return KEY_AFTER;

    if (!strcmp(key, "provides"))
        return KEY_PROVIDES;

    if (!strcmp(key, "ready-file"))
        return KEY_READY_FILE;

    return KEY_NONE;
}

static int fail(struct parser* parser, const char* message) {
    fprintf(stderr, "daemond: unit %s:%d: %s\n", parser->name, parser->line_number,
            message);

    return -1;
}

static int fail_errno(struct parser* parser, const char* message, int error) {
    fprintf(stderr, "daemond: unit %s:%d: %s: errno=%d\n", parser->name,
            parser->line_number, message, error);

    return -1;
}

typedef int (*flow_item_fn)(struct parser*, char*);

static int add_arg(struct parser* parser, char* item) {
    item = trim(item);

    if (!*item)
        return fail(parser, "empty args item");

    if (parser->unit->argc == UNIT_ARG_MAX)
        return fail(parser, "too many args");

    if (scalar(item, parser->unit->arg_storage[parser->unit->argc],
               sizeof parser->unit->arg_storage[parser->unit->argc]) < 0)
        return fail(parser, "malformed args item");

    ++parser->unit->argc;

    return 0;
}

static int add_name(struct parser* parser, char* item, char storage[][UNIT_NAME_MAX],
                    int* count, int maximum, const char* what) {
    item = trim(item);

    if (!unit_name_valid(item, strlen(item)))
        return fail(parser, "malformed unit name");

    if (*count == maximum) {
        char message[64];

        snprintf(message, sizeof message, "too many %s entries", what);

        return fail(parser, message);
    }

    strcpy(storage[*count], item);
    ++*count;

    return 0;
}

static int add_after(struct parser* parser, char* item) {
    return add_name(parser, item, parser->unit->after_storage, &parser->unit->after_count,
                    UNIT_AFTER_MAX, "after");
}

static int add_provides(struct parser* parser, char* item) {
    return add_name(parser, item, parser->unit->provides_storage,
                    &parser->unit->provides_count, UNIT_PROVIDES_MAX, "provides");
}

/* Splits a YAML flow sequence (`[ one, "two words", three ]`) and feeds each
 * item to `item`.  Quotes protect commas and the closing bracket. */
static int parse_flow_sequence(struct parser* parser, char* text, flow_item_fn item) {
    char* cursor = trim(text);

    if (*cursor != '[')
        return fail(parser, "expected a flow sequence");

    ++cursor;

    for (;;) {
        cursor = trim(cursor);

        if (*cursor == ']') {
            ++cursor;

            break;
        }

        char* start = cursor;

        char quote = '\0';

        while (*cursor) {
            if (quote != '\0') {
                if (quote == '"' && *cursor == '\\' && cursor[1]) {
                    cursor += 2;

                    continue;
                }

                if (*cursor == quote)
                    quote = '\0';
            }
            else if (*cursor == '"' || *cursor == '\'') {
                quote = *cursor;
            }
            else if (*cursor == ',' || *cursor == ']') {
                break;
            }

            ++cursor;
        }

        if (*cursor == '\0')
            return fail(parser, "unterminated flow sequence");

        const char terminator = *cursor;

        *cursor = '\0';

        char* value = trim(start);

        if (!*value)
            return fail(parser, "empty flow sequence item");

        if (item(parser, value) < 0)
            return -1;

        if (terminator == ']')
            break;

        ++cursor;
    }

    cursor = trim(cursor);

    if (*cursor)
        return fail(parser, "trailing characters after flow sequence");

    return 0;
}

/* Reads one line without its terminator.  A final line that ends at EOF is a
 * complete line; a read error, an overlong line and an embedded NUL are
 * distinguishable failures so the caller never parses a truncated unit. */
static enum line_status read_line(FILE* file, char* line, size_t capacity,
                                  size_t* length) {
    size_t used = 0;

    for (;;) {
        int character = fgetc(file);
        if (character == EOF) {
            if (ferror(file))
                return LINE_ERROR;

            if (used == 0)
                return LINE_EOF;

            break;
        }

        if (character == '\0')
            return LINE_NUL;

        if (character == '\n')
            break;

        if (used == capacity - 1)
            return LINE_TOO_LONG;

        line[used++] = (char) character;
    }

    line[used] = '\0';
    *length    = used;

    return LINE_OK;
}

static int parse_top_level(struct parser* parser, char* text) {
    char* colon = strchr(text, ':');
    if (!colon)
        return fail(parser, "expected 'key: value'");

    *colon = '\0';

    char* key   = trim(text);
    char* value = trim(colon + 1);

    switch (key_for(key)) {
    case KEY_DESCRIPTION:
        parser->mode = UNIT_MODE_PROSE;

        return 0;
    case KEY_EXEC:
        if (parser->exec_set)
            return fail(parser, "duplicate 'exec'");

        if (scalar(value, parser->unit->exec, sizeof parser->unit->exec) < 0)
            return fail(parser, "malformed 'exec'");

        parser->exec_set = 1;
        parser->mode     = UNIT_MODE_PROSE;

        return 0;
    case KEY_ARGS:
        if (!*value) {
            parser->mode = UNIT_MODE_ARGS;

            return 0;
        }

        if (*value == '[')
            return parse_flow_sequence(parser, value, add_arg);

        return fail(parser, "'args' must be a block list or flow sequence");
    case KEY_RESTART:
        if (parse_restart(value, parser->unit) < 0)
            return fail(parser, "restart must be no, always or on-failure");

        parser->mode = UNIT_MODE_PROSE;

        return 0;
    case KEY_RESTART_LIMIT:
        if (parse_restart_limit(value, parser->unit) < 0)
            return fail(parser, "restart-limit must be 0..16");

        parser->limit_set = 1;
        parser->mode      = UNIT_MODE_PROSE;

        return 0;
    case KEY_ENVIRONMENT:
        if (*value)
            return fail(parser, "'environment' must be a block map");

        parser->mode = UNIT_MODE_ENVIRONMENT;

        return 0;
    case KEY_WORKING_DIRECTORY:
        if (scalar(value, parser->unit->working_directory,
                   sizeof parser->unit->working_directory) < 0)
            return fail(parser, "malformed 'working-directory'");

        parser->working_directory_set = 1;
        parser->mode                  = UNIT_MODE_PROSE;

        return 0;
    case KEY_TTY:
        if (scalar(value, parser->unit->tty, sizeof parser->unit->tty) < 0)
            return fail(parser, "malformed 'tty'");

        parser->mode = UNIT_MODE_PROSE;

        return 0;
    case KEY_AFTER:
        if (!*value) {
            parser->mode = UNIT_MODE_AFTER;

            return 0;
        }

        if (*value == '[')
            return parse_flow_sequence(parser, value, add_after);

        return fail(parser, "'after' must be a block list or flow sequence");
    case KEY_PROVIDES:
        if (!*value) {
            parser->mode = UNIT_MODE_PROVIDES;

            return 0;
        }

        if (*value == '[')
            return parse_flow_sequence(parser, value, add_provides);

        return fail(parser, "'provides' must be a block list or flow sequence");
    case KEY_READY_FILE:
        if (scalar(value, parser->unit->ready_file, sizeof parser->unit->ready_file) < 0)
            return fail(parser, "malformed 'ready-file'");

        parser->mode = UNIT_MODE_PROSE;

        return 0;
    case KEY_NONE:
    default:
        return fail(parser, "unknown key");
    }
}

static int parse_args_item(struct parser* parser, char* item) {
    if (*item != '-')
        return fail(parser, "expected a list item");

    return add_arg(parser, item + 1);
}

/* One `- name` entry of an after or provides list.  Both are matched against
 * unit names, so they use the same character set those are limited to. */
static int parse_name_item(struct parser* parser, char* item,
                           char storage[][UNIT_NAME_MAX], int* count, int maximum,
                           const char* what) {
    if (*item != '-')
        return fail(parser, "expected a list item");

    return add_name(parser, item + 1, storage, count, maximum, what);
}

static int parse_environment(struct parser* parser, char* text) {
    char* colon = strchr(text, ':');
    if (!colon)
        return fail(parser, "expected 'NAME: value'");

    *colon = '\0';

    char* name  = trim(text);
    char* value = unquote(trim(colon + 1));

    if (!*name || strchr(name, '=') || strchr(name, ' '))
        return fail(parser, "malformed environment name");

    if (parser->unit->envc == UNIT_ENV_MAX)
        return fail(parser, "too many environment entries");

    if (snprintf(parser->unit->env_storage[parser->unit->envc],
                 sizeof parser->unit->env_storage[parser->unit->envc], "%s=%s", name,
                 value) >= (int) sizeof parser->unit->env_storage[parser->unit->envc])
        return fail(parser, "environment entry too long");

    ++parser->unit->envc;

    return 0;
}

void unit_rebind(struct unit* unit) {
    /* Start from a fully cleared vector: a stale slot from an earlier load or
       a copied unit must never be reachable as an argument (the ppc64 sshd
       saw a lone 0x60 backtick as an extra argv entry). */
    memset(unit->argv, 0, sizeof unit->argv);
    memset(unit->envp, 0, sizeof unit->envp);

    for (int i = unit->argc; i < UNIT_ARG_MAX; ++i) {
        unit->arg_storage[i][0] = '\0';
    }

    unit->argv[0] = unit->exec;

    for (int i = 0; i < unit->argc; ++i) {
        unit->argv[i + 1] = unit->arg_storage[i];
    }

    unit->argv[unit->argc + 1] = NULL;

    for (int i = 0; i < unit->envc; ++i) {
        unit->envp[i] = unit->env_storage[i];
    }

    unit->envp[unit->envc] = NULL;
}

static int parse_unit(const char* path, const char* name, struct unit* unit) {
    FILE* file = fopen(path, "r");
    if (!file) {
        fprintf(stderr, "daemond: unit %s: open failed: errno=%d\n", name, errno);

        return -1;
    }

    memset(unit, 0, sizeof *unit);

    if (strlen(name) >= sizeof unit->name) {
        fclose(file);

        fprintf(stderr, "daemond: unit %s: name too long\n", name);

        return -1;
    }

    strcpy(unit->name, name);

    struct parser parser = {
        .unit = unit, .name = name, .line_number = 0, .mode = UNIT_MODE_PROSE};

    char line[UNIT_LINE_MAX + 1];

    for (;;) {
        size_t length = 0;

        enum line_status status = read_line(file, line, sizeof line, &length);

        if (status == LINE_EOF)
            break;

        ++parser.line_number;

        if (status == LINE_ERROR) {
            int error = errno;

            fclose(file);

            return fail_errno(&parser, "read failed", error);
        }

        if (status == LINE_TOO_LONG) {
            fclose(file);

            return fail(&parser, "line too long");
        }

        if (status == LINE_NUL) {
            fclose(file);

            return fail(&parser, "NUL byte in unit file");
        }

        if (length && line[length - 1] == '\r')
            line[--length] = '\0';

        strip_comment(line);

        int indent = 0;

        char* cursor = line;

        while (*cursor == ' ' || *cursor == '\t') {
            if (*cursor == '\t') {
                fclose(file);

                return fail(&parser, "tabs are not supported");
            }

            ++cursor;
            ++indent;
        }

        char* text = trim(cursor);

        if (!*text)
            continue;

        int result = 0;

        if (indent == 0)
            result = parse_top_level(&parser, text);
        else if (parser.mode == UNIT_MODE_ARGS)
            result = parse_args_item(&parser, text);
        else if (parser.mode == UNIT_MODE_ENVIRONMENT)
            result = parse_environment(&parser, text);
        else if (parser.mode == UNIT_MODE_AFTER)
            result = parse_name_item(&parser, text, parser.unit->after_storage,
                                     &parser.unit->after_count, UNIT_AFTER_MAX, "after");
        else if (parser.mode == UNIT_MODE_PROVIDES)
            result = parse_name_item(&parser, text, parser.unit->provides_storage,
                                     &parser.unit->provides_count, UNIT_PROVIDES_MAX,
                                     "provides");
        else
            result = fail(&parser, "unexpected indented value");

        if (result < 0) {
            fclose(file);

            return -1;
        }
    }

    if (fclose(file) != 0) {
        int error = errno;

        fprintf(stderr, "daemond: unit %s: close failed: errno=%d\n", name, error);

        return -1;
    }

    if (!parser.exec_set) {
        fprintf(stderr, "daemond: unit %s: missing 'exec'\n", name);

        return -1;
    }

    if (unit->exec[0] != '/') {
        fprintf(stderr, "daemond: unit %s: 'exec' must be absolute\n", name);

        return -1;
    }

    if (unit->working_directory[0] && unit->working_directory[0] != '/') {
        fprintf(stderr, "daemond: unit %s: 'working-directory' must be absolute\n", name);

        return -1;
    }

    if (unit->ready_file[0] && unit->ready_file[0] != '/') {
        fprintf(stderr, "daemond: unit %s: 'ready-file' must be absolute\n", name);

        return -1;
    }

    if (unit->tty[0] && strncmp(unit->tty, "/dev/", 5) != 0) {
        fprintf(stderr, "daemond: unit %s: 'tty' must name a /dev node\n", name);

        return -1;
    }

    unit_rebind(unit);

    if (unit->restart && !parser.limit_set)
        unit->max_restarts = UNIT_DEFAULT_RESTARTS;

    return 0;
}

static int compare_units(const void* left, const void* right) {
    const struct unit* a = left;
    const struct unit* b = right;

    return strcmp(a->name, b->name);
}

static int name_byte(unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
}

int unit_name_valid(const char* name, size_t length) {
    if (length == 0 || length >= UNIT_NAME_MAX)
        return 0;

    if ((length == 1 && name[0] == '.') ||
        (length == 2 && name[0] == '.' && name[1] == '.'))
        return 0;

    for (size_t index = 0; index < length; ++index) {
        if (!name_byte((unsigned char) name[index]))
            return 0;
    }

    return 1;
}

static void report_unit_name(const char* filename) {
    char shown[UNIT_NAME_MAX * 4 + 1];

    reply_escape(shown, sizeof shown, filename);

    fprintf(stderr, "daemond: unit name rejected: %s\n", shown);
}

/* Append every *.yaml unit in `directory` to `units`.  The enabled directory
 * reports its absence because that is the primary configuration location; a
 * missing disabled directory is normal and silent. */
static int units_scan(const char* directory, int disabled, int report_missing,
                      struct unit* units, int capacity, int* count) {
    DIR* handle = opendir(directory);
    if (!handle) {
        if (errno == ENOENT) {
            if (report_missing)
                fprintf(stderr,
                        "daemond: no unit directory %s; starting with no services\n",
                        directory);

            return 0;
        }

        fprintf(stderr, "daemond: open unit directory %s failed: errno=%d\n", directory,
                errno);

        return -1;
    }

    struct dirent* entry = NULL;

    for (;;) {
        errno = 0;
        entry = readdir(handle);

        if (!entry) {
            if (errno != 0) {
                int error = errno;

                closedir(handle);

                fprintf(stderr, "daemond: read unit directory %s failed: errno=%d\n",
                        directory, error);

                return -1;
            }

            break;
        }

        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;

        const size_t length = strlen(entry->d_name);

        if (length <= 5 || strcmp(entry->d_name + length - 5, ".yaml"))
            continue;

        if (*count == capacity) {
            closedir(handle);

            fprintf(stderr, "daemond: too many units in %s\n", directory);

            return -1;
        }

        char path[UNIT_PATH_MAX];
        char name[UNIT_NAME_MAX];

        if (snprintf(path, sizeof path, "%s/%s", directory, entry->d_name) >=
            (int) sizeof path) {
            closedir(handle);

            fprintf(stderr, "daemond: unit path too long: %s\n", entry->d_name);

            return -1;
        }

        const size_t name_length = length - 5;

        if (name_length >= sizeof name) {
            closedir(handle);

            report_unit_name(entry->d_name);

            return -1;
        }

        memcpy(name, entry->d_name, name_length);

        name[name_length] = '\0';

        if (!unit_name_valid(name, name_length)) {
            closedir(handle);

            report_unit_name(entry->d_name);

            return -1;
        }

        struct unit candidate;

        if (parse_unit(path, name, &candidate) < 0) {
            closedir(handle);

            return -1;
        }

        candidate.disabled = disabled;

        units[*count] = candidate;

        ++*count;
    }

    if (closedir(handle) != 0) {
        int error = errno;

        fprintf(stderr, "daemond: close unit directory %s failed: errno=%d\n", directory,
                error);

        return -1;
    }

    return 0;
}

/* A unit satisfies an `after` name when it is that unit or provides it. */
static int unit_satisfies(const struct unit* unit, const char* name) {
    if (!strcmp(unit->name, name))
        return 1;

    for (int i = 0; i < unit->provides_count; ++i) {
        if (!strcmp(unit->provides_storage[i], name))
            return 1;
    }

    return 0;
}

/* Depth-first walk of the ordering graph.  A node seen again while it is still
 * on the stack closes a cycle; `after` cycles would leave the supervisor
 * unable to ever start the units involved, so they reject the configuration. */
static int units_visit_order(int index, const struct unit* units, int count,
                             unsigned char* state) {
    if (state[index] == 1) {
        fprintf(stderr, "daemond: unit %s: 'after' ordering cycle\n", units[index].name);

        return -1;
    }

    if (state[index] == 2)
        return 0;

    state[index] = 1;

    for (int entry = 0; entry < units[index].after_count; ++entry) {
        for (int other = 0; other < count; ++other) {
            if (!unit_satisfies(&units[other], units[index].after_storage[entry]))
                continue;

            if (units_visit_order(other, units, count, state) < 0)
                return -1;
        }
    }

    state[index] = 2;

    return 0;
}

/* Every `after` name must be satisfied by some unit and the graph must be
 * acyclic; a name nothing answers is a typo that would otherwise silently
 * order against nothing. */
static int units_validate_order(const struct unit* units, int count) {
    for (int i = 0; i < count; ++i) {
        for (int entry = 0; entry < units[i].after_count; ++entry) {
            int found = 0;

            for (int other = 0; other < count && !found; ++other) {
                if (unit_satisfies(&units[other], units[i].after_storage[entry]))
                    found = 1;
            }

            if (!found) {
                fprintf(stderr, "daemond: unit %s: 'after' names unknown unit %s\n",
                        units[i].name, units[i].after_storage[entry]);

                return -1;
            }
        }
    }

    if (count == 0)
        return 0;

    unsigned char* state = calloc((size_t) count, 1);
    if (state == NULL) {
        fprintf(stderr, "daemond: cannot allocate the ordering state\n");

        return -1;
    }

    int result = 0;

    for (int i = 0; i < count && result == 0; ++i) {
        result = units_visit_order(i, units, count, state);
    }

    free(state);

    return result;
}

int units_load(const char* directory, struct unit* units, int capacity, int* count) {
    *count = 0;

    if (units_scan(directory, 0, 1, units, capacity, count) < 0)
        return -1;

    char disabled_directory[UNIT_PATH_MAX];

    if (snprintf(disabled_directory, sizeof disabled_directory, "%s/disabled",
                 directory) >= (int) sizeof disabled_directory) {
        fprintf(stderr, "daemond: disabled unit directory path too long: %s\n",
                directory);

        return -1;
    }

    if (units_scan(disabled_directory, 1, 0, units, capacity, count) < 0)
        return -1;

    qsort(units, (size_t) *count, sizeof *units, compare_units);

    for (int i = 1; i < *count; ++i) {
        if (strcmp(units[i - 1].name, units[i].name))
            continue;

        fprintf(stderr,
                "daemond: duplicate unit name %s in the enabled and disabled "
                "directories\n",
                units[i].name);

        return -1;
    }

    for (int i = 0; i < *count; ++i) {
        unit_rebind(&units[i]);
    }

    return units_validate_order(units, *count);
}
