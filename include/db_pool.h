#ifndef DB_POOL_H
#define DB_POOL_H

#include <pthread.h>
#include <sqlite3.h>
#include <time.h>

#define MAX_DB_CONNS 16

typedef struct DbPool {
    sqlite3 *conns[MAX_DB_CONNS];
    int in_use[MAX_DB_CONNS];
    int n;
    char path[512];
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int shutdown;
} DbPool;

int db_init_schema(const char *path);
int db_pool_init(DbPool *pool, const char *path, int n);
sqlite3 *db_pool_acquire(DbPool *pool);
void db_pool_release(DbPool *pool, sqlite3 *db);
void db_pool_stats(DbPool *pool, int *used, int *total);
void db_pool_destroy(DbPool *pool);
int db_insert_message(sqlite3 *db, int room, const char *nick, const char *text, time_t ts);

#endif
