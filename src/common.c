#include "apue.h"
#include <arpa/inet.h>
#include <sys/mman.h>

static void ring_lock(SharedRing *ring)
{
    int rc = pthread_mutex_lock(&ring->mutex);
    if (rc == EOWNERDEAD)
        pthread_mutex_consistent(&ring->mutex);
}

SharedRing *ring_create(void)
{
    SharedRing *ring = mmap(NULL, sizeof(*ring), PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (ring == MAP_FAILED)
        return NULL;

    memset(ring, 0, sizeof(*ring));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    if (pthread_mutex_init(&ring->mutex, &attr) != 0) {
        pthread_mutexattr_destroy(&attr);
        munmap(ring, sizeof(*ring));
        return NULL;
    }
    pthread_mutexattr_destroy(&attr);
    ring->next_seq = 1;
    ring->produced = 0;
    return ring;
}

void ring_destroy(SharedRing *ring)
{
    if (ring != NULL && ring != MAP_FAILED) {
        pthread_mutex_destroy(&ring->mutex);
        munmap(ring, sizeof(*ring));
    }
}

uint64_t ring_append(SharedRing *ring, int room, const char *nick,
                     const char *text, time_t ts)
{
    ChatEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.room = room;
    ev.ts = ts;
    snprintf(ev.nick, sizeof(ev.nick), "%s", nick ? nick : "anonymous");
    snprintf(ev.text, sizeof(ev.text), "%s", text ? text : "");

    ring_lock(ring);
    ev.seq = ring->next_seq++;
    ring->events[(ev.seq - 1) % RING_CAP] = ev;
    ring->produced++;
    pthread_mutex_unlock(&ring->mutex);
    return ev.seq;
}

uint64_t ring_latest_seq(SharedRing *ring)
{
    ring_lock(ring);
    uint64_t latest = ring->next_seq - 1;
    pthread_mutex_unlock(&ring->mutex);
    return latest;
}

int ring_read_new(SharedRing *ring, uint64_t last_seq, ChatEvent *out,
                  int cap, uint64_t *new_last_seq)
{
    int count = 0;
    uint64_t latest;

    ring_lock(ring);
    latest = ring->next_seq - 1;
    uint64_t first = ring->next_seq > RING_CAP ? ring->next_seq - RING_CAP : 1;
    uint64_t start = last_seq + 1;
    if (start < first)
        start = first;
    for (uint64_t seq = start; seq <= latest && count < cap; seq++) {
        out[count++] = ring->events[(seq - 1) % RING_CAP];
    }
    if (count > 0)
        *new_last_seq = start + (uint64_t)count - 1;
    pthread_mutex_unlock(&ring->mutex);
    return count;
}

int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int make_listen_socket(int port, int nonblocking)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (listen(fd, 128) < 0) {
        close(fd);
        return -1;
    }
    if (nonblocking && set_nonblocking(fd) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

void now_string(char *buf, size_t size)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(buf, size, "%H:%M:%S", &tm);
}
