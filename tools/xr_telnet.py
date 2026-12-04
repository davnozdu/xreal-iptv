#!/usr/bin/env python3
"""Одна команда на очках через telnet 2223 (когда dropbear висит).
Использование: xr_telnet.py 'команда; команда'
Пароль берётся из ~/.xreal_pass."""
import socket
import sys
import time
import pathlib

HOST, PORT = "169.254.1.1", 2223
MARK = "__XR_DONE__"


def read_until(sock, needles, timeout=15):
    data = b""
    end = time.time() + timeout
    sock.settimeout(1.0)
    while time.time() < end:
        try:
            chunk = sock.recv(4096)
        except socket.timeout:
            continue
        if not chunk:
            break
        data += chunk
        for n in needles:
            if n in data:
                return data
    return data


def clean(data):
    # выкинуть IAC-переговоры
    out = bytearray()
    i = 0
    while i < len(data):
        if data[i] == 255 and i + 1 < len(data):
            cmd = data[i + 1]
            if cmd in (251, 252, 253, 254) and i + 2 < len(data):
                i += 3
                continue
            if cmd == 250:
                j = data.find(b"\xff\xf0", i)
                i = (j + 2) if j >= 0 else len(data)
                continue
            i += 2
            continue
        out.append(data[i])
        i += 1
    return out.decode("utf-8", "replace")


def main():
    cmd = " ".join(sys.argv[1:]) or "true"
    password = pathlib.Path.home().joinpath(".xreal_pass").read_text().strip()
    s = socket.create_connection((HOST, PORT), timeout=10)
    read_until(s, [b"login:"], 8)
    s.sendall(b"root\n")
    read_until(s, [b"assword:"], 8)
    s.sendall(password.encode() + b"\n")
    read_until(s, [b"#", b"$"], 8)
    s.sendall(("echo %s_START; %s; echo %s_END\n" % (MARK, cmd, MARK)).encode())
    data = b""
    s.settimeout(1.0)
    end = time.time() + 180
    while time.time() < end:
        try:
            chunk = s.recv(4096)
        except socket.timeout:
            continue
        if not chunk:
            break
        data += chunk
        if data.rstrip().endswith(MARK.encode() + b"_END"):
            break
    text = clean(data)
    # последняя пара маркеров — вывод, а не эхо команды
    if "_START" in text and "_END" in text:
        body = text.rsplit("_START", 1)[-1]
        body = body.rsplit("_END", 1)[0]
    else:
        body = text
    print(body.strip())
    s.sendall(b"exit\n")
    s.close()


if __name__ == "__main__":
    main()
