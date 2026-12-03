/* database.c - SQLite backend.
 *
 * Locks (all defined here so no caller can forget to take them):
 *   users_mutex      - serialises registration (unique-username check + insert)
 *   inventory_mutex  - serialises every change to products / stock and the
 *                      whole checkout, so two buyers can never both take
 *                      the last unit.
 * Reads (view / search / history) take no mutex: SQLite WAL mode gives each
 * reader a consistent snapshot without blocking writers or other readers.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <crypt.h>
#include "database.h"

static pthread_mutex_t users_mutex     = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t inventory_mutex = PTHREAD_MUTEX_INITIALIZER;

#define BUSY_TIMEOUT_MS 5000

/* ------------------------------------------------------------ helpers */

static int exec_sql(sqlite3 *db, const char *sql)
{
    char *msg = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &msg) != SQLITE_OK) {
        fprintf(stderr, "[DB] SQL error: %s\n", msg ? msg : "?");
        sqlite3_free(msg);
        return -1;
    }
    return 0;
}

static void copy_text(char *dst, size_t size, const unsigned char *src)
{
    snprintf(dst, size, "%s", src ? (const char *)src : "");
}

/* ---- password hashing: salted SHA-512 via crypt_r (thread-safe) ---- */

static int make_hash(const char *password, char *out, size_t out_size)
{
    static const char alphabet[] =
        "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    unsigned char rnd[16];
    char salt[3 + 16 + 2];
    struct crypt_data *cd;
    char *h;
    FILE *f = fopen("/dev/urandom", "rb");
    int i, ok = -1;

    if (!f || fread(rnd, 1, sizeof rnd, f) != sizeof rnd) { if (f) fclose(f); return -1; }
    fclose(f);
    strcpy(salt, "$6$");
    for (i = 0; i < 16; i++) salt[3 + i] = alphabet[rnd[i] % 64];
    salt[19] = '$';
    salt[20] = '\0';

    cd = calloc(1, sizeof *cd);
    if (!cd) return -1;
    h = crypt_r(password, salt, cd);
    if (h && h[0] != '*' && strlen(h) < out_size) { strcpy(out, h); ok = 0; }
    free(cd);
    return ok;
}

static int check_hash(const char *password, const char *stored)
{
    struct crypt_data *cd = calloc(1, sizeof *cd);
    char *h;
    int ok;
    if (!cd) return 0;
    h = crypt_r(password, stored, cd);
    ok = (h && strcmp(h, stored) == 0);
    free(cd);
    return ok;
}

/* ------------------------------------------------------------ setup */

sqlite3 *db_open(const char *path)
{
    sqlite3 *db;
    if (sqlite3_open(path, &db) != SQLITE_OK) {
        fprintf(stderr, "[DB] cannot open %s: %s\n", path, sqlite3_errmsg(db));
        sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, BUSY_TIMEOUT_MS);   /* wait instead of failing if another writer is active */
    return db;
}

void db_close(sqlite3 *db) { if (db) sqlite3_close(db); }

int db_init(const char *path, const char *admin_user, const char *admin_pass)
{
    static const char *schema =
        "CREATE TABLE IF NOT EXISTS users ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  username TEXT NOT NULL UNIQUE,"
        "  password_hash TEXT NOT NULL,"
        "  role TEXT NOT NULL DEFAULT 'customer',"
        "  created_at TEXT NOT NULL DEFAULT (datetime('now','localtime')));"
        "CREATE TABLE IF NOT EXISTS products ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name TEXT NOT NULL,"
        "  description TEXT NOT NULL DEFAULT '',"
        "  price_cents INTEGER NOT NULL CHECK (price_cents >= 0),"
        "  stock INTEGER NOT NULL CHECK (stock >= 0));"
        "CREATE TABLE IF NOT EXISTS orders ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  user_id INTEGER NOT NULL REFERENCES users(id),"
        "  total_cents INTEGER NOT NULL,"
        "  status TEXT NOT NULL,"
        "  created_at TEXT NOT NULL DEFAULT (datetime('now','localtime')));"
        "CREATE TABLE IF NOT EXISTS order_items ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  order_id INTEGER NOT NULL REFERENCES orders(id),"
        "  product_id INTEGER NOT NULL,"
        "  product_name TEXT NOT NULL,"          /* snapshot: survives product deletion */
        "  unit_price_cents INTEGER NOT NULL,"
        "  quantity INTEGER NOT NULL CHECK (quantity > 0));"
        "CREATE INDEX IF NOT EXISTS idx_orders_user ON orders(user_id);"
        "CREATE INDEX IF NOT EXISTS idx_items_order ON order_items(order_id);";
    sqlite3 *db = db_open(path);
    sqlite3_stmt *st;
    int has_admin = 0;

    if (!db) return -1;
    if (exec_sql(db, "PRAGMA journal_mode=WAL;") < 0 || exec_sql(db, schema) < 0) {
        db_close(db);
        return -1;
    }

    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE role='admin' LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        has_admin = (sqlite3_step(st) == SQLITE_ROW);
        sqlite3_finalize(st);
    }
    if (!has_admin) {
        char hash[256];
        if (make_hash(admin_pass, hash, sizeof hash) < 0) { db_close(db); return -1; }
        if (sqlite3_prepare_v2(db, "INSERT INTO users(username,password_hash,role) VALUES(?,?,'admin')",
                               -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, admin_user, -1, SQLITE_STATIC);
            sqlite3_bind_text(st, 2, hash, -1, SQLITE_STATIC);
            sqlite3_step(st);
            sqlite3_finalize(st);
            fprintf(stderr, "[DB] created default admin account '%s'\n", admin_user);
        }
    }
    db_close(db);
    return 0;
}

/* ------------------------------------------------------------ users */

DbStatus db_register_user(sqlite3 *db, const char *username, const char *password)
{
    sqlite3_stmt *st;
    char hash[256];
    DbStatus result = DB_ERROR;
    int rc;

    if (make_hash(password, hash, sizeof hash) < 0) return DB_ERROR;

    pthread_mutex_lock(&users_mutex);            /* one registration at a time */
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM users WHERE username=? COLLATE NOCASE",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, username, -1, SQLITE_STATIC);
        rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc == SQLITE_ROW) { result = DB_EXISTS; goto done; }
    }
    if (sqlite3_prepare_v2(db, "INSERT INTO users(username,password_hash,role) VALUES(?,?,'customer')",
                           -1, &st, NULL) != SQLITE_OK) goto done;
    sqlite3_bind_text(st, 1, username, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, hash, -1, SQLITE_STATIC);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    result = (rc == SQLITE_DONE) ? DB_OK : (rc == SQLITE_CONSTRAINT ? DB_EXISTS : DB_ERROR);
done:
    pthread_mutex_unlock(&users_mutex);
    return result;
}

DbStatus db_authenticate(sqlite3 *db, const char *username, const char *password, User *out)
{
    sqlite3_stmt *st;
    DbStatus result = DB_BAD_CREDENTIALS;

    if (sqlite3_prepare_v2(db, "SELECT id, username, password_hash, role FROM users WHERE username=? COLLATE NOCASE",
                           -1, &st, NULL) != SQLITE_OK) return DB_ERROR;
    sqlite3_bind_text(st, 1, username, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW &&
        check_hash(password, (const char *)sqlite3_column_text(st, 2))) {
        out->id = (long)sqlite3_column_int64(st, 0);
        copy_text(out->username, sizeof out->username, sqlite3_column_text(st, 1));
        out->is_admin = strcmp((const char *)sqlite3_column_text(st, 3), "admin") == 0;
        result = DB_OK;
    }
    sqlite3_finalize(st);
    return result;
}

/* ------------------------------------------------------------ products */

static void read_product(sqlite3_stmt *st, Product *p)
{
    p->id = (long)sqlite3_column_int64(st, 0);
    copy_text(p->name, sizeof p->name, sqlite3_column_text(st, 1));
    copy_text(p->description, sizeof p->description, sqlite3_column_text(st, 2));
    p->price_cents = sqlite3_column_int64(st, 3);
    p->stock = (long)sqlite3_column_int64(st, 4);
}

DbStatus db_get_product(sqlite3 *db, long id, Product *out)
{
    sqlite3_stmt *st;
    DbStatus r = DB_NOT_FOUND;
    if (sqlite3_prepare_v2(db, "SELECT id,name,description,price_cents,stock FROM products WHERE id=?",
                           -1, &st, NULL) != SQLITE_OK) return DB_ERROR;
    sqlite3_bind_int64(st, 1, id);
    if (sqlite3_step(st) == SQLITE_ROW) { read_product(st, out); r = DB_OK; }
    sqlite3_finalize(st);
    return r;
}

DbStatus db_list_products(sqlite3 *db, const char *keyword, Product **out, int *count)
{
    sqlite3_stmt *st;
    Product *arr = NULL;
    int n = 0, cap = 0, rc;
    char pattern[SEARCH_MAX * 2 + 8];

    *out = NULL; *count = 0;
    if (keyword && *keyword) {
        /* escape LIKE wildcards so "100%" searches for a literal percent */
        char *d = pattern;
        *d++ = '%';
        for (; *keyword && d < pattern + sizeof pattern - 4; keyword++) {
            if (*keyword == '%' || *keyword == '_' || *keyword == '\\') *d++ = '\\';
            *d++ = *keyword;
        }
        *d++ = '%'; *d = '\0';
        if (sqlite3_prepare_v2(db,
            "SELECT id,name,description,price_cents,stock FROM products "
            "WHERE name LIKE ?1 ESCAPE '\\' OR description LIKE ?1 ESCAPE '\\' ORDER BY id",
            -1, &st, NULL) != SQLITE_OK) return DB_ERROR;
        sqlite3_bind_text(st, 1, pattern, -1, SQLITE_STATIC);
    } else {
        if (sqlite3_prepare_v2(db, "SELECT id,name,description,price_cents,stock FROM products ORDER BY id",
                               -1, &st, NULL) != SQLITE_OK) return DB_ERROR;
    }
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        if (n == cap) {
            Product *bigger;
            cap = cap ? cap * 2 : 16;
            bigger = realloc(arr, (size_t)cap * sizeof *arr);
            if (!bigger) { free(arr); sqlite3_finalize(st); return DB_ERROR; }
            arr = bigger;
        }
        read_product(st, &arr[n++]);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { free(arr); return DB_ERROR; }
    *out = arr; *count = n;
    return DB_OK;
}

DbStatus db_add_product(sqlite3 *db, const char *name, const char *desc,
                        long long price_cents, long stock, long *new_id)
{
    sqlite3_stmt *st;
    DbStatus r = DB_ERROR;

    pthread_mutex_lock(&inventory_mutex);
    if (sqlite3_prepare_v2(db, "INSERT INTO products(name,description,price_cents,stock) VALUES(?,?,?,?)",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, desc, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, price_cents);
        sqlite3_bind_int64(st, 4, stock);
        if (sqlite3_step(st) == SQLITE_DONE) {      /* committed to disk immediately (autocommit) */
            *new_id = (long)sqlite3_last_insert_rowid(db);
            r = DB_OK;
        }
        sqlite3_finalize(st);
    }
    pthread_mutex_unlock(&inventory_mutex);
    return r;
}

static DbStatus run_update(sqlite3 *db, sqlite3_stmt *st)
{
    DbStatus r = (sqlite3_step(st) == SQLITE_DONE) ? DB_OK : DB_ERROR;
    if (r == DB_OK && sqlite3_changes(db) == 0) r = DB_NOT_FOUND;
    sqlite3_finalize(st);
    return r;
}

DbStatus db_update_product(sqlite3 *db, long id, const char *name, const char *desc,
                           long long price_cents)
{
    sqlite3_stmt *st;
    DbStatus r = DB_ERROR;
    pthread_mutex_lock(&inventory_mutex);
    if (sqlite3_prepare_v2(db, "UPDATE products SET name=?, description=?, price_cents=? WHERE id=?",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, desc, -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 3, price_cents);
        sqlite3_bind_int64(st, 4, id);
        r = run_update(db, st);
    }
    pthread_mutex_unlock(&inventory_mutex);
    return r;
}

DbStatus db_update_stock(sqlite3 *db, long id, long stock)
{
    sqlite3_stmt *st;
    DbStatus r = DB_ERROR;
    pthread_mutex_lock(&inventory_mutex);
    if (sqlite3_prepare_v2(db, "UPDATE products SET stock=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, stock);
        sqlite3_bind_int64(st, 2, id);
        r = run_update(db, st);
    }
    pthread_mutex_unlock(&inventory_mutex);
    return r;
}

DbStatus db_delete_product(sqlite3 *db, long id)
{
    sqlite3_stmt *st;
    DbStatus r = DB_ERROR;
    pthread_mutex_lock(&inventory_mutex);
    if (sqlite3_prepare_v2(db, "DELETE FROM products WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, id);
        r = run_update(db, st);
    }
    pthread_mutex_unlock(&inventory_mutex);
    return r;
}

/* ------------------------------------------------------------ orders */

/*
 * Checkout.  The whole thing happens while holding inventory_mutex AND inside
 * one SQLite write transaction:
 *     pass 1: for every cart line, re-read stock from the database and verify
 *     pass 2: only if ALL lines are fine, subtract stock and record the order
 * Either everything is saved or nothing is (ROLLBACK).  Because the mutex is
 * held from the first stock check until COMMIT, two clients buying the last
 * unit are processed strictly one after the other: the second one sees stock 0.
 */
DbStatus db_place_order(sqlite3 *db, long user_id, const CartLine *lines, int n_lines,
                        long *order_id, long long *total_cents,
                        char *err, size_t err_size)
{
    DbStatus result = DB_ERROR;
    char (*names)[PRODUCT_NAME_MAX + 1] = NULL;
    long long *prices = NULL;
    long long total = 0;
    sqlite3_stmt *st;
    int i, in_txn = 0;

    if (n_lines <= 0) { snprintf(err, err_size, "Your cart is empty."); return DB_ERROR; }
    names  = calloc((size_t)n_lines, sizeof *names);
    prices = calloc((size_t)n_lines, sizeof *prices);
    if (!names || !prices) { snprintf(err, err_size, "Out of memory."); goto out; }

    pthread_mutex_lock(&inventory_mutex);
    snprintf(err, err_size, "Database error.");

    if (exec_sql(db, "BEGIN IMMEDIATE") < 0) goto unlock;   /* take SQLite's write lock too */
    in_txn = 1;

    /* pass 1: validate every line against the CURRENT stock */
    for (i = 0; i < n_lines; i++) {
        Product p;
        DbStatus s = db_get_product(db, lines[i].product_id, &p);
        if (s == DB_NOT_FOUND) {
            snprintf(err, err_size, "Product #%ld is no longer available.", lines[i].product_id);
            result = DB_NOT_FOUND;
            goto rollback;
        }
        if (s != DB_OK) goto rollback;
        if (p.stock < lines[i].quantity) {
            snprintf(err, err_size, "Insufficient stock for '%s' (you want %d, only %ld left).",
                     p.name, lines[i].quantity, p.stock);
            result = DB_INSUFFICIENT_STOCK;
            goto rollback;
        }
        snprintf(names[i], sizeof names[i], "%s", p.name);
        prices[i] = p.price_cents;
        total += p.price_cents * lines[i].quantity;
    }

    /* pass 2: create the order, record items, subtract stock */
    if (sqlite3_prepare_v2(db, "INSERT INTO orders(user_id,total_cents,status) VALUES(?,?,'CONFIRMED')",
                           -1, &st, NULL) != SQLITE_OK) goto rollback;
    sqlite3_bind_int64(st, 1, user_id);
    sqlite3_bind_int64(st, 2, total);
    if (sqlite3_step(st) != SQLITE_DONE) { sqlite3_finalize(st); goto rollback; }
    sqlite3_finalize(st);
    *order_id = (long)sqlite3_last_insert_rowid(db);

    for (i = 0; i < n_lines; i++) {
        if (sqlite3_prepare_v2(db,
            "INSERT INTO order_items(order_id,product_id,product_name,unit_price_cents,quantity) VALUES(?,?,?,?,?)",
            -1, &st, NULL) != SQLITE_OK) goto rollback;
        sqlite3_bind_int64(st, 1, *order_id);
        sqlite3_bind_int64(st, 2, lines[i].product_id);
        sqlite3_bind_text(st, 3, names[i], -1, SQLITE_STATIC);
        sqlite3_bind_int64(st, 4, prices[i]);
        sqlite3_bind_int(st, 5, lines[i].quantity);
        if (sqlite3_step(st) != SQLITE_DONE) { sqlite3_finalize(st); goto rollback; }
        sqlite3_finalize(st);

        /* "AND stock >= ?" is a second safety net: it can never go negative */
        if (sqlite3_prepare_v2(db, "UPDATE products SET stock = stock - ? WHERE id=? AND stock >= ?",
                               -1, &st, NULL) != SQLITE_OK) goto rollback;
        sqlite3_bind_int(st, 1, lines[i].quantity);
        sqlite3_bind_int64(st, 2, lines[i].product_id);
        sqlite3_bind_int(st, 3, lines[i].quantity);
        if (sqlite3_step(st) != SQLITE_DONE || sqlite3_changes(db) != 1) {
            sqlite3_finalize(st);
            snprintf(err, err_size, "Stock changed while ordering. Please try again.");
            result = DB_INSUFFICIENT_STOCK;
            goto rollback;
        }
        sqlite3_finalize(st);
    }

    if (exec_sql(db, "COMMIT") < 0) goto rollback;
    in_txn = 0;
    *total_cents = total;
    result = DB_OK;
    goto unlock;

rollback:
    if (in_txn) exec_sql(db, "ROLLBACK");
unlock:
    pthread_mutex_unlock(&inventory_mutex);
out:
    free(names);
    free(prices);
    return result;
}

DbStatus db_list_orders(sqlite3 *db, long user_id, Order **out, int *count)
{
    sqlite3_stmt *st, *it;
    Order *arr = NULL;
    int n = 0, cap = 0, rc, i;

    *out = NULL; *count = 0;
    if (sqlite3_prepare_v2(db,
        "SELECT id, created_at, status, total_cents FROM orders WHERE user_id=? ORDER BY id DESC",
        -1, &st, NULL) != SQLITE_OK) return DB_ERROR;
    sqlite3_bind_int64(st, 1, user_id);

    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        Order *o;
        if (n == cap) {
            Order *bigger;
            cap = cap ? cap * 2 : 8;
            bigger = realloc(arr, (size_t)cap * sizeof *arr);
            if (!bigger) { rc = SQLITE_NOMEM; break; }
            arr = bigger;
        }
        o = &arr[n++];
        memset(o, 0, sizeof *o);
        o->id = (long)sqlite3_column_int64(st, 0);
        copy_text(o->created_at, sizeof o->created_at, sqlite3_column_text(st, 1));
        copy_text(o->status, sizeof o->status, sqlite3_column_text(st, 2));
        o->total_cents = sqlite3_column_int64(st, 3);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { db_free_orders(arr, n); return DB_ERROR; }

    for (i = 0; i < n; i++) {
        int icap = 0;
        if (sqlite3_prepare_v2(db,
            "SELECT product_id, product_name, unit_price_cents, quantity FROM order_items WHERE order_id=? ORDER BY id",
            -1, &it, NULL) != SQLITE_OK) { db_free_orders(arr, n); return DB_ERROR; }
        sqlite3_bind_int64(it, 1, arr[i].id);
        while (sqlite3_step(it) == SQLITE_ROW) {
            OrderItem *oi;
            if (arr[i].n_items == icap) {
                OrderItem *bigger;
                icap = icap ? icap * 2 : 4;
                bigger = realloc(arr[i].items, (size_t)icap * sizeof *bigger);
                if (!bigger) { sqlite3_finalize(it); db_free_orders(arr, n); return DB_ERROR; }
                arr[i].items = bigger;
            }
            oi = &arr[i].items[arr[i].n_items++];
            oi->product_id = (long)sqlite3_column_int64(it, 0);
            copy_text(oi->name, sizeof oi->name, sqlite3_column_text(it, 1));
            oi->unit_price_cents = sqlite3_column_int64(it, 2);
            oi->quantity = sqlite3_column_int(it, 3);
        }
        sqlite3_finalize(it);
    }
    *out = arr; *count = n;
    return DB_OK;
}

void db_free_orders(Order *orders, int count)
{
    int i;
    for (i = 0; i < count; i++) free(orders[i].items);
    free(orders);
}
