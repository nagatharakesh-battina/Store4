/* common.h - shared by server, client and the stress test.
 *
 * Wire format (every message, both directions):
 *     [ 4-byte length, network byte order ][ payload bytes ... ]
 * TCP is a byte stream, so one send() does NOT equal one recv().  The
 * length prefix lets the receiver know exactly where each message ends.
 *
 * Request  payload : OPERATION|field1|field2|...
 * Response payload : first line  OK|...   or   ERR|message
 *                    following lines = data rows, fields separated by '|'
 */
#ifndef COMMON_H
#define COMMON_H

#include <stddef.h>
#include <stdarg.h>

#define DEFAULT_HOST     "127.0.0.1"
#define DEFAULT_PORT     8080
#define DEFAULT_DB_FILE  "products.db"

#define MAX_FRAME_SIZE   (1024 * 1024)   /* refuse bigger messages */
#define FIELD_SEP        '|'
#define MAX_FIELDS       8

/* field limits (checked by client for friendliness AND by server for safety) */
#define USERNAME_MIN     3
#define USERNAME_MAX     32
#define PASSWORD_MIN     4
#define PASSWORD_MAX     64
#define PRODUCT_NAME_MAX 60
#define PRODUCT_DESC_MAX 200
#define SEARCH_MAX       50
#define MAX_PRICE_CENTS  100000000000LL  /* Rs 1,000,000,000.00 */
#define MAX_STOCK        1000000
#define MAX_QTY_PER_LINE 1000

/* operation names */
#define OP_REGISTER             "REGISTER"
#define OP_LOGIN                "LOGIN"
#define OP_LOGOUT               "LOGOUT"
#define OP_VIEW_PRODUCTS        "VIEW_PRODUCTS"
#define OP_SEARCH_PRODUCT       "SEARCH_PRODUCT"
#define OP_ADD_TO_CART          "ADD_TO_CART"
#define OP_VIEW_CART            "VIEW_CART"
#define OP_REMOVE_FROM_CART     "REMOVE_FROM_CART"
#define OP_PLACE_ORDER          "PLACE_ORDER"
#define OP_VIEW_ORDERS          "VIEW_ORDERS"
#define OP_ADMIN_ADD_PRODUCT    "ADMIN_ADD_PRODUCT"
#define OP_ADMIN_UPDATE_PRODUCT "ADMIN_UPDATE_PRODUCT"
#define OP_ADMIN_UPDATE_STOCK   "ADMIN_UPDATE_STOCK"
#define OP_ADMIN_DELETE_PRODUCT "ADMIN_DELETE_PRODUCT"

/* ---- framing: loops until every byte is sent / received ---- */
int   send_all(int fd, const void *buf, size_t len);   /* 0 ok, -1 error      */
int   recv_all(int fd, void *buf, size_t len);         /* 0 ok, -1 error/EOF  */
int   send_frame(int fd, const char *payload, size_t len);
char *recv_frame(int fd, size_t *len_out);   /* malloc'd, NUL-terminated; NULL on close/error */

/* ---- growable string (used to build responses) ---- */
typedef struct { char *data; size_t len, cap; } StrBuf;
void sb_init(StrBuf *sb);
int  sb_appendf(StrBuf *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_free(StrBuf *sb);

/* ---- validation / parsing helpers ---- */
int  is_clean_text(const char *s, size_t min_len, size_t max_len);   /* no '|', no control chars */
int  is_valid_username(const char *s);                               /* letters, digits, _ */
int  parse_long(const char *s, long min, long max, long *out);       /* strict full-string parse */
int  parse_price_cents(const char *s, long long *cents);             /* "499" or "499.50" */
void format_money(long long cents, char *out, size_t size);          /* "Rs 499.50" */
int  split_fields(char *payload, char *fields[], int max_fields);    /* in-place split on '|' */

#endif
