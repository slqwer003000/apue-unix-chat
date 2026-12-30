#ifndef FILE_SERVER_H
#define FILE_SERVER_H

#include <pthread.h>
#include <signal.h>

typedef struct FileServer {
    int listen_fd;
    int port;
    char root[512];
    volatile sig_atomic_t *stop;
    pthread_t thread;
} FileServer;

int file_server_start(FileServer *fs, const char *root, int port, volatile sig_atomic_t *stop);
void file_server_stop(FileServer *fs);

#endif
