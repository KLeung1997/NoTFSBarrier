#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Mount the loopback server without exposing the session secret.

Usage: mount_private.py TOKEN_FILE VOLUME_NAME URL MOUNTPOINT

A secret in the URL is shown to every local process by `mount` and `ps`. Instead the secret is an HTTP
password, typed into `mount_webdav -i` over a private pseudo-terminal (its only documented way to take one).
Exit status: mount_webdav's own, or 1 with a message on stderr. The secret is never printed.
"""
import os, pty, select, signal, sys, termios, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.dont_write_bytecode = True
from ntfs_webdav import AUTH_USER, read_token_file

TIMEOUT = 60   # s, for the two prompts to appear


def mount(token, name, url, node, binary="/sbin/mount_webdav", timeout=TIMEOUT):
    """Returns (exit status, terminal output). Each answer is sent only after its prompt: the prompt code
    turns echo off and discards anything typed earlier. The timeout covers only the prompts: once the password
    is sent, mount_webdav has a background agent that would finish the mount even if we gave up, so we wait."""
    pid, fd = pty.fork()
    if pid == 0:
        try:
            t = termios.tcgetattr(0); t[3] &= ~termios.ECHO   # never echo, even before the prompt code says so
            termios.tcsetattr(0, termios.TCSANOW, t)
            os.execv(binary, [binary, "-S", "-i", "-v", name, url, node])
        finally:
            os._exit(127)
    answers = [(b"sername:", AUTH_USER), (b"assword:", token)]
    out, seen, end = b"", 0, time.monotonic() + timeout
    try:
        while not answers or time.monotonic() < end:
            if not select.select([fd], [], [], 0.2)[0]:
                continue
            try:
                d = os.read(fd, 4096)
            except OSError:      # EIO: the child closed the terminal
                d = b""
            if not d:
                st = os.waitpid(pid, 0)[1]
                return (os.WEXITSTATUS(st) if os.WIFEXITED(st) else 1), out
            out += d
            if answers and answers[0][0] in out[seen:]:
                seen = len(out)
                os.write(fd, answers.pop(0)[1].encode() + b"\n")
        os.kill(pid, signal.SIGKILL); os.waitpid(pid, 0)
        return 1, out + b"timed out waiting for the password prompt"
    finally:
        os.close(fd)


def main():
    if len(sys.argv) != 5:
        sys.exit("usage: mount_private.py TOKEN_FILE VOLUME_NAME URL MOUNTPOINT")
    try:
        token = read_token_file(sys.argv[1])
    except ValueError as e:
        sys.exit("token file: %s" % e)
    rc, out = mount(token, *sys.argv[2:])
    if rc:
        sys.stderr.write("exit status %d %s\n" % (rc, out.decode("utf-8", "replace").replace(token, "<token>").strip()))
    sys.exit(rc)


if __name__ == "__main__":
    main()
