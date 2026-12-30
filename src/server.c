#include "apue.h"

#include <arpa/inet.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdarg.h>
#include <sys/epoll.h>
#include <sys/prctl.h>

#include "db_pool.h"
#include "file_server.h"
#include "thread_pool.h"

#define OUTBUF_SIZE 65536
#define MAX_EVENTS 128
#define MAX_WORKERS 16

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_chld = 0;

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_chld(int sig)
{
    (void)sig;
    g_chld = 1;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = on_chld;
    sigaction(SIGCHLD, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

typedef struct Config {
    int port;
    int file_port;
    int workers;
    int threads;
    int db_conns;
    int heartbeat;
    char db_path[512];
    char root[512];
} Config;

typedef struct Conn {
    int fd;
    char inbuf[MAX_LINE];
    size_t in_len;
    char outbuf[OUTBUF_SIZE];
    size_t out_len;
    size_t out_off;
    char nick[MAX_NICK];
    int room;
    int dead;
    int close_after_write;
    int epoll_out;
    struct Conn *next;
} Conn;

typedef struct WorkerCtx {
    int id;
    int epoll_fd;
    int listen_fd;
    int timer_fd;
    int heartbeat;
    int thread_count;
    int listen_tag;
    int timer_tag;
    ThreadPool pool;
    DbPool db;
    Conn *conns;
    uint64_t last_seq;
    uint64_t local_messages;
    uint64_t accepted;
    time_t started;
    SharedRing *ring;
    char db_path[512];
} WorkerCtx;

static int conn_set_events(WorkerCtx *wk, Conn *c, int want_out)
{
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | (want_out ? EPOLLOUT : 0);
    ev.data.ptr = c;
    return epoll_ctl(wk->epoll_fd, EPOLL_CTL_MOD, c->fd, &ev);
}

static void conn_queue(WorkerCtx *wk, Conn *c, const char *data, size_t len)
{
    if (c->dead || len == 0)
        return;
    if (c->out_off > 0) {
        size_t remain = c->out_len - c->out_off;
        memmove(c->outbuf, c->outbuf + c->out_off, remain);
        c->out_len = remain;
        c->out_off = 0;
    }
    if (c->out_len + len > sizeof(c->outbuf)) {
        c->dead = 1;
        return;
    }
    memcpy(c->outbuf + c->out_len, data, len);
    c->out_len += len;
    if (!c->epoll_out) {
        if (conn_set_events(wk, c, 1) == 0)
            c->epoll_out = 1;
        else
            c->dead = 1;
    }
}

static void conn_printf(WorkerCtx *wk, Conn *c, const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        conn_queue(wk, c, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

static void conn_flush(WorkerCtx *wk, Conn *c)
{
    while (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->outbuf + c->out_off,
                         c->out_len - c->out_off, MSG_NOSIGNAL);
        if (n > 0) {
            c->out_off += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            c->dead = 1;
            return;
        }
    }
    if (c->out_off == c->out_len) {
        c->out_len = 0;
        c->out_off = 0;
        if (c->epoll_out) {
            conn_set_events(wk, c, 0);
            c->epoll_out = 0;
        }
        if (c->close_after_write)
            c->dead = 1;
    }
}

static void close_conn(WorkerCtx *wk, Conn *c)
{
    epoll_ctl(wk->epoll_fd, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    Conn **pp = &wk->conns;
    while (*pp != NULL) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
        pp = &(*pp)->next;
    }
    free(c);
}

typedef struct PersistTask {
    DbPool *pool;
    int room;
    char nick[MAX_NICK];
    char text[MAX_TEXT];
    time_t ts;
} PersistTask;

static void persist_task(void *arg)
{
    PersistTask *task = arg;
    sqlite3 *db = db_pool_acquire(task->pool);
    if (db != NULL) {
        db_insert_message(db, task->room, task->nick, task->text, task->ts);
        db_pool_release(task->pool, db);
    }
    free(task);
}

static void submit_persist(WorkerCtx *wk, int room, const char *nick,
                           const char *text, time_t ts)
{
    PersistTask *task = calloc(1, sizeof(*task));
    if (task == NULL)
        return;
    task->pool = &wk->db;
    task->room = room;
    task->ts = ts;
    snprintf(task->nick, sizeof(task->nick), "%s", nick);
    snprintf(task->text, sizeof(task->text), "%s", text);
    if (thread_pool_submit(&wk->pool, persist_task, task) != 0)
        free(task);
}

static void send_history(WorkerCtx *wk, Conn *c)
{
    sqlite3 *db = db_pool_acquire(&wk->db);
    if (db == NULL) {
        conn_printf(wk, c, "-ERR database pool unavailable\r\n");
        return;
    }
    const char *sql =
        "SELECT nick, text FROM ("
        " SELECT id, nick, text FROM messages WHERE room=? ORDER BY id DESC LIMIT 20"
        ") ORDER BY id ASC;";
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    int count = 0;
    if (rc == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, c->room);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *nick = (const char *)sqlite3_column_text(stmt, 0);
            const char *text = (const char *)sqlite3_column_text(stmt, 1);
            conn_printf(wk, c, ":history #%d %s: %s\r\n", c->room,
                        nick ? nick : "?", text ? text : "");
            count++;
        }
        sqlite3_finalize(stmt);
    } else {
        fprintf(stderr, "[worker %d] history error: %s\n", wk->id,
                sqlite3_errmsg(db));
    }
    conn_printf(wk, c, ":server HISTORY_END %d\r\n", count);
    db_pool_release(&wk->db, db);
}

static void send_stats(WorkerCtx *wk, Conn *c)
{
    int active = 0, tn = 0, used = 0, total = 0;
    uint64_t completed = 0;
    int conns = 0;
    thread_pool_stats(&wk->pool, &active, &completed, &tn);
    db_pool_stats(&wk->db, &used, &total);
    for (Conn *p = wk->conns; p != NULL; p = p->next)
        conns++;
    conn_printf(wk, c,
        ":server STATS worker=%d pid=%d threads=%d active=%d completed=%" PRIu64
        " db_pool=%d/%d db_conns=%d msgs=%" PRIu64 " ring_seq=%" PRIu64
        " conns=%d uptime=%ld\r\n",
        wk->id, (int)getpid(), tn, active, completed, used, total, wk->db.n,
        wk->local_messages, ring_latest_seq(wk->ring), conns,
        (long)(time(NULL) - wk->started));
}

static void handle_line(WorkerCtx *wk, Conn *c, char *line)
{
    if (strncmp(line, "NICK ", 5) == 0) {
        const char *name = line + 5;
        if (*name == '\0' || strchr(name, ' ') != NULL) {
            conn_printf(wk, c, "-ERR nickname must be non-empty and have no spaces\r\n");
            return;
        }
        snprintf(c->nick, sizeof(c->nick), "%s", name);
        conn_printf(wk, c, ":server NICK %s\r\n", c->nick);
    } else if (strncmp(line, "JOIN ", 5) == 0) {
        int room = atoi(line + 5);
        if (room < 1 || room > MAX_ROOM) {
            conn_printf(wk, c, "-ERR room must be 1..%d\r\n", MAX_ROOM);
            return;
        }
        c->room = room;
        conn_printf(wk, c, ":server JOIN #%d\r\n", c->room);
    } else if (strncmp(line, "MSG ", 4) == 0) {
        const char *text = line + 4;
        if (c->nick[0] == '\0') {
            conn_printf(wk, c, "-ERR set NICK first\r\n");
            return;
        }
        if (*text == '\0') {
            conn_printf(wk, c, "-ERR empty message\r\n");
            return;
        }
        time_t now = time(NULL);
        uint64_t seq = ring_append(wk->ring, c->room, c->nick, text, now);
        wk->local_messages++;
        submit_persist(wk, c->room, c->nick, text, now);
        conn_printf(wk, c, "+OK %" PRIu64 "\r\n", seq);
    } else if (strcmp(line, "HISTORY") == 0) {
        send_history(wk, c);
    } else if (strcmp(line, "STATS") == 0) {
        send_stats(wk, c);
    } else if (strcmp(line, "PING") == 0) {
        conn_printf(wk, c, ":server PONG %ld\r\n", (long)time(NULL));
    } else if (strcmp(line, "QUIT") == 0) {
        conn_printf(wk, c, ":server BYE\r\n");
        c->close_after_write = 1;
    } else if (strcmp(line, "HELP") == 0) {
        conn_printf(wk, c,
            ":server HELP NICK <name> | JOIN <1-32> | MSG <text> | HISTORY | "
            "STATS | PING | QUIT\r\n");
    } else if (*line != '\0') {
        conn_printf(wk, c, "-ERR unknown command: %s\r\n", line);
    }
}

static void read_conn(WorkerCtx *wk, Conn *c)
{
    if (c->in_len >= sizeof(c->inbuf) - 1) {
        c->dead = 1;
        return;
    }
    ssize_t n = recv(c->fd, c->inbuf + c->in_len,
                     sizeof(c->inbuf) - 1 - c->in_len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return;
        c->dead = 1;
        return;
    }
    if (n == 0) {
        c->dead = 1;
        return;
    }
    c->in_len += (size_t)n;
    c->inbuf[c->in_len] = '\0';

    char *start = c->inbuf;
    while (!c->dead) {
        char *nl = memchr(start, '\n', c->in_len - (size_t)(start - c->inbuf));
        if (nl == NULL)
            break;
        char *end = nl;
        if (end > start && end[-1] == '\r')
            end[-1] = '\0';
        *nl = '\0';
        handle_line(wk, c, start);
        start = nl + 1;
    }
    size_t used = (size_t)(start - c->inbuf);
    if (!c->dead && used > 0) {
        memmove(c->inbuf, start, c->in_len - used);
        c->in_len -= used;
    }
}

static void accept_conns(WorkerCtx *wk)
{
    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept4(wk->listen_fd, (struct sockaddr *)&peer, &plen,
                         SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                break;
            fprintf(stderr, "[worker %d] accept: %s\n", wk->id, strerror(errno));
            break;
        }
        Conn *c = calloc(1, sizeof(*c));
        if (c == NULL) {
            close(fd);
            continue;
        }
        c->fd = fd;
        c->room = 1;
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.ptr = c;
        if (epoll_ctl(wk->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
            close(fd);
            free(c);
            continue;
        }
        c->next = wk->conns;
        wk->conns = c;
        wk->accepted++;
        conn_printf(wk, c,
            ":server WELCOME APUE chat server worker=%d pid=%d default_room=1\r\n",
            wk->id, (int)getpid());
        conn_printf(wk, c,
            ":server HELP commands: NICK <name> | JOIN <1-32> | MSG <text> | "
            "HISTORY | STATS | PING | QUIT\r\n");
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        char when[32];
        now_string(when, sizeof(when));
        fprintf(stdout, "[worker %d] %s accepted %s fd=%d\n", wk->id, when, ip, fd);
        fflush(stdout);
    }
}

static void broadcast_new(WorkerCtx *wk)
{
    ChatEvent events[64];
    for (;;) {
        uint64_t next = wk->last_seq;
        int n = ring_read_new(wk->ring, wk->last_seq, events, 64, &next);
        if (n <= 0)
            break;
        for (int i = 0; i < n; i++) {
            char line[MAX_TEXT + 128];
            int len = snprintf(line, sizeof(line), ":%s PRIVMSG #%d :%s\r\n",
                               events[i].nick, events[i].room, events[i].text);
            if (len <= 0)
                continue;
            for (Conn *c = wk->conns; c != NULL; c = c->next) {
                if (!c->dead && c->room == events[i].room)
                    conn_queue(wk, c, line, (size_t)len);
            }
        }
        wk->last_seq = next;
        if (n < 64)
            break;
    }
}

static void heartbeat(WorkerCtx *wk)
{
    char when[32];
    now_string(when, sizeof(when));
    for (Conn *c = wk->conns; c != NULL; c = c->next) {
        if (!c->dead)
            conn_printf(wk, c, ":server HEARTBEAT %s\r\n", when);
    }
}

static void worker_cleanup(WorkerCtx *wk)
{
    while (wk->conns != NULL)
        close_conn(wk, wk->conns);
    thread_pool_destroy(&wk->pool);
    db_pool_destroy(&wk->db);
    if (wk->timer_fd >= 0)
        close(wk->timer_fd);
    if (wk->epoll_fd >= 0)
        close(wk->epoll_fd);
    close(wk->listen_fd);
}

static void worker_main(int id, const Config *cfg, int listen_fd, SharedRing *ring)
{
    WorkerCtx wk;
    memset(&wk, 0, sizeof(wk));
    wk.id = id;
    wk.listen_fd = listen_fd;
    wk.ring = ring;
    wk.heartbeat = cfg->heartbeat;
    wk.thread_count = cfg->threads;
    snprintf(wk.db_path, sizeof(wk.db_path), "%s", cfg->db_path);
    wk.started = time(NULL);

    g_stop = 0;
    g_chld = 0;
    signal(SIGCHLD, SIG_DFL);
    install_signals();
    signal(SIGPIPE, SIG_IGN);

#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1)
        g_stop = 1;
#endif

    setvbuf(stdout, NULL, _IOLBF, 0);
    wk.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (wk.epoll_fd < 0) {
        perror("epoll_create1");
        _exit(1);
    }
    wk.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (wk.timer_fd < 0) {
        perror("timerfd_create");
        _exit(1);
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_interval.tv_sec = cfg->heartbeat;
    its.it_value.tv_sec = cfg->heartbeat;
    if (timerfd_settime(wk.timer_fd, 0, &its, NULL) < 0)
        perror("timerfd_settime");

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = &wk.listen_tag;
    epoll_ctl(wk.epoll_fd, EPOLL_CTL_ADD, wk.listen_fd, &ev);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = &wk.timer_tag;
    epoll_ctl(wk.epoll_fd, EPOLL_CTL_ADD, wk.timer_fd, &ev);

    if (db_pool_init(&wk.db, cfg->db_path, cfg->db_conns) != 0) {
        fprintf(stderr, "[worker %d] db pool init failed\n", id);
        _exit(1);
    }
    if (thread_pool_init(&wk.pool, cfg->threads) != 0) {
        fprintf(stderr, "[worker %d] thread pool init failed\n", id);
        db_pool_destroy(&wk.db);
        _exit(1);
    }
    wk.last_seq = ring_latest_seq(ring);

    fprintf(stdout,
            "[worker %d] pid=%d epoll+threadpool=%d db_pool=%d "
            "prefork=yes heartbeat=%ds\n",
            id, (int)getpid(), cfg->threads, cfg->db_conns, cfg->heartbeat);
    fflush(stdout);

    struct epoll_event events[MAX_EVENTS];
    while (!g_stop) {
        int n = epoll_wait(wk.epoll_fd, events, MAX_EVENTS, 100);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            perror("epoll_wait");
            break;
        }
        for (int i = 0; i < n; i++) {
            if (events[i].data.ptr == &wk.listen_tag) {
                accept_conns(&wk);
            } else if (events[i].data.ptr == &wk.timer_tag) {
                uint64_t ticks;
                while (read(wk.timer_fd, &ticks, sizeof(ticks)) == sizeof(ticks))
                    ;
                heartbeat(&wk);
            } else {
                Conn *c = events[i].data.ptr;
                if (events[i].events & (EPOLLERR | EPOLLHUP))
                    c->dead = 1;
                if (!c->dead && (events[i].events & EPOLLIN))
                    read_conn(&wk, c);
                if (!c->dead && (events[i].events & EPOLLOUT))
                    conn_flush(&wk, c);
                if (c->dead) {
                    close_conn(&wk, c);
                }
            }
        }
        broadcast_new(&wk);
        /* Flush queues even if no EPOLLOUT event fired during this iteration. */
        for (Conn *c = wk.conns; c != NULL;) {
            Conn *next = c->next;
            if (!c->dead && c->out_len > c->out_off)
                conn_flush(&wk, c);
            if (c->dead)
                close_conn(&wk, c);
            c = next;
        }
    }

    fprintf(stdout, "[worker %d] stopping pid=%d\n", id, (int)getpid());
    worker_cleanup(&wk);
}

static void file_child_main(const Config *cfg, int chat_listen_fd)
{
    close(chat_listen_fd);
    g_stop = 0;
    g_chld = 0;
    signal(SIGCHLD, SIG_DFL);
    install_signals();
    signal(SIGPIPE, SIG_IGN);
#ifdef __linux__
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() == 1)
        g_stop = 1;
#endif
    setvbuf(stdout, NULL, _IOLBF, 0);
    FileServer fs;
    if (file_server_start(&fs, cfg->root, cfg->file_port, &g_stop) != 0)
        _exit(1);
    while (!g_stop)
        sleep_ms(200);
    file_server_stop(&fs);
}

static pid_t spawn_worker(int id, const Config *cfg, int listen_fd, SharedRing *ring)
{
    pid_t pid = fork();
    if (pid == 0) {
        worker_main(id, cfg, listen_fd, ring);
        _exit(0);
    }
    return pid;
}

static pid_t spawn_file_child(const Config *cfg, int chat_listen_fd)
{
    pid_t pid = fork();
    if (pid == 0) {
        file_child_main(cfg, chat_listen_fd);
        _exit(0);
    }
    return pid;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -p, --port N         chat port (default 9000)\n"
        "  -f, --file-port N    synchronous HTTP/file port (default 9001)\n"
        "  -w, --workers N      prefork worker processes (default 2)\n"
        "  -t, --threads N      threads per worker (default 4)\n"
        "  -c, --db-conns N     SQLite connections per worker (default 4)\n"
        "      --db PATH        SQLite database (default apue_chat.db)\n"
        "      --root DIR       file server root (default webroot)\n"
        "      --heartbeat N    heartbeat seconds (default 5)\n"
        "  -h, --help           show this help\n",
        prog);
}

static int parse_args(int argc, char **argv, Config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->port = 9000;
    cfg->file_port = 9001;
    cfg->workers = 2;
    cfg->threads = 4;
    cfg->db_conns = 4;
    cfg->heartbeat = 5;
    snprintf(cfg->db_path, sizeof(cfg->db_path), "apue_chat.db");
    snprintf(cfg->root, sizeof(cfg->root), "webroot");

    static const struct option longopts[] = {
        { "port", required_argument, NULL, 'p' },
        { "file-port", required_argument, NULL, 'f' },
        { "workers", required_argument, NULL, 'w' },
        { "threads", required_argument, NULL, 't' },
        { "db-conns", required_argument, NULL, 'c' },
        { "db", required_argument, NULL, 1000 },
        { "root", required_argument, NULL, 1001 },
        { "heartbeat", required_argument, NULL, 1002 },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };
    int opt;
    while ((opt = getopt_long(argc, argv, "p:f:w:t:c:h", longopts, NULL)) != -1) {
        switch (opt) {
        case 'p': cfg->port = atoi(optarg); break;
        case 'f': cfg->file_port = atoi(optarg); break;
        case 'w': cfg->workers = atoi(optarg); break;
        case 't': cfg->threads = atoi(optarg); break;
        case 'c': cfg->db_conns = atoi(optarg); break;
        case 1000: snprintf(cfg->db_path, sizeof(cfg->db_path), "%s", optarg); break;
        case 1001: snprintf(cfg->root, sizeof(cfg->root), "%s", optarg); break;
        case 1002: cfg->heartbeat = atoi(optarg); break;
        case 'h': usage(argv[0]); exit(0);
        default: usage(argv[0]); return -1;
        }
    }
    if (cfg->port < 1 || cfg->port > 65535 || cfg->file_port < 1 ||
        cfg->file_port > 65535 || cfg->file_port == cfg->port ||
        cfg->workers < 1 || cfg->workers > MAX_WORKERS ||
        cfg->threads < 1 || cfg->threads > MAX_THREADS ||
        cfg->db_conns < 1 || cfg->db_conns > MAX_DB_CONNS ||
        cfg->heartbeat < 1) {
        usage(argv[0]);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    Config cfg;
    if (parse_args(argc, argv, &cfg) != 0)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    install_signals();

    SharedRing *ring = ring_create();
    if (ring == NULL) {
        perror("shared ring");
        return 1;
    }
    if (db_init_schema(cfg.db_path) != 0) {
        fprintf(stderr, "[master] cannot initialize database %s\n", cfg.db_path);
        ring_destroy(ring);
        return 1;
    }
    int listen_fd = make_listen_socket(cfg.port, 1);
    if (listen_fd < 0) {
        perror("chat listen socket");
        ring_destroy(ring);
        return 1;
    }

    pid_t worker_pids[MAX_WORKERS];
    memset(worker_pids, 0, sizeof(worker_pids));

    pid_t file_pid = spawn_file_child(&cfg, listen_fd);
    if (file_pid < 0) {
        perror("fork file server");
        close(listen_fd);
        ring_destroy(ring);
        return 1;
    }
    for (int i = 0; i < cfg.workers; i++) {
        pid_t pid = spawn_worker(i, &cfg, listen_fd, ring);
        if (pid < 0) {
            fprintf(stderr, "[master] fork worker %d failed: %s\n", i, strerror(errno));
            for (int j = 0; j < i; j++)
                kill(worker_pids[j], SIGTERM);
            kill(file_pid, SIGTERM);
            close(listen_fd);
            ring_destroy(ring);
            return 1;
        }
        worker_pids[i] = pid;
    }

    fprintf(stdout,
            "[master] pid=%d prefork_process_pool workers=%d threads_per_worker=%d "
            "db_conns=%d chat_port=%d file_port=%d heartbeat=%ds\n",
            (int)getpid(), cfg.workers, cfg.threads, cfg.db_conns, cfg.port,
            cfg.file_port, cfg.heartbeat);
    for (int i = 0; i < cfg.workers; i++)
        fprintf(stdout, "[master] worker id=%d pid=%d\n", i, (int)worker_pids[i]);
    fprintf(stdout, "[master] file pid=%d\n", (int)file_pid);
    fflush(stdout);

    while (!g_stop) {
        if (g_chld) {
            g_chld = 0;
            for (;;) {
                int status = 0;
                pid_t pid = waitpid(-1, &status, WNOHANG);
                if (pid <= 0)
                    break;
                if (pid == file_pid) {
                    fprintf(stderr, "[master] file server pid=%d exited status=%d\n",
                            (int)pid, status);
                    file_pid = spawn_file_child(&cfg, listen_fd);
                    fprintf(stdout, "[master] file server respawned pid=%d\n",
                            (int)file_pid);
                    continue;
                }
                for (int i = 0; i < cfg.workers; i++) {
                    if (worker_pids[i] == pid) {
                        fprintf(stderr,
                                "[master] worker id=%d pid=%d exited status=%d; respawning\n",
                                i, (int)pid, status);
                        worker_pids[i] = spawn_worker(i, &cfg, listen_fd, ring);
                        fprintf(stdout, "[master] worker id=%d respawned pid=%d\n",
                                i, (int)worker_pids[i]);
                        break;
                    }
                }
            }
        }
        sleep_ms(200);
    }

    fprintf(stdout, "[master] shutting down\n");
    for (int i = 0; i < cfg.workers; i++) {
        if (worker_pids[i] > 0)
            kill(worker_pids[i], SIGTERM);
    }
    if (file_pid > 0)
        kill(file_pid, SIGTERM);
    for (int i = 0; i < cfg.workers; i++) {
        if (worker_pids[i] > 0)
            waitpid(worker_pids[i], NULL, 0);
    }
    if (file_pid > 0)
        waitpid(file_pid, NULL, 0);
    close(listen_fd);
    ring_destroy(ring);
    fprintf(stdout, "[master] stopped\n");
    return 0;
}
