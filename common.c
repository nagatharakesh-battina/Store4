/* common.c - message framing, string buffer, validation helpers */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include "common.h"

/* ------------------------------------------------------------ framing */

/* send() may write only part of the buffer, so keep going until done. */
int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* recv() may return fewer bytes than asked (or several messages' worth),
 * so keep reading until we have exactly len bytes. n == 0 means the peer closed. */
int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int send_frame(int fd, const char *payload, size_t len)
{
    uint32_t net_len;
    if (len > MAX_FRAME_SIZE) return -1;
    net_len = htonl((uint32_t)len);
    if (send_all(fd, &net_len, sizeof net_len) < 0) return -1;
    return send_all(fd, payload, len);
}

char *recv_frame(int fd, size_t *len_out)
{
    uint32_t net_len;
    size_t len;
    char *buf;

    if (recv_all(fd, &net_len, sizeof net_len) < 0) return NULL;
    len = ntohl(net_len);
    if (len > MAX_FRAME_SIZE) return NULL;          /* protocol violation */
    buf = malloc(len + 1);
    if (!buf) return NULL;
    if (len > 0 && recv_all(fd, buf, len) < 0) { free(buf); return NULL; }
    buf[len] = '\0';
    if (len_out) *len_out = len;
    return buf;
}

/* ------------------------------------------------------------ StrBuf */

void sb_init(StrBuf *sb) { sb->data = NULL; sb->len = sb->cap = 0; }

int sb_appendf(StrBuf *sb, const char *fmt, ...)
{
    va_list ap, ap2;
    int need;

    va_start(ap, fmt);
    va_copy(ap2, ap);
    need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { va_end(ap2); return -1; }

    if (sb->len + (size_t)need + 1 > sb->cap) {
        size_t newcap = sb->cap ? sb->cap : 256;
        char *p;
        while (newcap < sb->len + (size_t)need + 1) newcap *= 2;
        p = realloc(sb->data, newcap);
        if (!p) { va_end(ap2); return -1; }
        sb->data = p;
        sb->cap = newcap;
    }
    vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)need;
    return 0;
}

void sb_free(StrBuf *sb) { free(sb->data); sb_init(sb); }

/* ------------------------------------------------------------ validation */

int is_clean_text(const char *s, size_t min_len, size_t max_len)
{
    size_t n = strlen(s), i;
    if (n < min_len || n > max_len) return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == FIELD_SEP || c < 32 || c == 127) return 0;
    }
    return 1;
}

int is_valid_username(const char *s)
{
    size_t n = strlen(s), i;
    if (n < USERNAME_MIN || n > USERNAME_MAX) return 0;
    for (i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_') return 0;
    return 1;
}

int parse_long(const char *s, long min, long max, long *out)
{
    char *end;
    long v;
    if (!s || !*s) return 0;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < min || v > max) return 0;
    *out = v;
    return 1;
}

/* Accepts "499", "499.5", "499.50"; result in cents (no floating point). */
int parse_price_cents(const char *s, long long *cents)
{
    long long whole = 0, frac = 0;
    int digits = 0, frac_digits = 0, seen_dot = 0;

    if (!s || !*s) return 0;
    for (; *s; s++) {
        if (*s == '.' && !seen_dot) { seen_dot = 1; continue; }
        if (!isdigit((unsigned char)*s)) return 0;
        if (!seen_dot) {
            whole = whole * 10 + (*s - '0');
            if (whole > MAX_PRICE_CENTS / 100) return 0;
            digits++;
        } else {
            if (frac_digits >= 2) return 0;
            frac = frac * 10 + (*s - '0');
            frac_digits++;
        }
    }
    if (digits == 0) return 0;
    if (frac_digits == 1) frac *= 10;
    *cents = whole * 100 + frac;
    return 1;
}

void format_money(long long cents, char *out, size_t size)
{
    snprintf(out, size, "Rs %lld.%02lld", cents / 100, cents % 100);
}

int split_fields(char *payload, char *fields[], int max_fields)
{
    int n = 0;
    char *p = payload;
    while (n < max_fields) {
        char *bar = strchr(p, FIELD_SEP);
        fields[n++] = p;
        if (!bar) return n;
        *bar = '\0';
        p = bar + 1;
    }
    return -1;      /* too many fields */
}
