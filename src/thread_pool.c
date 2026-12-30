#include "thread_pool.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "apue.h"

static void *tp_worker(void *arg)
{
    ThreadPool *pool = arg;

    for (;;) {
        pthread_mutex_lock(&pool->mutex);
        while (pool->head == NULL && !pool->stop)
            pthread_cond_wait(&pool->cond, &pool->mutex);
        if (pool->head == NULL && pool->stop) {
            pthread_mutex_unlock(&pool->mutex);
            break;
        }
        Task *task = pool->head;
        pool->head = task->next;
        if (pool->head == NULL)
            pool->tail = NULL;
        pool->active++;
        pthread_mutex_unlock(&pool->mutex);

        task->fn(task->arg);
        free(task);

        pthread_mutex_lock(&pool->mutex);
        pool->active--;
        pool->completed++;
        pthread_cond_broadcast(&pool->cond);
        pthread_mutex_unlock(&pool->mutex);
    }
    return NULL;
}

int thread_pool_init(ThreadPool *pool, int n)
{
    if (n <= 0 || n > MAX_THREADS)
        return -1;
    memset(pool, 0, sizeof(*pool));
    if (pthread_mutex_init(&pool->mutex, NULL) != 0)
        return -1;
    if (pthread_cond_init(&pool->cond, NULL) != 0) {
        pthread_mutex_destroy(&pool->mutex);
        return -1;
    }
    pool->n = n;
    for (int i = 0; i < n; i++) {
        if (pthread_create(&pool->threads[i], NULL, tp_worker, pool) != 0) {
            pool->stop = 1;
            pthread_cond_broadcast(&pool->cond);
            for (int j = 0; j < i; j++)
                pthread_join(pool->threads[j], NULL);
            pthread_cond_destroy(&pool->cond);
            pthread_mutex_destroy(&pool->mutex);
            return -1;
        }
        /* Only set the name if supported; failure is harmless. */
#ifdef __linux__
        char name[16];
        snprintf(name, sizeof(name), "apue-tp-%d", i);
        pthread_setname_np(pool->threads[i], name);
#endif
    }
    return 0;
}

int thread_pool_submit(ThreadPool *pool, void (*fn)(void *), void *arg)
{
    Task *task = malloc(sizeof(*task));
    if (task == NULL)
        return -1;
    task->fn = fn;
    task->arg = arg;
    task->next = NULL;

    pthread_mutex_lock(&pool->mutex);
    if (pool->stop) {
        pthread_mutex_unlock(&pool->mutex);
        free(task);
        return -1;
    }
    if (pool->tail)
        pool->tail->next = task;
    else
        pool->head = task;
    pool->tail = task;
    pthread_cond_signal(&pool->cond);
    pthread_mutex_unlock(&pool->mutex);
    return 0;
}

void thread_pool_stats(ThreadPool *pool, int *active, uint64_t *completed, int *n)
{
    pthread_mutex_lock(&pool->mutex);
    if (active)
        *active = pool->active;
    if (completed)
        *completed = pool->completed;
    if (n)
        *n = pool->n;
    pthread_mutex_unlock(&pool->mutex);
}

void thread_pool_destroy(ThreadPool *pool)
{
    pthread_mutex_lock(&pool->mutex);
    pool->stop = 1;
    pthread_cond_broadcast(&pool->cond);
    pthread_mutex_unlock(&pool->mutex);
    for (int i = 0; i < pool->n; i++)
        pthread_join(pool->threads[i], NULL);
    pthread_cond_destroy(&pool->cond);
    pthread_mutex_destroy(&pool->mutex);
}
