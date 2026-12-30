#ifndef APUE_H
#define APUE_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_NICK 32
#define MAX_TEXT 512
#define MAX_ROOM 32
#define RING_CAP 256
#define MAX_LINE 4096

typedef struct ChatEvent {
    uint64_t seq;
    int room;
    char nick[MAX_NICK];
    char text[MAX_TEXT];
    time_t ts;
} ChatEvent;

typedef struct SharedRing {
    pthread_mutex_t mutex;
    uint64_t next_seq;
    uint64_t produced;
    ChatEvent events[RING_CAP];
} SharedRing;

SharedRing *ring_create(void);
void ring_destroy(SharedRing *ring);
uint64_t ring_append(SharedRing *ring, int room, const char *nick, const char *text, time_t ts);
int ring_read_new(SharedRing *ring, uint64_t last_seq, ChatEvent *out, int cap, uint64_t *new_last_seq);
uint64_t ring_latest_seq(SharedRing *ring);

/* Small shared helpers. */
int make_listen_socket(int port, int nonblocking);
int set_nonblocking(int fd);
void sleep_ms(int ms);
void now_string(char *buf, size_t size);

#endif
