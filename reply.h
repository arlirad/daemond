#pragma once

#include <stddef.h>

/* The control protocol frames every reply by LF, so text that reaches a reply
 * must never carry a raw control byte.  `reply_append_literal` is for protocol
 * literals and preformatted internal text; `reply_append_field` is for fields
 * that originate outside the daemon and renders control bytes as \xNN. */

/* Append `text`, writing only as much as fits and returning -1 when part of
 * it did not fit.  A full write returns 0. */
int reply_append_literal(char* buffer, size_t capacity, size_t* used, const char* text);

/* Append an external field, escaping control bytes (0x00..0x1f, 0x7f) as
 * \xNN so the field cannot terminate or forge a reply line.  Returns -1 when
 * the escaped field did not fit, 0 otherwise. */
int reply_append_field(char* buffer, size_t capacity, size_t* used, const char* text);

/* Copy `text` into `out` using the same escaping as `reply_append_field` and
 * return the produced length. */
size_t reply_escape(char* out, size_t capacity, const char* text);

/* Guarantee the reply ends with the protocol's LF terminator.  When a writer
 * filled the buffer there is no room to append one, so the final byte is
 * replaced; the response stays bounded and always ends with LF. */
void reply_terminate_line(char* buffer, size_t capacity, size_t* used);
