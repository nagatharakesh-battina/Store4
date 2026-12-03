/* client.c - simple terminal client.  It keeps NO business data: every screen
 * is built from what the server just sent, so all clients see the same inventory.
 *
 * Usage: ./client [host] [port]        (default 127.0.0.1 8080)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <termios.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include "client.h"

static int  sock_fd = -1;
static char logged_user[USERNAME_MAX + 1];
static int  is_admin_user = 0;

/* ------------------------------------------------------------ networking */

int connect_to_server(const char *host, const char *port)
{
    struct addrinfo hints, *res, *ai;
    int fd = -1, yes = 1;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;                 /* TCP */
    if (getaddrinfo(host, port, &hints, &res) != 0) return -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;   /* connected */
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    return fd;
}

/* One request -> exactly one response.  The framing functions guarantee we
 * never mix up messages even if TCP splits or joins the bytes. */
char *send_request(const char *fmt, ...)
{
    char req[1024];
    char *resp;
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(req, sizeof req, fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof req) { fprintf(stderr, "Request too long.\n"); exit(1); }

    if (send_frame(sock_fd, req, (size_t)n) < 0 || !(resp = recv_frame(sock_fd, NULL))) {
        fprintf(stderr, "\nConnection to the server was lost.\n");
        exit(1);
    }
    return resp;
}

/* ------------------------------------------------------------ input helpers */

static void quit_client(int code)
{
    if (sock_fd >= 0) close(sock_fd);
    exit(code);
}

/* returns the line without '\n'; on end-of-input (Ctrl+D) leaves cleanly */
static void read_line(const char *prompt, char *buf, size_t size)
{
    size_t len;
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(buf, (int)size, stdin)) { printf("\n"); quit_client(0); }
    len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') buf[--len] = '\0';
    else { int ch; while ((ch = getchar()) != '\n' && ch != EOF) {} }   /* drop the rest of a too-long line */
    while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\r')) buf[--len] = '\0';
}

static void read_password(const char *prompt, char *buf, size_t size)
{
    struct termios oldt, newt;
    int hide = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &oldt) == 0;
    if (hide) { newt = oldt; newt.c_lflag &= (tcflag_t)~ECHO; tcsetattr(STDIN_FILENO, TCSANOW, &newt); }
    read_line(prompt, buf, size);
    if (hide) { tcsetattr(STDIN_FILENO, TCSANOW, &oldt); printf("\n"); }
}

static int read_choice(void)
{
    char buf[32];
    long v;
    read_line("\nEnter your choice: ", buf, sizeof buf);
    return parse_long(buf, 0, 1000, &v) ? (int)v : -1;
}

static int ask_number(const char *prompt, long min, long max, long *out)
{
    char buf[32];
    read_line(prompt, buf, sizeof buf);
    if (!parse_long(buf, min, max, out)) { printf("  Invalid number.\n"); return 0; }
    return 1;
}

static int ask_text(const char *prompt, char *buf, size_t size, size_t min_len, size_t max_len)
{
    read_line(prompt, buf, size);
    if (!is_clean_text(buf, min_len, max_len)) {
        printf("  Invalid input (%zu-%zu characters, no '|' or control characters).\n", min_len, max_len);
        return 0;
    }
    return 1;
}

static int ask_price(const char *prompt, long long *cents)
{
    char buf[32];
    read_line(prompt, buf, sizeof buf);
    if (!parse_price_cents(buf, cents)) { printf("  Invalid price (example: 499 or 499.50).\n"); return 0; }
    return 1;
}

/* ------------------------------------------------------------ response helpers */

static int resp_ok(const char *resp) { return strncmp(resp, "OK|", 3) == 0; }

/* print "ERR|message" nicely */
static void show_error(const char *resp)
{
    const char *m = strncmp(resp, "ERR|", 4) == 0 ? resp + 4 : resp;
    printf("  ! %.*s\n", (int)strcspn(m, "\n"), m);
}

/* print the text after "OK|" on the first line */
static void show_ok_message(const char *resp)
{
    printf("  %.*s\n", (int)strcspn(resp + 3, "\n"), resp + 3);
}

/* returns the next line (NUL-terminated) and advances *cursor; NULL at the end */
static char *next_line(char **cursor)
{
    char *start = *cursor, *nl;
    if (!start || !*start) return NULL;
    nl = strchr(start, '\n');
    if (nl) { *nl = '\0'; *cursor = nl + 1; } else *cursor = start + strlen(start);
    return start;
}

/* ------------------------------------------------------------ screens */

static void print_products(char *resp)
{
    char *cur = resp, *line, money[32];
    int count = 0;

    next_line(&cur);                                         /* skip "OK|n" */
    printf("\n%-5s %-22s %-30s %14s %7s\n", "ID", "Name", "Description", "Price", "Stock");
    printf("-----------------------------------------------------------------------------------\n");
    while ((line = next_line(&cur)) != NULL) {
        char *f[MAX_FIELDS];
        if (split_fields(line, f, MAX_FIELDS) != 5) continue;
        format_money(atoll(f[3]), money, sizeof money);
        printf("%-5s %-22.22s %-30.30s %14s %7s\n", f[0], f[1], f[2], money, f[4]);
        count++;
    }
    if (count == 0) printf("  (no products found)\n");
}

static void do_view_products(void)
{
    char *resp = send_request(OP_VIEW_PRODUCTS);
    if (resp_ok(resp)) print_products(resp); else show_error(resp);
    free(resp);
}

static void do_search(void)
{
    char kw[SEARCH_MAX + 2], *resp;
    if (!ask_text("Search for: ", kw, sizeof kw, 1, SEARCH_MAX)) return;
    resp = send_request(OP_SEARCH_PRODUCT "|%s", kw);
    if (resp_ok(resp)) print_products(resp); else show_error(resp);
    free(resp);
}

static void print_cart(char *resp)
{
    char *cur = resp, *line, *hdr, money[32], money2[32];
    char *hf[MAX_FIELDS];
    int count = 0;

    hdr = next_line(&cur);
    if (split_fields(hdr, hf, MAX_FIELDS) < 3) return;
    if (atoi(hf[2]) == 0) { printf("  Your cart is empty.\n"); return; }
    printf("\n%-5s %-26s %12s %5s %14s\n", "ID", "Name", "Unit price", "Qty", "Line total");
    printf("--------------------------------------------------------------------\n");
    while ((line = next_line(&cur)) != NULL) {
        char *f[MAX_FIELDS];
        if (split_fields(line, f, MAX_FIELDS) != 5) continue;
        format_money(atoll(f[2]), money, sizeof money);
        format_money(atoll(f[4]), money2, sizeof money2);
        printf("%-5s %-26.26s %12s %5s %14s\n", f[0], f[1], money, f[3], money2);
        count++;
    }
    if (count == 0) { printf("  Your cart is empty.\n"); return; }
    format_money(atoll(hf[1]), money, sizeof money);
    printf("--------------------------------------------------------------------\n");
    printf("%*s %s\n", 46, "TOTAL:", money);
}

static int do_view_cart(void)         /* returns number of lines in the cart */
{
    char *resp = send_request(OP_VIEW_CART);
    int lines = 0;
    if (resp_ok(resp)) {
        char *copy = strdup(resp), *c = copy, *hdr, *hf[MAX_FIELDS];
        hdr = next_line(&c);
        if (hdr && split_fields(hdr, hf, MAX_FIELDS) >= 3) lines = atoi(hf[2]);
        free(copy);
        print_cart(resp);
    } else show_error(resp);
    free(resp);
    return lines;
}

static void do_add_to_cart(void)
{
    long id, qty;
    char *resp;
    if (!ask_number("Product ID: ", 1, 2000000000L, &id)) return;
    if (!ask_number("Quantity: ", 1, MAX_QTY_PER_LINE, &qty)) return;
    resp = send_request(OP_ADD_TO_CART "|%ld|%ld", id, qty);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
}

static void do_remove_from_cart(void)
{
    long id;
    char *resp;
    if (do_view_cart() == 0) return;
    if (!ask_number("Product ID to remove: ", 1, 2000000000L, &id)) return;
    resp = send_request(OP_REMOVE_FROM_CART "|%ld", id);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
}

static void do_place_order(void)
{
    char answer[16], *resp, money[32];
    if (do_view_cart() == 0) return;
    read_line("\nConfirm order and pay (simulated)? (y/n): ", answer, sizeof answer);
    if (answer[0] != 'y' && answer[0] != 'Y') { printf("  Order cancelled. Your cart is unchanged.\n"); return; }

    resp = send_request(OP_PLACE_ORDER);
    if (resp_ok(resp)) {
        char *f[MAX_FIELDS];
        char *line = strdup(resp);
        line[strcspn(line, "\n")] = '\0';
        if (split_fields(line, f, MAX_FIELDS) >= 4) {
            format_money(atoll(f[2]), money, sizeof money);
            printf("\n  ORDER CONFIRMED\n  Order ID : %s\n  Total    : %s\n  Status   : %s\n  Payment  : simulated - PAID\n",
                   f[1], money, f[3]);
        }
        free(line);
    } else {
        show_error(resp);
        printf("  Your cart was kept. View the product list to see the current stock.\n");
    }
    free(resp);
}

static void do_view_orders(void)
{
    char *resp = send_request(OP_VIEW_ORDERS), money[32];
    if (!resp_ok(resp)) { show_error(resp); free(resp); return; }
    {
        char *cur = resp, *line;
        int count = 0;
        next_line(&cur);
        while ((line = next_line(&cur)) != NULL) {
            char *f[MAX_FIELDS];
            int n = split_fields(line, f, MAX_FIELDS);
            if (n == 5 && strcmp(f[0], "ORDER") == 0) {
                format_money(atoll(f[4]), money, sizeof money);
                printf("\nOrder #%s   %s   Status: %s   Total: %s\n", f[1], f[2], f[3], money);
                count++;
            } else if (n == 5 && strcmp(f[0], "ITEM") == 0) {
                format_money(atoll(f[3]), money, sizeof money);
                printf("    %3s x %-28.28s @ %s\n", f[4], f[2], money);
            }
        }
        if (count == 0) printf("  You have not placed any orders yet.\n");
    }
    free(resp);
}

/* ------------------------------------------------------------ administrator screens */

/* look up the current name/description/price of a product (for "press Enter to keep") */
static int fetch_product(long id, char *name, char *desc, long long *cents)
{
    char *resp = send_request(OP_VIEW_PRODUCTS), *cur = resp, *line;
    int found = 0;
    if (!resp_ok(resp)) { free(resp); return 0; }
    next_line(&cur);
    while ((line = next_line(&cur)) != NULL) {
        char *f[MAX_FIELDS];
        if (split_fields(line, f, MAX_FIELDS) == 5 && atol(f[0]) == id) {
            snprintf(name, PRODUCT_NAME_MAX + 1, "%s", f[1]);
            snprintf(desc, PRODUCT_DESC_MAX + 1, "%s", f[2]);
            *cents = atoll(f[3]);
            found = 1;
            break;
        }
    }
    free(resp);
    return found;
}

static void do_admin_add(void)
{
    char name[PRODUCT_NAME_MAX + 2], desc[PRODUCT_DESC_MAX + 2], *resp;
    long long cents; long stock;
    if (!ask_text("Product name: ", name, sizeof name, 1, PRODUCT_NAME_MAX)) return;
    if (!ask_text("Description : ", desc, sizeof desc, 0, PRODUCT_DESC_MAX)) return;
    if (!ask_price("Price (Rs)  : ", &cents)) return;
    if (!ask_number("Stock       : ", 0, MAX_STOCK, &stock)) return;
    resp = send_request(OP_ADMIN_ADD_PRODUCT "|%s|%s|%lld|%ld", name, desc, cents, stock);
    if (resp_ok(resp)) printf("  Product added with ID %.*s. All clients can see it now.\n", (int)strcspn(resp + 3, "\n"), resp + 3);
    else show_error(resp);
    free(resp);
}

static void do_admin_update(void)
{
    char name[PRODUCT_NAME_MAX + 2], desc[PRODUCT_DESC_MAX + 2], cur_name[PRODUCT_NAME_MAX + 1],
         cur_desc[PRODUCT_DESC_MAX + 1], price_in[32], money[32], *resp;
    long long cents, cur_cents;
    long id;

    if (!ask_number("Product ID to update: ", 1, 2000000000L, &id)) return;
    if (!fetch_product(id, cur_name, cur_desc, &cur_cents)) { printf("  ! No product with that ID.\n"); return; }
    format_money(cur_cents, money, sizeof money);
    printf("  Current: %s | %s | %s   (press Enter to keep a value)\n", cur_name, cur_desc, money);

    read_line("New name       : ", name, sizeof name);
    if (!name[0]) snprintf(name, sizeof name, "%s", cur_name);
    read_line("New description: ", desc, sizeof desc);
    if (!desc[0]) snprintf(desc, sizeof desc, "%s", cur_desc);
    read_line("New price (Rs) : ", price_in, sizeof price_in);
    if (!price_in[0]) cents = cur_cents;
    else if (!parse_price_cents(price_in, &cents)) { printf("  Invalid price.\n"); return; }
    if (!is_clean_text(name, 1, PRODUCT_NAME_MAX) || !is_clean_text(desc, 0, PRODUCT_DESC_MAX)) {
        printf("  Invalid name or description.\n");
        return;
    }
    resp = send_request(OP_ADMIN_UPDATE_PRODUCT "|%ld|%s|%s|%lld", id, name, desc, cents);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
}

static void do_admin_stock(void)
{
    long id, stock;
    char *resp;
    if (!ask_number("Product ID: ", 1, 2000000000L, &id)) return;
    if (!ask_number("New stock quantity: ", 0, MAX_STOCK, &stock)) return;
    resp = send_request(OP_ADMIN_UPDATE_STOCK "|%ld|%ld", id, stock);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
}

static void do_admin_delete(void)
{
    long id;
    char answer[16], *resp;
    if (!ask_number("Product ID to delete: ", 1, 2000000000L, &id)) return;
    read_line("Really delete it? (y/n): ", answer, sizeof answer);
    if (answer[0] != 'y' && answer[0] != 'Y') { printf("  Cancelled.\n"); return; }
    resp = send_request(OP_ADMIN_DELETE_PRODUCT "|%ld", id);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
}

/* ------------------------------------------------------------ accounts */

static void do_register(void)
{
    char user[USERNAME_MAX + 2], pw[PASSWORD_MAX + 2], pw2[PASSWORD_MAX + 2], *resp;
    read_line("Choose a username (3-32 letters/digits/_): ", user, sizeof user);
    if (!is_valid_username(user)) { printf("  ! Invalid username.\n"); return; }
    read_password("Choose a password (4-64 characters): ", pw, sizeof pw);
    read_password("Repeat the password: ", pw2, sizeof pw2);
    if (strcmp(pw, pw2) != 0) { printf("  ! Passwords do not match.\n"); return; }
    if (!is_clean_text(pw, PASSWORD_MIN, PASSWORD_MAX)) { printf("  ! Password must be 4-64 characters, no '|'.\n"); return; }
    resp = send_request(OP_REGISTER "|%s|%s", user, pw);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
}

static int do_login(void)           /* 1 on success */
{
    char user[USERNAME_MAX + 2], pw[PASSWORD_MAX + 2], *resp;
    int ok = 0;
    read_line("Username: ", user, sizeof user);
    read_password("Password: ", pw, sizeof pw);
    if (!is_valid_username(user) || !is_clean_text(pw, 1, PASSWORD_MAX)) {
        printf("  ! Invalid username or password.\n");
        return 0;
    }
    resp = send_request(OP_LOGIN "|%s|%s", user, pw);
    if (resp_ok(resp)) {
        char *f[MAX_FIELDS];
        char *line = strdup(resp);
        line[strcspn(line, "\n")] = '\0';
        if (split_fields(line, f, MAX_FIELDS) >= 3) {
            snprintf(logged_user, sizeof logged_user, "%s", f[2]);
            is_admin_user = strcmp(f[1], "admin") == 0;
            printf("  Welcome, %s!\n", logged_user);
            ok = 1;
        }
        free(line);
    } else show_error(resp);
    free(resp);
    return ok;
}

static void do_logout(void)
{
    char *resp = send_request(OP_LOGOUT);
    if (resp_ok(resp)) show_ok_message(resp); else show_error(resp);
    free(resp);
    logged_user[0] = '\0';
    is_admin_user = 0;
}

/* ------------------------------------------------------------ menus */

void customer_menu(void)
{
    int running = 1;
    while (running) {
        printf("\n========== SHOPPING MENU ==========   (user: %s)\n\n"
               "1. View All Products\n2. Search Product\n3. Add Product to Cart\n4. View Cart\n"
               "5. Remove Product from Cart\n6. Place Order\n7. View Order History\n8. Logout\n", logged_user);
        switch (read_choice()) {
        case 1: do_view_products(); break;
        case 2: do_search(); break;
        case 3: do_add_to_cart(); break;
        case 4: do_view_cart(); break;
        case 5: do_remove_from_cart(); break;
        case 6: do_place_order(); break;
        case 7: do_view_orders(); break;
        case 8: do_logout(); running = 0; break;
        default: printf("  Please enter a number from 1 to 8.\n");
        }
    }
}

void admin_menu(void)
{
    int running = 1;
    while (running) {
        printf("\n========== ADMINISTRATOR MENU ==========   (user: %s)\n\n"
               "1. Add New Product\n2. View All Products\n3. Update Product Details\n"
               "4. Update Stock Quantity\n5. Delete Product\n6. Logout\n", logged_user);
        switch (read_choice()) {
        case 1: do_admin_add(); break;
        case 2: do_view_products(); break;
        case 3: do_admin_update(); break;
        case 4: do_admin_stock(); break;
        case 5: do_admin_delete(); break;
        case 6: do_logout(); running = 0; break;
        default: printf("  Please enter a number from 1 to 6.\n");
        }
    }
}

void auth_menu(void)
{
    for (;;) {
        printf("\n========== ONLINE SHOPPING SYSTEM ==========\n\n1. Register\n2. Login\n3. Exit\n");
        switch (read_choice()) {
        case 1: do_register(); break;
        case 2:
            if (do_login()) { if (is_admin_user) admin_menu(); else customer_menu(); }
            break;
        case 3: printf("Goodbye!\n"); return;
        default: printf("  Please enter 1, 2 or 3.\n");
        }
    }
}

int main(int argc, char **argv)
{
    const char *host = argc > 1 ? argv[1] : DEFAULT_HOST;
    char port[16];
    if (argc > 2) snprintf(port, sizeof port, "%s", argv[2]); else snprintf(port, sizeof port, "%d", DEFAULT_PORT);

    sock_fd = connect_to_server(host, port);
    if (sock_fd < 0) {
        fprintf(stderr, "Cannot connect to %s:%s - is the server running?\n", host, port);
        return 1;
    }
    printf("Connected to server %s:%s\n", host, port);
    auth_menu();
    quit_client(0);
    return 0;
}
