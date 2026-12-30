#include "db_pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apue.h"

static int exec_sql(sqlite3 *db, const char *sql)
{
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[db] sqlite error: %s\n", err ? err : sqlite3_errmsg(db));
        sqlite3_free(err);
    }
    return rc;
}

static void open_pragmas(sqlite3 *db)
{
    sqlite3_busy_timeout(db, 5000);
    exec_sql(db, "PRAGMA journal_mode=WAL;");
    exec_sql(db, "PRAGMA synchronous=NORMAL;");
    exec_sql(db, "PRAGMA foreign_keys=ON;");
}

int db_init_schema(const char *path)
{
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                      SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
        fprintf(stderr, "[db] cannot open %s: %s\n", path,
                db ? sqlite3_errmsg(db) : "unknown");
        if (db)
            sqlite3_close(db);
        return -1;
    }
    open_pragmas(db);
    int rc = exec_sql(db,
        "CREATE TABLE IF NOT EXISTS messages ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " room INTEGER NOT NULL,"
        " nick TEXT NOT NULL,"
        " text TEXT NOT NULL,"
        " ts INTEGER NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_messages_room_id ON messages(room, id);");
    sqlite3_close(db);
    return rc == SQLITE_OK ? 0 : -1;
}

static sqlite3 *open_one(const char *path)
{
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                      SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
        fprintf(stderr, "[db] open failed: %s\n", db ? sqlite3_errmsg(db) : "unknown");
        if (db)
            sqlite3_close(db);
        return NULL;
    }
    open_pragmas(db);
    return db;
}

int db_pool_init(DbPool *pool, const char *path, int n)
{
    if (n <= 0 || n > MAX_DB_CONNS)
        return -1;
    memset(pool, 0, sizeof(*pool));
    snprintf(pool->path, sizeof(pool->path), "%s", path);
    if (pthread_mutex_init(&pool->mutex, NULL) != 0)
        return -1;
    if (pthread_cond_init(&pool->cond, NULL) != 0) {
        pthread_mutex_destroy(&pool->mutex);
        return -1;
    }
    pool->n = n;
    for (int i = 0; i < n; i++) {
        pool->conns[i] = open_one(path);
        if (pool->conns[i] == NULL) {
            for (int j = 0; j < i; j++)
                sqlite3_close(pool->conns[j]);
            pthread_cond_destroy(&pool->cond);
            pthread_mutex_destroy(&pool->mutex);
            return -1;
        }
        pool->in_use[i] = 0;
    }
    return 0;
}

sqlite3 *db_pool_acquire(DbPool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    for (;;) {
        if (pool->shutdown) {
            pthread_mutex_unlock(&pool->mutex);
            return NULL;
        }
        for (int i = 0; i < pool->n; i++) {
            if (!pool->in_use[i]) {
                pool->in_use[i] = 1;
                sqlite3 *db = pool->conns[i];
                pthread_mutex_unlock(&pool->mutex);
                return db;
            }
        }
        pthread_cond_wait(&pool->cond, &pool->mutex);
    }
}

void db_pool_release(DbPool *pool, sqlite3 *db)
{
    pthread_mutex_lock(&pool->mutex);
    for (int i = 0; i < pool->n; i++) {
        if (pool->conns[i] == db) {
            pool->in_use[i] = 0;
            pthread_cond_signal(&pool->cond);
            break;
        }
    }
    pthread_mutex_unlock(&pool->mutex);
}

void db_pool_stats(DbPool *pool, int *used, int *total)
{
    int count = 0;
    pthread_mutex_lock(&pool->mutex);
    for (int i = 0; i < pool->n; i++)
        count += pool->in_use[i];
    if (used)
        *used = count;
    if (total)
        *total = pool->n;
    pthread_mutex_unlock(&pool->mutex);
}

void db_pool_destroy(DbPool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    pool->shutdown = 1;
    pthread_cond_broadcast(&pool->cond);
    while (1) {
        int used = 0;
        for (int i = 0; i < pool->n; i++)
            used += pool->in_use[i];
        if (used == 0)
            break;
        pthread_cond_wait(&pool->cond, &pool->mutex);
    }
    pthread_mutex_unlock(&pool->mutex);
    for (int i = 0; i < pool->n; i++) {
        if (pool->conns[i])
            sqlite3_close(pool->conns[i]);
    }
    pthread_cond_destroy(&pool->cond);
    pthread_mutex_destroy(&pool->mutex);
}

int db_insert_message(sqlite3 *db, int room, const char *nick,
                      const char *text, time_t ts)
{
    sqlite3_stmt *stmt = NULL;
    const char *sql = "INSERT INTO messages(room, nick, text, ts) VALUES(?,?,?,?);";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int(stmt, 1, room);
    sqlite3_bind_text(stmt, 2, nick, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, text, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)ts);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        fprintf(stderr, "[db] insert failed: %s\n", sqlite3_errmsg(db));
        return -1;
    }
    return 0;
}
