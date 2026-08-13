/* Tiny shared argument-parsing helpers for the userspace tools.
 *
 * All tools parse their command line with getopt_long (named options only;
 * leftover positionals and unrecognized options are rejected).  These two
 * helpers do the strict value validation the option handlers need, so a
 * malformed value is a hard error rather than a silently-truncated atoi().
 */

#ifndef SKITTER_ARGS_H
#define SKITTER_ARGS_H

#include <stdint.h>
#include <stdlib.h>
#include <errno.h>

/* Parse a uint64 the way the tools always have: base 0, so "0x..." is hex,
 * leading "0" is octal, everything else decimal.  The whole string must be
 * consumed.  Returns 0 and stores *out on success, -1 on empty input,
 * trailing garbage, or overflow. */
static inline int parse_u64(const char *s, uint64_t *out)
{
    char *endp;
    uint64_t v;

    errno = 0;
    v = strtoull(s, &endp, 0);
    if (errno || endp == s || *endp != '\0')
        return -1;
    *out = v;
    return 0;
}

/* Parse a strict boolean bit: accepts exactly "0" or "1", nothing else.
 * Returns 0 and stores *out on success, -1 otherwise. */
static inline int parse_bit(const char *s, int *out)
{
    if (s[0] == '\0' || s[1] != '\0')
        return -1;
    if (s[0] == '0') { *out = 0; return 0; }
    if (s[0] == '1') { *out = 1; return 0; }
    return -1;
}

#endif /* SKITTER_ARGS_H */
