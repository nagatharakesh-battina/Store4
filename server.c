/* server.c - TCP listener: one thread per connected client.
 *
 *   socket() -> bind() -> listen() -> accept() loop
 *   for every accepted connection: pthread_create(client_thread)
 *   client_thread: recv_frame() -> handle_request() -> send_frame() until disconnect
 *
 * Usage: ./server [port] [database_file]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include "server.h"

#define ADMIN_DEFAULT_USER "admin"
#define ADMIN_DEFAULT_PASS "admin123"
#define THREAD_STACK_SIZE  (512 * 1024)   /* small stacks so hundreds of clients are cheap */

static const char *db_path = DEFAULT_DB_FILE;
static volatile sig_atomic_t stop_requested = 0;

static pthread_mutex_t log_mutex   = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t count_mutex = PTHREAD_MUTEX_INITIALIZER;
static int next_client_id = 1;
static int active_clients = 0;

/* ------------------------------------------------------------ logging */

/* The mutex keeps lines from different threads from mixing together. */
void log_msg(const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&log_mutex);
    printf("[SERVER] ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    pthread_mutex_unlock(&log_mutex);
}

/* ------------------------------------------------------------ client thread */

static void *client_thread(void *arg)
{
    Session *s = arg;
    int remaining;

    s->db = db_open(db_path);               /* private connection for this thread */
    if (!s->db) goto cleanup;

    for (;;) {
        size_t len;
        StrBuf resp;
        char *request = recv_frame(s->fd, &len);   /* blocks only THIS thread */
        int sent;

        if (!request) break;                       /* client closed or protocol error */

        sb_init(&resp);
        handle_request(s, request, &resp);
        free(request);
        if (!resp.data) sb_appendf(&resp, "ERR|Server error.\n");

        sent = send_frame(s->fd, resp.data, resp.len);
        sb_free(&resp);
        if (sent < 0) break;
    }

cleanup:
    /* free everything this client owned */
    session_clear_cart(s);
    db_close(s->db);
    close(s->fd);

    pthread_mutex_lock(&count_mutex);
    remaining = --active_clients;
    pthread_mutex_unlock(&count_mutex);
    log_msg("Client %d disconnected (%d still connected)", s->client_id, remaining);
    free(s);
    return NULL;
}

/* ------------------------------------------------------------ main */

static void on_signal(int sig) { (void)sig; stop_requested = 1; }

int main(int argc, char **argv)
{
    int port = DEFAULT_PORT, listen_fd, yes = 1;
    struct sockaddr_in addr;
    struct sigaction sa;
    pthread_attr_t attr;

    if (argc > 1) {
        long p;
        if (!parse_long(argv[1], 1, 65535, &p)) { fprintf(stderr, "Usage: %s [port] [database_file]\n", argv[0]); return 1; }
        port = (int)p;
    }
    if (argc > 2) db_path = argv[2];

    if (db_init(db_path, ADMIN_DEFAULT_USER, ADMIN_DEFAULT_PASS) < 0) {
        fprintf(stderr, "Cannot initialise database '%s'\n", db_path);
        return 1;
    }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;               /* no SA_RESTART: accept() returns on Ctrl+C */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);                /* writing to a closed socket must not kill the server */

    /* 1. create the TCP socket */
    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);   /* quick restart */

    /* 2. bind it to the port on all interfaces */
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }

    /* 3. start listening */
    if (listen(listen_fd, SOMAXCONN) < 0) { perror("listen"); return 1; }

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);   /* no join needed: threads clean up themselves */
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);

    log_msg("Online Shopping Server Started");
    log_msg("Listening on port %d (database: %s)", port, db_path);

    /* 4. accept forever; each client gets its own thread */
    while (!stop_requested) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
        int fd = accept(listen_fd, (struct sockaddr *)&ca, &cl);
        Session *s;
        pthread_t tid;

        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            perror("accept");
            continue;
        }
        s = calloc(1, sizeof *s);
        if (!s) { close(fd); continue; }
        s->fd = fd;
        inet_ntop(AF_INET, &ca.sin_addr, s->ip, sizeof s->ip);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);

        pthread_mutex_lock(&count_mutex);
        s->client_id = next_client_id++;
        active_clients++;
        pthread_mutex_unlock(&count_mutex);

        log_msg("Client %d connected from %s:%d", s->client_id, s->ip, ntohs(ca.sin_port));

        if (pthread_create(&tid, &attr, client_thread, s) != 0) {
            log_msg("Could not start a thread for client %d", s->client_id);
            pthread_mutex_lock(&count_mutex);
            active_clients--;
            pthread_mutex_unlock(&count_mutex);
            close(fd);
            free(s);
        }
    }

    log_msg("Shutting down (all completed orders are already saved in the database)");
    close(listen_fd);
    return 0;
}
