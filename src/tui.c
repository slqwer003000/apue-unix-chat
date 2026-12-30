#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <ncurses.h>

#define HISTORY_LINES 200
#define LINE_LEN 600
#define RXBUF_SIZE 8192

static char history[HISTORY_LINES][LINE_LEN];
static int history_count = 0;
static int history_color[HISTORY_LINES];

static int rx_len = 0;
static char rxbuf[RXBUF_SIZE];
static int sock_fd = -1;

static WINDOW *chat_win = NULL;
static WINDOW *input_win = NULL;
static int rows = 0, cols = 0;
static int color_enabled = 0;

static int send_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            poll(&pfd, 1, 100);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

static int color_for_line(const char *line)
{
    if (strncmp(line, "-ERR", 4) == 0)
        return 4;
    if (strncmp(line, "+OK", 3) == 0)
        return 3;
    if (strstr(line, "PRIVMSG") != NULL)
        return 2;
    if (strstr(line, "HEARTBEAT") != NULL)
        return 1;
    if (strncmp(line, ":history", 8) == 0)
        return 5;
    if (strncmp(line, ":server", 7) == 0)
        return 1;
    return 0;
}

static void add_history(const char *line)
{
    int idx;
    if (history_count < HISTORY_LINES) {
        idx = history_count++;
    } else {
        memmove(history[0], history[1], sizeof(history[0]) * (HISTORY_LINES - 1));
        memmove(history_color, history_color + 1, sizeof(history_color[0]) * (HISTORY_LINES - 1));
        idx = HISTORY_LINES - 1;
        history_count = HISTORY_LINES;
    }
    snprintf(history[idx], LINE_LEN, "%s", line);
    history_color[idx] = color_for_line(line);
}

static void redraw_chat(void)
{
    if (chat_win == NULL)
        return;
    int h, w;
    getmaxyx(chat_win, h, w);
    werase(chat_win);
    int start = history_count > h ? history_count - h : 0;
    for (int i = start; i < history_count; i++) {
        int color = history_color[i];
        if (color_enabled && color > 0)
            wattron(chat_win, COLOR_PAIR(color));
        mvwaddnstr(chat_win, i - start, 0, history[i], w - 1);
        if (color_enabled && color > 0)
            wattroff(chat_win, COLOR_PAIR(color));
    }
    box(chat_win, 0, 0);
    wrefresh(chat_win);
}

static void resize_windows(void)
{
    getmaxyx(stdscr, rows, cols);
    if (chat_win)
        delwin(chat_win);
    if (input_win)
        delwin(input_win);
    chat_win = newwin(rows - 2, cols, 1, 0);
    input_win = newwin(1, cols, rows - 1, 0);
    keypad(input_win, TRUE);
    redraw_chat();
}

static void draw_header(void)
{
    char title[256];
    snprintf(title, sizeof(title),
             " APUE UNIX Chat  |  /join N  /history  /stats  /ping  /quit");
    if (color_enabled)
        attron(COLOR_PAIR(6));
    mvhline(0, 0, ' ', cols);
    mvaddnstr(0, 0, title, cols - 1);
    if (color_enabled)
        attroff(COLOR_PAIR(6));
    refresh();
}

static void handle_rx_line(char *line)
{
    while (*line == '\r' || *line == '\n')
        line++;
    if (*line == '\0')
        return;
    add_history(line);
    redraw_chat();
}

static void pump_socket(void)
{
    for (;;) {
        if (rx_len >= RXBUF_SIZE - 1)
            rx_len = 0;
        ssize_t n = recv(sock_fd, rxbuf + rx_len, RXBUF_SIZE - 1 - rx_len, 0);
        if (n > 0) {
            rx_len += (int)n;
            rxbuf[rx_len] = '\0';
            char *start = rxbuf;
            char *nl;
            while ((nl = strchr(start, '\n')) != NULL) {
                *nl = '\0';
                handle_rx_line(start);
                start = nl + 1;
            }
            size_t used = (size_t)(start - rxbuf);
            if (used > 0) {
                memmove(rxbuf, start, (size_t)rx_len - used);
                rx_len -= (int)used;
            }
        } else if (n == 0) {
            add_history(":client disconnected from server");
            redraw_chat();
            exit(0);
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        } else if (errno == EINTR) {
            continue;
        } else {
            add_history(":client receive error");
            redraw_chat();
            exit(0);
        }
    }
}

static void send_command(const char *line)
{
    char buf[LINE_LEN];
    int n = snprintf(buf, sizeof(buf), "%s\r\n", line);
    if (n > 0)
        send_all(sock_fd, buf, (size_t)n);
}

static int connect_server(const char *host, const char *port)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "resolve %s: %s\n", host, gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static void setup_colors(void)
{
    color_enabled = has_colors();
    if (!color_enabled)
        return;
    start_color();
    use_default_colors();
    init_pair(1, COLOR_YELLOW, -1);
    init_pair(2, COLOR_CYAN, -1);
    init_pair(3, COLOR_GREEN, -1);
    init_pair(4, COLOR_RED, -1);
    init_pair(5, COLOR_WHITE, -1);
    init_pair(6, COLOR_BLACK, COLOR_CYAN);
}

static void cleanup(void)
{
    if (sock_fd >= 0) {
        send_command("QUIT");
        usleep(100000);
        close(sock_fd);
        sock_fd = -1;
    }
    if (!isendwin())
        endwin();
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <host> <port> <nick>\n", argv[0]);
        return 2;
    }
    const char *host = argv[1];
    const char *port = argv[2];
    const char *nick = argv[3];

    sock_fd = connect_server(host, port);
    if (sock_fd < 0) {
        fprintf(stderr, "cannot connect to %s:%s\n", host, port);
        return 1;
    }
    int flags = fcntl(sock_fd, F_GETFL, 0);
    fcntl(sock_fd, F_SETFL, flags | O_NONBLOCK);

    initscr();
    cbreak();
    noecho();
    nodelay(stdscr, TRUE);
    keypad(stdscr, TRUE);
    curs_set(1);
    setup_colors();
    resize_windows();
    draw_header();

    char boot[256];
    snprintf(boot, sizeof(boot), "NICK %s", nick);
    send_command(boot);
    send_command("JOIN 1");
    send_command("HISTORY");

    char input[LINE_LEN];
    input[0] = '\0';
    size_t input_len = 0;
    int running = 1;

    while (running) {
        int ch;
        while ((ch = getch()) != ERR) {
            if (ch == KEY_RESIZE) {
                resize_windows();
                draw_header();
            } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
                input[input_len] = '\0';
                if (input_len > 0) {
                    if (input[0] == '/') {
                        if (strncmp(input, "/quit", 5) == 0 ||
                            strncmp(input, "/exit", 5) == 0) {
                            running = 0;
                        } else if (strncmp(input, "/join ", 6) == 0) {
                            char cmd[LINE_LEN];
                            snprintf(cmd, sizeof(cmd), "JOIN %s", input + 6);
                            send_command(cmd);
                        } else if (strcmp(input, "/history") == 0) {
                            send_command("HISTORY");
                        } else if (strcmp(input, "/stats") == 0) {
                            send_command("STATS");
                        } else if (strcmp(input, "/ping") == 0) {
                            send_command("PING");
                        } else if (strncmp(input, "/nick ", 6) == 0) {
                            char cmd[LINE_LEN];
                            snprintf(cmd, sizeof(cmd), "NICK %s", input + 6);
                            send_command(cmd);
                        } else {
                            add_history(":unknown /command");
                            redraw_chat();
                        }
                    } else {
                        char cmd[LINE_LEN + 8];
                        snprintf(cmd, sizeof(cmd), "MSG %s", input);
                        send_command(cmd);
                    }
                    input_len = 0;
                    input[0] = '\0';
                }
            } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
                if (input_len > 0) {
                    input_len--;
                    input[input_len] = '\0';
                }
            } else if (ch >= 32 && ch < 127 && input_len < sizeof(input) - 1) {
                input[input_len++] = (char)ch;
                input[input_len] = '\0';
            }
        }

        pump_socket();

        werase(input_win);
        if (color_enabled)
            wattron(input_win, COLOR_PAIR(2));
        mvwaddnstr(input_win, 0, 0, "> ", 2);
        if (color_enabled)
            wattroff(input_win, COLOR_PAIR(2));
        waddnstr(input_win, input, cols - 3);
        wrefresh(input_win);
        draw_header();
        napms(30);
    }

    cleanup();
    return 0;
}
