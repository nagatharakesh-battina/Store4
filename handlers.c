/* handlers.c - turns one request into one response.
 *
 * Every request is validated here (field count, lengths, numbers, role)
 * before anything touches the database: never trust the client program.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "server.h"

typedef enum { ACCESS_ANYONE, ACCESS_LOGGED_IN, ACCESS_CUSTOMER, ACCESS_ADMIN } Access;

/* ------------------------------------------------------------ small helpers */

static void reply_err(StrBuf *r, const char *msg) { sb_appendf(r, "ERR|%s\n", msg); }

static int parse_cents(const char *s, long long *out)
{
    char *end;
    long long v;
    if (!s || !*s) return 0;
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno || *end || v < 0 || v > MAX_PRICE_CENTS) return 0;
    *out = v;
    return 1;
}

static const char *who(const Session *s) { return s->logged_in ? s->user.username : "guest"; }

void session_clear_cart(Session *s)
{
    free(s->cart);
    s->cart = NULL;
    s->cart_len = s->cart_cap = 0;
}

static int cart_find(const Session *s, long product_id)
{
    int i;
    for (i = 0; i < s->cart_len; i++)
        if (s->cart[i].product_id == product_id) return i;
    return -1;
}

static void cart_remove_at(Session *s, int idx)
{
    memmove(&s->cart[idx], &s->cart[idx + 1], (size_t)(s->cart_len - idx - 1) * sizeof(CartLine));
    s->cart_len--;
}

static void send_product_rows(StrBuf *r, const Product *p, int n)
{
    int i;
    sb_appendf(r, "OK|%d\n", n);
    for (i = 0; i < n; i++)
        sb_appendf(r, "%ld|%s|%s|%lld|%ld\n", p[i].id, p[i].name, p[i].description,
                   p[i].price_cents, p[i].stock);
}

/* ------------------------------------------------------------ accounts */

static void h_register(Session *s, char **f, StrBuf *r)
{
    if (s->logged_in) { reply_err(r, "Logout before registering a new account."); return; }
    if (!is_valid_username(f[1])) {
        reply_err(r, "Username must be 3-32 characters: letters, digits or underscore.");
        return;
    }
    if (!is_clean_text(f[2], PASSWORD_MIN, PASSWORD_MAX)) {
        reply_err(r, "Password must be 4-64 characters and must not contain '|'.");
        return;
    }
    switch (db_register_user(s->db, f[1], f[2])) {
    case DB_OK:
        log_msg("Client %d registered new user '%s'", s->client_id, f[1]);
        sb_appendf(r, "OK|Account created. You can log in now.\n");
        break;
    case DB_EXISTS: reply_err(r, "That username is already taken."); break;
    default:        reply_err(r, "Server error while registering."); break;
    }
}

static void h_login(Session *s, char **f, StrBuf *r)
{
    User u;
    if (s->logged_in) { reply_err(r, "Already logged in. Logout first."); return; }
    if (!is_valid_username(f[1]) || !is_clean_text(f[2], 1, PASSWORD_MAX)) {
        reply_err(r, "Invalid username or password.");
        return;
    }
    if (db_authenticate(s->db, f[1], f[2], &u) != DB_OK) {
        log_msg("Client %d failed login attempt for '%s'", s->client_id, f[1]);
        reply_err(r, "Invalid username or password.");
        return;
    }
    s->user = u;
    s->logged_in = 1;
    session_clear_cart(s);
    log_msg("Client %d logged in as '%s'%s", s->client_id, u.username, u.is_admin ? " (administrator)" : "");
    sb_appendf(r, "OK|%s|%s\n", u.is_admin ? "admin" : "customer", u.username);
}

static void h_logout(Session *s, char **f, StrBuf *r)
{
    (void)f;
    log_msg("Client %d logged out ('%s')", s->client_id, s->user.username);
    s->logged_in = 0;
    memset(&s->user, 0, sizeof s->user);
    session_clear_cart(s);
    sb_appendf(r, "OK|Logged out.\n");
}

/* ------------------------------------------------------------ browsing */

static void h_view_products(Session *s, char **f, StrBuf *r)
{
    Product *p; int n;
    (void)f;
    if (db_list_products(s->db, NULL, &p, &n) != DB_OK) { reply_err(r, "Could not read products."); return; }
    log_msg("Client %d requested product list", s->client_id);
    send_product_rows(r, p, n);
    free(p);
}

static void h_search(Session *s, char **f, StrBuf *r)
{
    Product *p; int n;
    if (!is_clean_text(f[1], 1, SEARCH_MAX)) { reply_err(r, "Search text must be 1-50 plain characters."); return; }
    if (db_list_products(s->db, f[1], &p, &n) != DB_OK) { reply_err(r, "Search failed."); return; }
    log_msg("Client %d searched for '%s' (%d found)", s->client_id, f[1], n);
    send_product_rows(r, p, n);
    free(p);
}

/* ------------------------------------------------------------ cart (private to this session) */

static void h_add_to_cart(Session *s, char **f, StrBuf *r)
{
    long id, qty;
    Product p;
    int idx, have;
    char msg[160];

    if (!parse_long(f[1], 1, 2000000000L, &id)) { reply_err(r, "Invalid product ID."); return; }
    if (!parse_long(f[2], 1, MAX_QTY_PER_LINE, &qty)) { reply_err(r, "Quantity must be a number from 1 to 1000."); return; }
    if (db_get_product(s->db, id, &p) != DB_OK) { reply_err(r, "No product with that ID."); return; }

    idx = cart_find(s, id);
    have = idx >= 0 ? s->cart[idx].quantity : 0;
    if (p.stock < have + qty) {
        snprintf(msg, sizeof msg, "Only %ld of '%s' in stock (you already have %d in your cart).", p.stock, p.name, have);
        reply_err(r, msg);
        return;
    }
    if (idx >= 0) {
        s->cart[idx].quantity += (int)qty;
    } else {
        if (s->cart_len == s->cart_cap) {
            int newcap = s->cart_cap ? s->cart_cap * 2 : 8;
            CartLine *bigger = realloc(s->cart, (size_t)newcap * sizeof *bigger);
            if (!bigger) { reply_err(r, "Server out of memory."); return; }
            s->cart = bigger;
            s->cart_cap = newcap;
        }
        s->cart[s->cart_len].product_id = id;
        s->cart[s->cart_len].quantity = (int)qty;
        s->cart_len++;
    }
    log_msg("Client %d added product to cart (%s x%ld)", s->client_id, p.name, qty);
    sb_appendf(r, "OK|Added %ld x %s to your cart.\n", qty, p.name);
}

static void h_view_cart(Session *s, char **f, StrBuf *r)
{
    StrBuf rows;
    long long total = 0;
    int i = 0;
    (void)f;

    sb_init(&rows);
    while (i < s->cart_len) {
        Product p;
        DbStatus st = db_get_product(s->db, s->cart[i].product_id, &p);
        if (st == DB_NOT_FOUND) { cart_remove_at(s, i); continue; }   /* admin deleted it meanwhile */
        if (st != DB_OK) { sb_free(&rows); reply_err(r, "Could not read cart."); return; }
        sb_appendf(&rows, "%ld|%s|%lld|%d|%lld\n", p.id, p.name, p.price_cents,
                   s->cart[i].quantity, p.price_cents * s->cart[i].quantity);
        total += p.price_cents * s->cart[i].quantity;
        i++;
    }
    log_msg("Client %d viewed cart", s->client_id);
    sb_appendf(r, "OK|%lld|%d\n", total, s->cart_len);
    if (rows.data) sb_appendf(r, "%s", rows.data);
    sb_free(&rows);
}

static void h_remove_from_cart(Session *s, char **f, StrBuf *r)
{
    long id;
    int idx;
    if (!parse_long(f[1], 1, 2000000000L, &id)) { reply_err(r, "Invalid product ID."); return; }
    idx = cart_find(s, id);
    if (idx < 0) { reply_err(r, "That product is not in your cart."); return; }
    cart_remove_at(s, idx);
    log_msg("Client %d removed product from cart", s->client_id);
    sb_appendf(r, "OK|Removed from your cart.\n");
}

/* ------------------------------------------------------------ orders */

static void h_place_order(Session *s, char **f, StrBuf *r)
{
    long order_id = 0;
    long long total = 0;
    char err[200];
    DbStatus st;
    (void)f;

    if (s->cart_len == 0) { reply_err(r, "Your cart is empty."); return; }
    /* The mutex + transaction that prevent overselling are inside db_place_order(). */
    st = db_place_order(s->db, s->user.id, s->cart, s->cart_len, &order_id, &total, err, sizeof err);
    if (st != DB_OK) {
        log_msg("Client %d order rejected: %s", s->client_id, err);
        reply_err(r, err);
        return;
    }
    session_clear_cart(s);
    log_msg("Client %d placed order #%ld successfully", s->client_id, order_id);
    log_msg("Inventory updated");
    sb_appendf(r, "OK|%ld|%lld|CONFIRMED\n", order_id, total);
}

static void h_view_orders(Session *s, char **f, StrBuf *r)
{
    Order *o; int n, i, j;
    (void)f;
    /* the query is filtered by s->user.id: a user can only ever see their own orders */
    if (db_list_orders(s->db, s->user.id, &o, &n) != DB_OK) { reply_err(r, "Could not read orders."); return; }
    log_msg("Client %d viewed order history", s->client_id);
    sb_appendf(r, "OK|%d\n", n);
    for (i = 0; i < n; i++) {
        sb_appendf(r, "ORDER|%ld|%s|%s|%lld\n", o[i].id, o[i].created_at, o[i].status, o[i].total_cents);
        for (j = 0; j < o[i].n_items; j++)
            sb_appendf(r, "ITEM|%ld|%s|%lld|%d\n", o[i].items[j].product_id, o[i].items[j].name,
                       o[i].items[j].unit_price_cents, o[i].items[j].quantity);
    }
    db_free_orders(o, n);
}

/* ------------------------------------------------------------ administrator */

static int valid_product_text(const char *name, const char *desc)
{
    return is_clean_text(name, 1, PRODUCT_NAME_MAX) && name[strspn(name, " ")] != '\0'
        && is_clean_text(desc, 0, PRODUCT_DESC_MAX);
}

static void h_admin_add(Session *s, char **f, StrBuf *r)
{
    long long price; long stock, id;
    if (!valid_product_text(f[1], f[2])) { reply_err(r, "Invalid name (1-60) or description (max 200)."); return; }
    if (!parse_cents(f[3], &price)) { reply_err(r, "Invalid price."); return; }
    if (!parse_long(f[4], 0, MAX_STOCK, &stock)) { reply_err(r, "Stock must be 0 to 1000000."); return; }
    if (db_add_product(s->db, f[1], f[2], price, stock, &id) != DB_OK) { reply_err(r, "Could not add product."); return; }
    log_msg("Client %d (admin) added product #%ld '%s'", s->client_id, id, f[1]);
    log_msg("Inventory updated");
    sb_appendf(r, "OK|%ld\n", id);
}

static void h_admin_update(Session *s, char **f, StrBuf *r)
{
    long long price; long id;
    if (!parse_long(f[1], 1, 2000000000L, &id)) { reply_err(r, "Invalid product ID."); return; }
    if (!valid_product_text(f[2], f[3])) { reply_err(r, "Invalid name (1-60) or description (max 200)."); return; }
    if (!parse_cents(f[4], &price)) { reply_err(r, "Invalid price."); return; }
    switch (db_update_product(s->db, id, f[2], f[3], price)) {
    case DB_OK:
        log_msg("Client %d (admin) updated product #%ld", s->client_id, id);
        log_msg("Inventory updated");
        sb_appendf(r, "OK|Product updated.\n");
        break;
    case DB_NOT_FOUND: reply_err(r, "No product with that ID."); break;
    default:           reply_err(r, "Could not update product."); break;
    }
}

static void h_admin_stock(Session *s, char **f, StrBuf *r)
{
    long id, stock;
    if (!parse_long(f[1], 1, 2000000000L, &id)) { reply_err(r, "Invalid product ID."); return; }
    if (!parse_long(f[2], 0, MAX_STOCK, &stock)) { reply_err(r, "Stock must be 0 to 1000000."); return; }
    switch (db_update_stock(s->db, id, stock)) {
    case DB_OK:
        log_msg("Client %d (admin) set stock of product #%ld to %ld", s->client_id, id, stock);
        log_msg("Inventory updated");
        sb_appendf(r, "OK|Stock updated.\n");
        break;
    case DB_NOT_FOUND: reply_err(r, "No product with that ID."); break;
    default:           reply_err(r, "Could not update stock."); break;
    }
}

static void h_admin_delete(Session *s, char **f, StrBuf *r)
{
    long id;
    if (!parse_long(f[1], 1, 2000000000L, &id)) { reply_err(r, "Invalid product ID."); return; }
    switch (db_delete_product(s->db, id)) {
    case DB_OK:
        log_msg("Client %d (admin) deleted product #%ld", s->client_id, id);
        log_msg("Inventory updated");
        sb_appendf(r, "OK|Product deleted.\n");
        break;
    case DB_NOT_FOUND: reply_err(r, "No product with that ID."); break;
    default:           reply_err(r, "Could not delete product."); break;
    }
}

/* ------------------------------------------------------------ dispatch table */

typedef struct {
    const char *op;
    int         nargs;      /* number of fields after the operation name */
    Access      access;
    void      (*fn)(Session *, char **, StrBuf *);
} Operation;

static const Operation operations[] = {
    { OP_REGISTER,             2, ACCESS_ANYONE,    h_register },
    { OP_LOGIN,                2, ACCESS_ANYONE,    h_login },
    { OP_LOGOUT,               0, ACCESS_LOGGED_IN, h_logout },
    { OP_VIEW_PRODUCTS,        0, ACCESS_LOGGED_IN, h_view_products },
    { OP_SEARCH_PRODUCT,       1, ACCESS_LOGGED_IN, h_search },
    { OP_ADD_TO_CART,          2, ACCESS_CUSTOMER,  h_add_to_cart },
    { OP_VIEW_CART,            0, ACCESS_CUSTOMER,  h_view_cart },
    { OP_REMOVE_FROM_CART,     1, ACCESS_CUSTOMER,  h_remove_from_cart },
    { OP_PLACE_ORDER,          0, ACCESS_CUSTOMER,  h_place_order },
    { OP_VIEW_ORDERS,          0, ACCESS_CUSTOMER,  h_view_orders },
    { OP_ADMIN_ADD_PRODUCT,    4, ACCESS_ADMIN,     h_admin_add },
    { OP_ADMIN_UPDATE_PRODUCT, 4, ACCESS_ADMIN,     h_admin_update },
    { OP_ADMIN_UPDATE_STOCK,   2, ACCESS_ADMIN,     h_admin_stock },
    { OP_ADMIN_DELETE_PRODUCT, 1, ACCESS_ADMIN,     h_admin_delete },
};

void handle_request(Session *s, char *payload, StrBuf *resp)
{
    char *f[MAX_FIELDS];
    int n, i;

    n = split_fields(payload, f, MAX_FIELDS);
    if (n < 1) { reply_err(resp, "Malformed request."); return; }

    for (i = 0; i < (int)(sizeof operations / sizeof operations[0]); i++) {
        const Operation *op = &operations[i];
        if (strcmp(f[0], op->op) != 0) continue;

        if (n != op->nargs + 1) { reply_err(resp, "Wrong number of fields for this operation."); return; }
        if (op->access != ACCESS_ANYONE && !s->logged_in) { reply_err(resp, "Please log in first."); return; }
        if (op->access == ACCESS_ADMIN && !s->user.is_admin) {
            log_msg("Client %d (%s) tried an admin operation: denied", s->client_id, who(s));
            reply_err(resp, "Administrator access required.");
            return;
        }
        if (op->access == ACCESS_CUSTOMER && s->user.is_admin) {
            reply_err(resp, "Administrators do not shop. Use a customer account.");
            return;
        }
        op->fn(s, f, resp);
        return;
    }
    reply_err(resp, "Unknown operation.");
}
