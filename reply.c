#include "reply.h"

#include <string.h>

static int control_byte(unsigned char byte) {
    return byte < 0x20 || byte == 0x7f;
}

static int append_bytes(char* buffer, size_t capacity, size_t* used, const char* text,
                        size_t length) {
    if (length == 0)
        return 0;

    if (capacity == 0 || *used >= capacity - 1)
        return -1;

    const size_t room = capacity - 1 - *used;

    int truncated = 0;

    if (length > room) {
        length    = room;
        truncated = 1;
    }

    memcpy(buffer + *used, text, length);

    *used += length;
    buffer[*used] = '\0';

    return truncated ? -1 : 0;
}

int reply_append_literal(char* buffer, size_t capacity, size_t* used, const char* text) {
    return append_bytes(buffer, capacity, used, text, strlen(text));
}

int reply_append_field(char* buffer, size_t capacity, size_t* used, const char* text) {
    static const char hex[] = "0123456789abcdef";

    for (const unsigned char* cursor = (const unsigned char*) text; *cursor; ++cursor) {
        if (!control_byte(*cursor)) {
            if (append_bytes(buffer, capacity, used, (const char*) cursor, 1) < 0)
                return -1;

            continue;
        }

        const char escaped[] = {'\\', 'x', hex[*cursor >> 4], hex[*cursor & 0xf]};

        if (append_bytes(buffer, capacity, used, escaped, sizeof escaped) < 0)
            return -1;
    }

    return 0;
}

size_t reply_escape(char* out, size_t capacity, const char* text) {
    size_t used = 0;

    if (capacity == 0)
        return 0;

    out[0] = '\0';

    reply_append_field(out, capacity, &used, text);

    return used;
}

void reply_terminate_line(char* buffer, size_t capacity, size_t* used) {
    if (capacity == 0) {
        *used = 0;

        return;
    }

    if (*used >= capacity)
        *used = capacity - 1;

    if (*used == 0) {
        if (capacity < 2)
            return;

        buffer[0] = '\n';

        *used = 1;
    }
    else if (buffer[*used - 1] != '\n') {
        if (*used < capacity - 1)
            buffer[(*used)++] = '\n';
        else
            buffer[*used - 1] = '\n';
    }

    buffer[*used] = '\0';
}
