#ifndef THREAD_POOL_H
#define THREAD_POOL_H

#include <pthread.h>
#include <stdint.h>

#define MAX_THREADS 32

typedef struct Task {
    void (*fn)(void *);
    void *arg;
    struct Task *next;
} Task;

typedef struct ThreadPool {
    pthread_t threads[MAX_THREADS];
    int n;
    Task *head;
    Task *tail;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int stop;
    int active;
    uint64_t completed;
} ThreadPool;

int thread_pool_init(ThreadPool *pool, int n);
int thread_pool_submit(ThreadPool *pool, void (*fn)(void *), void *arg);
void thread_pool_stats(ThreadPool *pool, int *active, uint64_t *completed, int *n);
void thread_pool_destroy(ThreadPool *pool);

#endif
