/* server.h - per-client session and the pieces shared by server.c / handlers.c */
#ifndef SERVER_H
#define SERVER_H

#include <netinet/in.h>
#include "common.h"
#include "database.h"

/* Everything that belongs to ONE connected client.  Each client thread owns
 * its Session exclusively, so the cart needs no lock: no other thread can
 * ever see it. */
typedef struct {
    int       fd;
    int       client_id;
    char      ip[INET_ADDRSTRLEN];
    sqlite3  *db;                /* this thread's own database connection */
    int       logged_in;
    User      user;
    CartLine *cart;              /* grows as needed - no fixed limit */
    int       cart_len, cart_cap;
} Session;

/* thread-safe "[SERVER] ..." logging to the server terminal */
void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* handlers.c: parse one request payload and build the response text */
void handle_request(Session *s, char *payload, StrBuf *resp);
void session_clear_cart(Session *s);

#endif
