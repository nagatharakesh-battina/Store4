/* database.h - SQLite storage for users, products, orders.
 *
 * Threading model: every client thread opens its OWN sqlite3 connection
 * (db_open).  SQLite runs in WAL mode, so many threads can read at the same
 * time while one writes.  On top of that, writers take a pthread mutex so
 * that "check stock, then decrement stock" can never interleave.
 */
#ifndef DATABASE_H
#define DATABASE_H

#include <sqlite3.h>
#include "common.h"

typedef enum {
    DB_OK = 0,
    DB_ERROR = -1,
    DB_NOT_FOUND = -2,
    DB_EXISTS = -3,
    DB_BAD_CREDENTIALS = -4,
    DB_INSUFFICIENT_STOCK = -5
} DbStatus;

typedef struct {
    long      id;
    char      name[PRODUCT_NAME_MAX + 1];
    char      description[PRODUCT_DESC_MAX + 1];
    long long price_cents;
    long      stock;
} Product;

typedef struct {
    long id;
    char username[USERNAME_MAX + 1];
    int  is_admin;
} User;

typedef struct { long product_id; int quantity; } CartLine;

typedef struct {
    long      product_id;
    char      name[PRODUCT_NAME_MAX + 1];
    long long unit_price_cents;
    int       quantity;
} OrderItem;

typedef struct {
    long       id;
    char       created_at[24];
    char       status[16];
    long long  total_cents;
    OrderItem *items;
    int        n_items;
} Order;

/* setup: create tables, enable WAL, seed the default admin account */
int  db_init(const char *path, const char *admin_user, const char *admin_pass);
sqlite3 *db_open(const char *path);          /* one per thread */
void db_close(sqlite3 *db);

/* users */
DbStatus db_register_user(sqlite3 *db, const char *username, const char *password);
DbStatus db_authenticate(sqlite3 *db, const char *username, const char *password, User *out);

/* products (reads take no app lock; writes lock the inventory mutex) */
DbStatus db_get_product(sqlite3 *db, long id, Product *out);
DbStatus db_list_products(sqlite3 *db, const char *keyword, Product **out, int *count);
DbStatus db_add_product(sqlite3 *db, const char *name, const char *desc,
                        long long price_cents, long stock, long *new_id);
DbStatus db_update_product(sqlite3 *db, long id, const char *name, const char *desc,
                           long long price_cents);
DbStatus db_update_stock(sqlite3 *db, long id, long stock);
DbStatus db_delete_product(sqlite3 *db, long id);

/* orders */
DbStatus db_place_order(sqlite3 *db, long user_id, const CartLine *lines, int n_lines,
                        long *order_id, long long *total_cents,
                        char *err, size_t err_size);
DbStatus db_list_orders(sqlite3 *db, long user_id, Order **out, int *count);
void     db_free_orders(Order *orders, int count);

#endif
