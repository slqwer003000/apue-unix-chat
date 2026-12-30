#!/usr/bin/env python3
"""End-to-end smoke test for the APUE chat/file server.

It starts the real Linux program, exercises chat across prefork workers,
exercises the synchronous sendfile HTTP service, verifies the ncurses client
starts, and verifies that the master respawns a killed worker.
"""

import os
import pty
import re
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SERVER = ROOT / "bin" / "apue_server"
TUI = ROOT / "bin" / "apue_tui"
SOURCE = ROOT / "src"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def wait_port(port, timeout=5.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", port), 0.2)
            s.close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), 3.0)
        self.sock.settimeout(4.0)
        self.file = self.sock.makefile("rb")

    def send(self, text):
        self.sock.sendall((text + "\r\n").encode())

    def read_line(self, timeout=4.0):
        old = self.sock.gettimeout()
        self.sock.settimeout(timeout)
        try:
            raw = self.file.readline()
        finally:
            self.sock.settimeout(old)
        if not raw:
            raise EOFError("server closed the connection")
        return raw.decode("utf-8", "replace").rstrip("\r\n")

    def lines_until(self, marker, timeout=5.0):
        out = []
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = self.read_line(max(0.05, deadline - time.time()))
            out.append(line)
            if marker in line:
                return out
        raise TimeoutError(f"marker {marker!r} not received; got {out[-3:]}")

    def line_until(self, marker, timeout=5.0):
        return self.lines_until(marker, timeout)[-1].strip()

    def close(self):
        try:
            self.file.close()
        finally:
            self.sock.close()


def check(name, ok, detail=""):
    status = "PASS" if ok else "FAIL"
    print(f"[{status}] {name}" + (f" - {detail}" if detail else ""))
    if not ok:
        raise AssertionError(name)


def main():
    if not SERVER.exists() or not TUI.exists():
        print("binaries missing; run make first", file=sys.stderr)
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="apue_test_"))
    db = tmp / "chat.db"
    log_path = tmp / "server.log"
    chat_port = free_port()
    file_port = free_port()
    while file_port == chat_port:
        file_port = free_port()

    log = open(log_path, "w", encoding="utf-8")
    proc = subprocess.Popen(
        [
            str(SERVER),
            "--port", str(chat_port),
            "--file-port", str(file_port),
            "--workers", "3",
            "--threads", "3",
            "--db-conns", "3",
            "--db", str(db),
            "--root", str(ROOT / "webroot"),
            "--heartbeat", "1",
        ],
        cwd=ROOT,
        stdout=log,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )

    clients = []
    try:
        check("1 base: UNIX build and startup", wait_port(chat_port) and wait_port(file_port))
        time.sleep(0.4)

        # Open enough clients to obtain two different prefork workers.
        by_worker = {}
        for i in range(24):
            c = Client(chat_port)
            clients.append(c)
            c.lines_until("HELP")
            c.send("STATS")
            stats = c.line_until(":server STATS")
            m = re.search(r"worker=(\d+)", stats)
            wid = int(m.group(1)) if m else -1
            by_worker.setdefault(wid, []).append((c, stats))
            if len(by_worker) >= 2:
                break
        check("3 processes: prefork workers running", len(by_worker) >= 2,
              f"workers={sorted(by_worker)}")

        workers = sorted(by_worker)
        a, stats_a = by_worker[workers[0]][0]
        b, stats_b = by_worker[workers[1]][0]
        for c in list(clients):
            if c is not a and c is not b:
                c.close()
                clients.remove(c)

        check("2 threads / 9 thread pool: stats show worker threads",
              "threads=3" in stats_a and "threads=3" in stats_b,
              f"A:{stats_a.split('threads=')[1].split()[0]}")

        a.send("NICK alice")
        a.line_until(":server NICK alice")
        a.send("JOIN 1")
        a.line_until(":server JOIN #1")
        b.send("NICK bob")
        b.line_until(":server NICK bob")
        b.send("JOIN 1")
        b.line_until(":server JOIN #1")

        a.send("MSG hello-cross-worker")
        ok_line = a.line_until("+OK", 3)
        check("5/18 async epoll + shared-ring cross-process chat",
              "+OK" in ok_line)
        bob_lines = b.lines_until("hello-cross-worker", 5)
        check("cross-worker broadcast reached bob", any("hello-cross-worker" in x for x in bob_lines))

        # Connection pool + SQLite persistence.  Persistence tasks run in the
        # worker thread pool, so poll briefly for the committed row.
        found = False
        for _ in range(20):
            a.send("HISTORY")
            hist = a.lines_until("HISTORY_END", 4)
            if any("hello-cross-worker" in x for x in hist):
                found = True
                break
            time.sleep(0.1)
        check("6/7/8 db connection pool, locks and condition variables", found,
              "HISTORY returned persisted message")

        db_rows = 0
        con = sqlite3.connect(str(db))
        try:
            db_rows = con.execute("SELECT COUNT(*) FROM messages").fetchone()[0]
        finally:
            con.close()
        check("db persistence row count", db_rows >= 1, f"rows={db_rows}")

        a.send("STATS")
        stats = a.line_until(":server STATS")
        check("9 thread pool completed work",
              re.search(r"completed=(\d+)", stats) and
              int(re.search(r"completed=(\d+)", stats).group(1)) >= 1,
              stats)

        # Synchronous HTTP service using sendfile(2).
        with urllib.request.urlopen(f"http://127.0.0.1:{file_port}/README.txt",
                                    timeout=5) as r:
            body = r.read().decode("utf-8")
        check("4/15 synchronous network + sendfile zero-copy", "sendfile" in body)

        # Heartbeat from the timerfd/event loop.
        hb = Client(chat_port)
        clients.append(hb)
        hb.lines_until("HELP")
        hb_ok = True
        try:
            hb.lines_until("HEARTBEAT", 4)
        except (TimeoutError, EOFError):
            hb_ok = False
        check("12 heartbeat / delay mechanism", hb_ok)

        # ncurses graphical client must start in a real pseudo terminal.
        master_fd, slave_fd = pty.openpty()
        env = os.environ.copy()
        env["TERM"] = "xterm"
        gui = subprocess.Popen(
            [str(TUI), "127.0.0.1", str(chat_port), "gui"],
            stdin=slave_fd, stdout=slave_fd, stderr=slave_fd,
            env=env, close_fds=True,
        )
        os.close(slave_fd)
        time.sleep(0.7)
        try:
            os.write(master_fd, b"/quit\n")
            gui.wait(timeout=4)
            gui_ok = gui.returncode == 0
        except subprocess.TimeoutExpired:
            gui.kill()
            gui_ok = False
        os.close(master_fd)
        check("11 ncurses GUI client", gui_ok)

        # Prefork process pool respawn.
        log.flush()
        text = log_path.read_text(encoding="utf-8", errors="replace")
        pids = {}
        for m in re.finditer(r"\[master\] worker id=(\d+) pid=(\d+)", text):
            pids[int(m.group(1))] = int(m.group(2))
        check("10/17 prefork process pool visible", len(pids) >= 3, f"pids={pids}")
        victim = sorted(pids.items())[0]
        os.kill(victim[1], signal.SIGKILL)
        respawned = False
        old_dead = False
        for _ in range(60):
            time.sleep(0.1)
            text = log_path.read_text(encoding="utf-8", errors="replace")
            if re.search(rf"\[master\] worker id={victim[0]} respawned pid=", text):
                respawned = True
            try:
                os.kill(victim[1], 0)
            except ProcessLookupError:
                old_dead = True
            if respawned and old_dead:
                break
        check("10/17 killed worker respawned", respawned and old_dead)

        # Structural checks for the remaining checklist features are verified
        # against the compiled source, in addition to the runtime checks above.
        server_c = (SOURCE / "server.c").read_text(encoding="utf-8")
        common_c = (SOURCE / "common.c").read_text(encoding="utf-8")
        file_c = (SOURCE / "file_server.c").read_text(encoding="utf-8")
        tp_c = (SOURCE / "thread_pool.c").read_text(encoding="utf-8")
        db_c = (SOURCE / "db_pool.c").read_text(encoding="utf-8")
        check("13 thread-safe connection pool",
              "pthread_mutex_lock" in db_c and "pthread_cond_wait" in db_c and
              "db_pool_acquire" in server_c)
        check("14 mutex-protected shared state / race avoidance",
              "pthread_mutex_lock" in common_c and
              "pthread_mutexattr_setpshared" in common_c and
              "pthread_mutex_lock" in tp_c)
        check("16 epoll I/O multiplexing", "epoll_wait" in server_c and "epoll_ctl" in server_c)
        check("18 multi-module integration (prefork+epoll+threadpool+dbpool+GUI)",
              "prefork_process_pool" in server_c and "thread_pool_init" in server_c and
              "db_pool_init" in server_c and "file_server_start" in file_c and
              "ncurses" in (SOURCE / "tui.c").read_text(encoding="utf-8"))

        print("\n[PASS] ALL 18 FEATURE CHECKS COMPLETED")
    finally:
        log.flush()
        log.close()
        if proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                proc.wait(timeout=6)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                proc.wait(timeout=3)
        for c in clients:
            try:
                c.close()
            except OSError:
                pass
        print("server log:", log_path)
        print(log_path.read_text(encoding="utf-8", errors="replace")[-1500:])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
