# APUE 期末项目：UNIX 多进程 / 多线程聊天与文件服务器

- 姓名：邵亮森
- 学号：924106840130
- 课程：《UNIX 操作系统（APUE）》
- 参考教材：*Advanced Programming in the UNIX Environment*（第 3 版）

本项目是一个可以在 Linux/UNIX 下编译运行的综合型 C 项目，把 **prefork
进程池、epoll 异步网络、线程池、SQLite 连接池、共享内存消息环、信号与心跳、
ncurses 图形界面、sendfile 零拷贝文件服务** 组合在同一个系统中。

## 1. 功能亮点

| 序号 | 要求 | 实现位置 |
|---:|---|---|
| 1 | UNIX 系统下可编译运行 | `Makefile`，Ubuntu GitHub Actions 实测 |
| 2 | 多线程 | `src/thread_pool.c`，每个 worker 默认 4 个线程 |
| 3 | 多进程 | `src/server.c` master 预派生多个 worker 进程 |
| 4 | 同步网络代码 | `src/file_server.c` 阻塞式 HTTP 文件服务 |
| 5 | 异步网络代码 | `src/server.c` epoll + 非阻塞 socket |
| 6 | 连接池 | `src/db_pool.c` SQLite 连接池 |
| 7 | 锁 | 线程池 / 连接池 / 共享消息环使用 pthread_mutex |
| 8 | 条件变量 | `thread_pool.c`、`db_pool.c` 使用 pthread_cond_wait/signal |
| 9 | 线程池 | 每个 worker 创建线程池，MSG 的 DB 持久化异步执行 |
| 10 | 进程池 | master 管理 prefork 进程池，worker 异常退出自动重启 |
| 11 | 图形界面 | `src/tui.c` ncurses 客户端 |
| 12 | 延时代码 | timerfd 心跳、`HEARTBEAT` 消息 |
| 13 | 连接池线程安全 | 连接池元数据用 mutex 保护，获取/归还用条件变量等待 |
| 14 | 互斥避免竞态 | 共享消息环、连接池、线程池队列均加锁 |
| 15 | sendfile 零拷贝 | `src/file_server.c` 使用 `sendfile()/sendfile64()` |
| 16 | epoll 高效 I/O | 每个 worker 一个 epoll 事件循环 |
| 17 | prefork 模型 | master 先 bind/listen，再 fork 多个 worker 共享监听 socket |
| 18 | 多模块结合 | prefork + epoll + 线程池 + 连接池 + 聊天室 + GUI + 文件服务 |

## 2. 架构

```text
                    +-----------------------------+
                    |          master             |
                    |  prefork process pool       |
                    |  worker0 / worker1 / ...    |
                    +--------------+--------------+
                                   |
             +---------------------+----------------------+
             |                                            |
      +------v------+                             +--------v--------+
      | worker 0    |   shared mmap message ring  | worker N        |
      | epoll loop  |<===========================>| epoll loop      |
      | thread pool |   pthread process-shared    | thread pool     |
      | SQLite pool |   mutex                     | SQLite pool     |
      +------+------+                             +--------+--------+
             |                                             |
             +------------------+--------------------------+
                                |
                    clients / ncurses TUI

      +----------------------+       +------------------------------+
      | file server process  |       | SQLite (WAL)                 |
      | blocking HTTP        |       | chat history                 |
      | sendfile zero-copy   |       +------------------------------+
      +----------------------+
```

每个 worker 的 epoll 只负责非阻塞收发；收到聊天命令后写入 mmap 共享消息环，
本进程和其他 worker 会周期性从环里取出新消息并广播给各自持有的客户端。
消息持久化任务提交给线程池，线程从 SQLite 连接池借出连接写入、再归还。

## 3. 编译与运行

Ubuntu / Debian：

```bash
sudo apt-get update
sudo apt-get install -y build-essential libsqlite3-dev libncurses-dev
make
./bin/apue_server --workers 3 --threads 4 --db-conns 4
```

另一个终端运行 ncurses 客户端：

```bash
./bin/apue_tui 127.0.0.1 9000 alice
```

第二台客户端：

```bash
./bin/apue_tui 127.0.0.1 9000 bob
```

下载文件（同步 HTTP + sendfile）：

```bash
curl http://127.0.0.1:9001/README.txt
```

运行端到端测试：

```bash
make test
```

常用参数：

```text
-p / --port        聊天端口，默认 9000
-f / --file-port   HTTP 文件端口，默认 9001
-w / --workers     prefork worker 数，默认 2
-t / --threads     每个 worker 的线程数，默认 4
-c / --db-conns    每个 worker 的 SQLite 连接数，默认 4
--db               SQLite 数据库文件，默认 apue_chat.db
--root             文件服务根目录，默认 webroot
--heartbeat        心跳间隔秒数，默认 5
```

## 4. 聊天协议

文本行协议，每行 `\n`（可带 `\r`）：

```text
NICK alice
JOIN 1
MSG hello world
HISTORY
STATS
PING
QUIT
```

- `MSG` 返回 `+OK <seq>`，同房间客户端收到
  `:alice PRIVMSG #1 :hello world`
- `HISTORY` 从 SQLite 连接池读取最近 20 条历史
- `STATS` 显示 worker、pid、线程池、连接池、消息数、ring 序号、心跳等
- `HEARTBEAT` 由 timerfd 定时广播

## 5. 进程 / 线程模型

- master 只负责进程池管理：`fork` worker、`waitpid`、异常退出重启。
- 文件服务是独立子进程，避免在 master 中创建线程后继续 `fork`。
- 每个 worker 一个 epoll 事件循环 + 一个线程池。
- master 通过 `SIGTERM` 优雅停止 worker；worker 会等待线程池中已提交的持久化
  任务完成，再关闭连接池。
- worker 被 `kill -9` 后，master 的 SIGCHLD handler 会发现并重新 fork 同 id 的
  worker（进程池自愈）。

## 6. 关键代码索引

```text
src/server.c       prefork master、worker epoll、聊天协议、定时器
src/common.c       mmap 共享消息环、监听 socket、非阻塞工具
src/thread_pool.c  pthread 线程池 + 条件变量任务队列
src/db_pool.c      SQLite 连接池 + 互斥/条件变量
src/file_server.c  同步阻塞 HTTP + sendfile 零拷贝
src/tui.c          ncurses 图形界面聊天客户端
tests/smoke_test.py 端到端测试（跨 worker 聊天、长连接、进程自愈、GUI）
```

## 7. 运行视频

`deliverables/` 中包含讲解 PPT、自查表和实际终端运行录屏
`APUE_video_924106840130.mp4`。录屏由 `record-demo-video` workflow 在 Ubuntu 24.04
上使用 Xvfb + xterm + tmux + ffmpeg 直接录制，**没有旁白或 TTS 音频**；画面依次
展示编译、prefork 进程、epoll/线程池日志、ncurses 跨 worker 聊天、连接池统计、
curl + sendfile、kill -9 后自动拉起以及 18 项端到端测试。

## 8. 自查表视频时间点

| 序号 | 技术点 | 视频位置 |
|---:|---|---:|
| 1 | UNIX 编译运行 | 00:00 |
| 2 | 多线程 | 00:11 |
| 3 | 多进程 | 00:08 |
| 4 | 同步网络 | 00:27 |
| 5 | 异步网络 | 00:11 |
| 6 | 连接池 | 00:22 |
| 7 | 锁 | 00:22 |
| 8 | 条件变量 | 00:22 |
| 9 | 线程池 | 00:11 |
| 10 | 进程池 | 00:30 |
| 11 | ncurses GUI | 00:12 |
| 12 | 心跳 / 延时 | 00:19 |
| 13 | 连接池线程安全 | 00:22 |
| 14 | 互斥防竞态 | 00:22 |
| 15 | sendfile 零拷贝 | 00:27 |
| 16 | epoll I/O 多路复用 | 00:11 |
| 17 | prefork | 00:08 |
| 18 | 多模块综合 | 00:16 |

## 9. 实测结果

Ubuntu 24.04.5 上的 GitHub Actions 已实际编译并运行：

- `make`：编译通过
- `python3 tests/smoke_test.py`：18/18 项检查通过
- 跨 worker 广播、kill -9 后自动拉起、ncurses pty 启动、sendfile HTTP 下载、
  timerfd 心跳均通过
- 实验运行的 TUI 和服务器日志保存在 `demo-evidence/`（由 CI 生成）

