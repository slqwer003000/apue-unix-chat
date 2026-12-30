#include "file_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "apue.h"

static int send_all(int fd, const char *buf, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, buf + done, len - done, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        done += (size_t)n;
    }
    return 0;
}

static void send_error(int fd, const char *status, const char *body)
{
    char header[512];
    int len = snprintf(header, sizeof(header),
                       "HTTP/1.1 %s\r\nContent-Length: %zu\r\n"
                       "Content-Type: text/plain; charset=utf-8\r\n"
                       "Connection: close\r\n\r\n%s",
                       status, strlen(body), body);
    if (len > 0)
        send_all(fd, header, (size_t)len);
}

static void serve_client(FileServer *fs, int cfd, const char *ip)
{
    char request[2048];
    char method[16], target[1024];
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ssize_t n = recv(cfd, request, sizeof(request) - 1, 0);
    if (n <= 0) {
        send_error(cfd, "400 Bad Request", "empty request\n");
        return;
    }
    request[n] = '\0';
    method[0] = '\0';
    target[0] = '\0';
    if (sscanf(request, "%15s %1023s", method, target) != 2 ||
        strcmp(method, "GET") != 0) {
        send_error(cfd, "400 Bad Request", "only GET is supported\n");
        return;
    }
    char *query = strchr(target, '?');
    if (query)
        *query = '\0';
    const char *rel = target;
    while (*rel == '/')
        rel++;
    if (*rel == '\0')
        rel = "README.txt";
    if (strstr(rel, "..") != NULL || strchr(rel, '\\') != NULL || rel[0] == '/') {
        send_error(cfd, "403 Forbidden", "invalid path\n");
        return;
    }

    char path[1400];
    snprintf(path, sizeof(path), "%s/%s", fs->root, rel);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        send_error(cfd, "404 Not Found", "file not found\n");
        return;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        send_error(cfd, "404 Not Found", "not a regular file\n");
        return;
    }

    char header[768];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\n"
                        "Content-Type: text/plain; charset=utf-8\r\n"
                        "Connection: close\r\n\r\n",
                        (long long)st.st_size);
    if (hlen < 0 || send_all(cfd, header, (size_t)hlen) < 0) {
        close(fd);
        return;
    }

    off_t offset = 0;
    long long sent = 0;
    while (offset < st.st_size) {
        ssize_t m = sendfile(cfd, fd, &offset, (size_t)(st.st_size - offset));
        if (m < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (m == 0)
            break;
        sent += m;
    }

    char when[32];
    now_string(when, sizeof(when));
    fprintf(stdout, "[file] %s sync sendfile %s (%lld bytes) to %s\n",
            when, rel, sent, ip);
    fflush(stdout);
    close(fd);
}

static void *file_thread(void *arg)
{
    FileServer *fs = arg;
    char when[32];
    now_string(when, sizeof(when));
    fprintf(stdout, "[file] %s synchronous HTTP server on port %d root=%s\n",
            when, fs->port, fs->root);
    fflush(stdout);

    for (;;) {
        if (*fs->stop)
            break;
        struct pollfd pfd = { .fd = fs->listen_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0)
            continue;
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int cfd = accept4(fs->listen_fd, (struct sockaddr *)&peer, &plen, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            break;
        }
        char ip[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        serve_client(fs, cfd, ip);
        close(cfd);
    }
    return NULL;
}

int file_server_start(FileServer *fs, const char *root, int port,
                      volatile sig_atomic_t *stop)
{
    memset(fs, 0, sizeof(*fs));
    fs->port = port;
    fs->stop = stop;
    snprintf(fs->root, sizeof(fs->root), "%s", root);
    fs->listen_fd = make_listen_socket(port, 1);
    if (fs->listen_fd < 0) {
        fprintf(stderr, "[file] cannot listen on port %d: %s\n", port, strerror(errno));
        return -1;
    }
    if (pthread_create(&fs->thread, NULL, file_thread, fs) != 0) {
        close(fs->listen_fd);
        fs->listen_fd = -1;
        return -1;
    }
    return 0;
}

void file_server_stop(FileServer *fs)
{
    if (fs->listen_fd >= 0) {
        pthread_join(fs->thread, NULL);
        close(fs->listen_fd);
        fs->listen_fd = -1;
    }
}
