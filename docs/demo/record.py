#!/usr/bin/env python3
"""Records the crash demo: a real terminal session, typed by this script.

  make && docs/demo/record.py docs/demo/crash-demo.cast
  asciinema play docs/demo/crash-demo.cast

The output is an asciicast v2 file. Nothing in it is staged: the shell is really
killed with SIGKILL in the middle of a transaction, and walrus-crash is really run.
crash-demo.gif shows the same recording; a tool such as agg can turn a new one into a GIF.
"""
import json
import os
import pty
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time

COLS, ROWS = 112, 27


class Terminal:
    def __init__(self, path, cwd):
        self.out = open(path, "w")
        self.out.write(json.dumps({"version": 2, "width": COLS, "height": ROWS,
                                   "title": "walrusdb survives kill -9"}) + "\n")
        self.start = time.monotonic()
        self.seen = ""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(cwd)
            env = {"PATH": os.environ["PATH"], "TERM": "xterm", "PS1": "$ ", "HOME": cwd}
            os.execvpe("bash", ["bash", "--norc", "--noprofile"], env)
        subprocess.run(["stty", "cols", str(COLS), "rows", str(ROWS)], stdin=self.fd, check=True)

    def pump(self, seconds):
        """Record what the terminal shows for some time."""
        end = time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            if select.select([self.fd], [], [], left)[0]:
                data = os.read(self.fd, 65536).decode(errors="replace")
                self.seen += data
                self.out.write(json.dumps([round(time.monotonic() - self.start, 3), "o", data]) + "\n")

    def wait_for(self, text, timeout=300):
        end = time.monotonic() + timeout
        while text not in self.seen:
            if time.monotonic() > end:
                sys.exit(f"never saw {text!r}")
            self.pump(0.05)

    def type(self, line, prompt, pause=0.9):
        """Type a line, then wait for the next prompt."""
        for c in line:
            os.write(self.fd, c.encode())
            self.pump(0.035)
        self.pump(0.25)
        self.seen = ""
        os.write(self.fd, b"\n")
        self.wait_for(prompt)
        self.pump(pause)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    cwd = tempfile.mkdtemp(prefix="walrus-demo-")
    for tool in ("walrus-shell", "walrus-crash"):
        shutil.copy(f"{root}/build/{tool}", cwd)
    t = Terminal(sys.argv[1], cwd)
    t.pump(0.5)
    t.type("# A transaction is half done when the database gets killed.", "$ ", 0.4)
    t.type("./walrus-shell demo.db", "walrus> ")
    t.type('put user:42 {"name":"Asha"}', "walrus> ")
    t.type("begin", "walrus*> ", 0.5)
    t.type('put user:42 {"name":"Ravi"}', "walrus*> ", 0.5)
    t.type(".sync", "walrus*> ")  # so that even the uncommitted value is in the data file
    victim = subprocess.run(["pgrep", "-n", "-f", "walrus-shell demo.db"], check=True, capture_output=True, text=True)
    t.seen = ""
    os.kill(int(victim.stdout), signal.SIGKILL)
    t.wait_for("$ ")
    t.pump(1)
    t.type("# That was kill -9 from outside. Now open it again.", "$ ", 0.4)
    t.type("./walrus-shell demo.db", "walrus> ", 1.5)
    t.type("get user:42", "walrus> ", 1.5)
    t.type(".exit", "$ ", 0.5)
    t.type("# Now 50 times under load, with random kills, checking everything each time.", "$ ", 0.4)
    t.type("./walrus-crash --runs 50 --dir crash.db", "nothing half done", 4)
    os.write(t.fd, b"exit\n")
    t.out.close()
    os.waitpid(t.pid, 0)
    shutil.rmtree(cwd)


if __name__ == "__main__":
    main()
