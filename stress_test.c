/* stress_test.c - automated check of the live server over REAL TCP connections.
 *
 * It opens many genuine sockets at once (one thread per simulated shopper),
 * talks the same framed protocol as client.c, and checks:
 *   1. framing   : two requests in one send(), and one request sent byte-by-byte
 *   2. visibility: a product added by the admin is seen by another client at once
 *   3. isolation : one user cannot see another user's cart or orders
 *   4. overselling: N clients race for the last unit(s); exactly that many succeed
 *
 * Usage: ./stress_test [host] [port] [clients]      (server must already be running)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <netdb.h>
#include <sys/socket.h>
#include "common.h"

static const char *g_host = DEFAULT_HOST, *g_port = "8080";
static int g_failures = 0;

static void check(int cond, const char *what)
{
    printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) g_failures++;
}

static int dial(void)
{
    struct addrinfo hints, *res;
    int fd = -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(g_host, g_port, &hints, &res) != 0) return -1;
    fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) < 0) { close(fd); fd = -1; }
    freeaddrinfo(res);
    return fd;
}

/* send one request, return the response (caller frees) */
static char *rpc(int fd, const char *fmt, ...)
{
    char req[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(req, sizeof req, fmt, ap);
    va_end(ap);
    if (send_frame(fd, req, (size_t)n) < 0) return NULL;
    return recv_frame(fd, NULL);
}

static int is_ok(const char *r) { return r && strncmp(r, "OK|", 3) == 0; }

static int login_as(int fd, const char *user, const char *pass)
{
    char *r = rpc(fd, OP_LOGIN "|%s|%s", user, pass);
    int ok = is_ok(r);
    free(r);
    return ok;
}

/* ---------------------------------------------------------------- race test */

typedef struct {
    int index, product_id;
    pthread_barrier_t *barrier;
    int result;                 /* 1 = order placed, 0 = rejected, -1 = test error */
    char reason[200];
} Racer;

static void *racer_thread(void *arg)
{
    Racer *r = arg;
    char user[40], *resp;
    int fd = dial();

    r->result = -1;
    if (fd < 0) { pthread_barrier_wait(r->barrier); return NULL; }
    snprintf(user, sizeof user, "racer%d_%d", (int)getpid(), r->index);

    resp = rpc(fd, OP_REGISTER "|%s|secret1", user);  free(resp);
    if (!login_as(fd, user, "secret1")) { pthread_barrier_wait(r->barrier); close(fd); return NULL; }
    resp = rpc(fd, OP_ADD_TO_CART "|%d|1", r->product_id);
    if (!is_ok(resp)) { free(resp); pthread_barrier_wait(r->barrier); close(fd); return NULL; }
    free(resp);

    pthread_barrier_wait(r->barrier);           /* everyone is ready: all fire PLACE_ORDER together */

    resp = rpc(fd, OP_PLACE_ORDER);
    if (is_ok(resp)) r->result = 1;
    else if (resp) { r->result = 0; snprintf(r->reason, sizeof r->reason, "%.*s", (int)strcspn(resp, "\n"), resp); }
    free(resp);
    close(fd);
    return NULL;
}

static int add_product(int admin_fd, const char *name, int cents, int stock)
{
    char *r = rpc(admin_fd, OP_ADMIN_ADD_PRODUCT "|%s|stress test item|%d|%d", name, cents, stock);
    int id = is_ok(r) ? atoi(r + 3) : -1;
    free(r);
    return id;
}

static long stock_of(int fd, int product_id)
{
    char *r = rpc(fd, OP_VIEW_PRODUCTS), *cur, *line;
    long stock = -1;
    if (!is_ok(r)) { free(r); return -1; }
    cur = r;
    for (line = strtok_r(cur, "\n", &cur); line; line = strtok_r(NULL, "\n", &cur)) {
        char *f[MAX_FIELDS];
        if (split_fields(line, f, MAX_FIELDS) == 5 && atoi(f[0]) == product_id) stock = atol(f[4]);
    }
    free(r);
    return stock;
}

static void race(int admin_fd, int n_clients, int stock, const char *label)
{
    pthread_t *th = calloc((size_t)n_clients, sizeof *th);
    Racer *rc = calloc((size_t)n_clients, sizeof *rc);
    pthread_barrier_t barrier;
    char name[80], msg[160];
    int i, won = 0, lost = 0, errors = 0, id, expected = stock < n_clients ? stock : n_clients;
    const char *sample = "";

    snprintf(name, sizeof name, "%s_%d", label, (int)getpid());
    id = add_product(admin_fd, name, 4999900, stock);
    snprintf(msg, sizeof msg, "admin created '%s' (id %d) with stock %d", name, id, stock);
    check(id > 0, msg);

    pthread_barrier_init(&barrier, NULL, (unsigned)n_clients);
    for (i = 0; i < n_clients; i++) {
        rc[i].index = i + (stock * 1000); rc[i].product_id = id; rc[i].barrier = &barrier;
        pthread_create(&th[i], NULL, racer_thread, &rc[i]);
    }
    for (i = 0; i < n_clients; i++) pthread_join(th[i], NULL);
    for (i = 0; i < n_clients; i++) {
        if (rc[i].result == 1) won++;
        else if (rc[i].result == 0) { lost++; sample = rc[i].reason; }
        else errors++;
    }
    printf("      %d clients raced: %d orders succeeded, %d rejected, %d setup errors\n", n_clients, won, lost, errors);
    if (lost) printf("      example rejection: %s\n", sample);

    snprintf(msg, sizeof msg, "exactly %d order(s) succeeded (stock was %d)", expected, stock);
    check(errors == 0 && won == expected, msg);
    check(stock_of(admin_fd, id) == (stock > n_clients ? stock - n_clients : 0), "final stock is correct and never negative");

    pthread_barrier_destroy(&barrier);
    free(th); free(rc);
}

/* ---------------------------------------------------------------- main */

int main(int argc, char **argv)
{
    int admin, a, b, id, n_clients = 20;
    char *r, user1[40], user2[40];
    unsigned i;

    if (argc > 1) g_host = argv[1];
    if (argc > 2) g_port = argv[2];
    if (argc > 3) n_clients = atoi(argv[3]);
    if (n_clients < 2) n_clients = 2;

    admin = dial();
    if (admin < 0) { fprintf(stderr, "Cannot connect to %s:%s - start ./server first.\n", g_host, g_port); return 2; }
    if (!login_as(admin, "admin", "admin123")) { fprintf(stderr, "Admin login failed.\n"); return 2; }

    printf("TEST 1: message framing over TCP\n");
    {
        /* two complete frames glued into ONE send() */
        char buf[256];
        const char *p = OP_VIEW_PRODUCTS;
        uint32_t len = htonl((uint32_t)strlen(p));
        size_t one = 4 + strlen(p), off = 0;
        char *r1, *r2;
        memcpy(buf, &len, 4); memcpy(buf + 4, p, strlen(p));
        memcpy(buf + one, buf, one);
        send_all(admin, buf, one * 2);
        r1 = recv_frame(admin, NULL); r2 = recv_frame(admin, NULL);
        check(is_ok(r1) && is_ok(r2), "two requests sent in one send() -> two separate replies");
        free(r1); free(r2);

        /* one frame dribbled out one byte at a time */
        for (off = 0; off < one; off++) { send_all(admin, buf + off, 1); usleep(3000); }
        r1 = recv_frame(admin, NULL);
        check(is_ok(r1), "one request sent byte-by-byte is still understood");
        free(r1);
    }

    printf("TEST 2: new product is visible to other clients immediately\n");
    snprintf(user1, sizeof user1, "alice%d", (int)getpid());
    snprintf(user2, sizeof user2, "bob%d", (int)getpid());
    a = dial(); b = dial();
    free(rpc(a, OP_REGISTER "|%s|pass1234", user1)); free(rpc(b, OP_REGISTER "|%s|pass1234", user2));
    check(login_as(a, user1, "pass1234") && login_as(b, user2, "pass1234"), "two customers registered and logged in");
    id = add_product(admin, "Visibility Laptop", 8999900, 3);
    check(stock_of(b, id) == 3, "customer B sees the admin's new product with stock 3");
    free(rpc(admin, OP_ADMIN_UPDATE_STOCK "|%d|7", id));
    check(stock_of(a, id) == 7, "customer A sees the updated stock 7 at once");

    printf("TEST 3: carts and order history are private\n");
    free(rpc(a, OP_ADD_TO_CART "|%d|2", id));
    r = rpc(a, OP_VIEW_CART);  check(is_ok(r) && strstr(r, "Visibility Laptop"), "A's cart contains the laptop"); free(r);
    r = rpc(b, OP_VIEW_CART);  check(is_ok(r) && !strstr(r, "Visibility Laptop"), "B's cart does not show A's items"); free(r);
    r = rpc(a, OP_PLACE_ORDER); check(is_ok(r), "A places an order"); free(r);
    r = rpc(a, OP_VIEW_ORDERS); check(is_ok(r) && strstr(r, "ORDER|"), "A sees own order history"); free(r);
    r = rpc(b, OP_VIEW_ORDERS); check(is_ok(r) && !strstr(r, "ORDER|"), "B's order history is empty"); free(r);
    r = rpc(a, OP_ADMIN_ADD_PRODUCT "|x|y|100|1"); check(r && strncmp(r, "ERR|", 4) == 0, "customer cannot use admin operations"); free(r);
    check(stock_of(b, id) == 5, "stock dropped from 7 to 5 after A's order");

    printf("TEST 4: overselling prevention (simultaneous checkout)\n");
    race(admin, 2, 1, "LastLaptop");
    race(admin, n_clients, 1, "OneLeft");
    race(admin, n_clients, 5, "FiveLeft");

    for (i = 0; i < 1; i++) { close(a); close(b); close(admin); }
    printf("\n%s (%d failure%s)\n", g_failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
