#!/usr/bin/env python3
"""Speed test over the Thunderbolt bridge. Nothing to install on the other computer: Windows 10 and later have curl.

    python3 tools/speed.py               # waits on the address of bridge0, prints the commands for the other side
    python3 tools/speed.py 127.0.0.1     # another address, e.g. to see how fast this script itself is

It only sends zeros and throws away what it gets, no files are involved. Ctrl-C ends it.
"""
import socket, subprocess, sys, threading, time

PORT, GIB = 5210, 1 << 30
SIZE = 8 * GIB
CHUNK = bytes(1 << 20)


class Together:
    """Adds up transfers that overlap, for one line with the total."""
    lock, active, count, n, start = threading.Lock(), 0, 0, 0, 0.0

    @classmethod
    def begin(cls):
        with cls.lock:
            if not cls.active:
                cls.count, cls.n, cls.start = 0, 0, time.time()
            cls.active += 1
            cls.count += 1

    @classmethod
    def end(cls, n):
        with cls.lock:
            cls.n += n
            cls.active -= 1
            if not cls.active and cls.count > 1:
                rate(f"== {cls.count} connections together", cls.n, time.time() - cls.start)


def rate(what, n, t):
    print(f"{what}: {n / GIB:.2f} GiB in {t:.2f} s = {n / t / 1e6:.0f} MB/s ({n * 8 / t / 1e9:.2f} Gb/s)", flush=True)


def serve(c, peer):
    try:
        c.settimeout(20)
        head = b""
        while b"\r\n\r\n" not in head and len(head) < 65536:
            got = c.recv(65536)
            if not got:
                return
            head += got
        head, _, body = head.partition(b"\r\n\r\n")
        lines = head.decode("latin1").split("\r\n")
        fields = {k.strip().lower(): v.strip() for k, _, v in (l.partition(":") for l in lines[1:])}
        if lines[0].startswith("GET"):
            c.sendall(f"HTTP/1.1 200 OK\r\nContent-Length: {SIZE}\r\nConnection: close\r\n\r\n".encode())
            start, n = time.time(), 0
            Together.begin()
            try:
                while n < SIZE:
                    c.sendall(CHUNK)
                    n += len(CHUNK)
                rate(f"NUC -> {peer}", n, time.time() - start)
            finally:
                Together.end(n)
        elif lines[0].startswith("PUT"):
            want = int(fields.get("content-length", 0))
            if fields.get("expect"):
                c.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
            buf, n, start = bytearray(1 << 20), len(body), time.time()
            Together.begin()
            try:
                while n < want:
                    k = c.recv_into(buf)
                    if not k:
                        break
                    n += k
                rate(f"{peer} -> NUC", n, time.time() - start)
            finally:
                Together.end(n)
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
    except OSError as e:
        print(f"{peer}: {e}", flush=True)
    finally:
        c.close()


def main():
    ip = sys.argv[1] if len(sys.argv) > 1 else subprocess.run(
        ["ipconfig", "getifaddr", "bridge0"], capture_output=True, text=True).stdout.strip()
    if not ip:
        sys.exit("bridge0 has no address: is the other computer connected?")
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind((ip, PORT))                 # this address only, not the other networks
    except OSError as e:
        sys.exit(f"{ip}:{PORT}: {e.strerror}. If this script is already running in another window, just use that one.")
    s.listen(16)
    url = f"http://{ip}:{PORT}/"
    print(f"waiting on {ip}:{PORT}. On Windows, in the command prompt, one after the other:\n\n"
          f"  NUC to Windows, 1 and 4 connections:\n"
          f"    curl -o NUL {url}\n"
          f"    curl -Z --parallel-immediate{f' -o NUL {url}' * 4}\n\n"
          f"  Windows to NUC, 1 and 4 connections:\n"
          f"    fsutil file createnew %TEMP%\\tb.bin {4 * GIB}\n"
          f"    curl -T %TEMP%\\tb.bin {url}\n"
          f"    curl -Z --parallel-immediate{f' -T %TEMP%{chr(92)}tb.bin {url}' * 4}\n"
          f"    del %TEMP%\\tb.bin\n", flush=True)
    try:
        while True:
            c, peer = s.accept()
            threading.Thread(target=serve, args=(c, peer[0]), daemon=True).start()
    except KeyboardInterrupt:
        print()


main()
