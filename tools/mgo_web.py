"""Local stand-in for the mgops web scripts (web.zip: router/reguser/chgpswd/
deluser/policy), so the game's web requests can be answered without PHP.

The game builds URLs from its web base (runtime option --web-base, e.g.
http://127.0.0.1/us/mgs3/) and sends account requests as query strings:
    reguser?name=&passwd=&pname=     create account   -> "0" ok / "1" error
    chgpswd?name=&passwd=&pswdnew=   change password
    deluser?name=&passwd=            delete account
    ...policy...                     terms text (server/web/policy.txt)
Anything else answers "1", like the original router.

Passwords are stored the way mgops' login check expects:
md5(name + 16-byte salt + passwd) as hex (the salt the server sends in 0x3002).
The database is reached through the MariaDB command-line client; every value
goes in as a hex literal, so no quoting issues. Query strings (which contain
passwords) are never logged, only the endpoint and parameter names.

    python -I tools/mgo_web.py --mariadb server/mariadb/bin/mariadb.exe \
        --password-file server/mgops.pw [--port 80]
"""
import argparse
import hashlib
import os
import subprocess
import sys
import socket
import socketserver
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

SALT = bytes.fromhex("84bdb8cfad46dd6e424ae4d8d26a12f3")
ARGS = None


def hexlit(s: str) -> str:
    return "0x" + s.encode("latin-1", "replace").hex() if s else "''"


def sql(query: str) -> list[str]:
    cmd = [ARGS.mariadb, "-h127.0.0.1", f"-u{ARGS.db_user}", "-N", "-B", ARGS.db, "-e", query]
    env = dict(os.environ, MYSQL_PWD=ARGS.db_pass)   # not on the command line
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if r.returncode:
        print(f"[web] database error: {r.stderr.strip()}", file=sys.stderr, flush=True)
        raise RuntimeError("db")
    return [l for l in r.stdout.splitlines() if l]


def pwhash(name: str, passwd: str) -> str:
    return hashlib.md5(name.encode("latin-1", "replace") + SALT + passwd.encode("latin-1", "replace")).hexdigest()


def reguser(q):
    name, passwd, pname = q.get("name"), q.get("passwd"), q.get("pname")
    if name is None or passwd is None or pname is None:
        return "1"
    if sql(f"SELECT id FROM users WHERE username={hexlit(name)} OR displayname={hexlit(pname)}"):
        return "1"
    sql(f"INSERT INTO users(username,displayname,password,alt_display) VALUES({hexlit(name)},{hexlit(pname)},{hexlit(pwhash(name, passwd))},'')")
    return "0"


def chgpswd(q):
    name, passwd, new = q.get("name"), q.get("passwd"), q.get("pswdnew")
    if name is None or passwd is None or new is None:
        return "1"
    old_h = pwhash(name, passwd)
    if len(sql(f"SELECT id FROM users WHERE username={hexlit(name)} AND password={hexlit(old_h)}")) != 1:
        return "1"
    sql(f"UPDATE users SET password={hexlit(pwhash(name, new))} WHERE username={hexlit(name)} AND password={hexlit(old_h)} LIMIT 1")
    return "0"


def deluser(q):
    name, passwd = q.get("name"), q.get("passwd")
    if name is None or passwd is None:
        return "1"
    sql(f"DELETE FROM users WHERE username={hexlit(name)} AND password={hexlit(pwhash(name, passwd))}")
    return "0"


SHOWN_HEADERS = {"host", "content-length", "content-type", "user-agent", "connection", "accept",
                 "accept-encoding", "accept-language", "cache-control", "pragma", "transfer-encoding", "expect"}


def outline_params(qs: str) -> str:
    """name=<len> for each parameter: never the values (they hold passwords)."""
    out = []
    for part in qs.split("&"):
        if not part:
            continue
        k, _, v = part.partition("=")
        out.append(f"{k}=<{len(v)}>")
    return "&".join(out)


class Handler(socketserver.StreamRequestHandler):
    """A small HTTP/1.x server written for the game's own client: reads with a
    time limit (a request that never completes is still answered and logged),
    and logs an outline of each request without any parameter values."""

    timeout = 5

    def read_request(self):
        data = b""
        try:
            while b"\r\n\r\n" not in data and b"\n\n" not in data and len(data) < 65536:
                chunk = self.connection.recv(4096)
                if not chunk:
                    break
                data += chunk
        except (socket.timeout, OSError):
            pass
        sep = b"\r\n\r\n" if b"\r\n\r\n" in data else (b"\n\n" if b"\n\n" in data else None)
        head, body = (data.split(sep, 1) if sep else (data, b""))
        lines = head.decode("latin-1").replace("\r\n", "\n").split("\n")
        headers = {}
        for line in lines[1:]:
            k, _, v = line.partition(":")
            if k.strip():
                headers[k.strip().lower()] = v.strip()
        want = int(headers.get("content-length", "0") or 0) if headers.get("content-length", "0").isdigit() else 0
        if headers.get("expect", "").lower() == "100-continue" and len(body) < want:
            # The client holds the body back until the server agrees to take it.
            try:
                self.connection.sendall(b"HTTP/1.1 100 Continue\r\n\r\n")
            except OSError:
                pass
        try:
            while len(body) < want:
                chunk = self.connection.recv(4096)
                if not chunk:
                    break
                body += chunk
        except (socket.timeout, OSError):
            pass
        return lines[0] if lines else "", headers, body, sep is not None, want

    def handle(self):
        self.connection.settimeout(self.timeout)
        line, headers, body, complete, want = self.read_request()
        words = line.split()
        method = words[0] if words else "?"
        target = words[1] if len(words) > 1 else "/"
        version = words[2] if len(words) > 2 else "(none)"
        parts = urlsplit(target)
        hdrs = ", ".join(f"{k}: {v}" if k in SHOWN_HEADERS else f"{k}: <{len(v)}>" for k, v in headers.items())
        body_outline = outline_params(body.decode("latin-1")) if "=" in body.decode("latin-1") else f"<{len(body)} bytes>"
        print(f"[web] {method} {parts.path} {version} query[{outline_params(parts.query)}]"
              f"{'' if complete else ' (headers incomplete after 5 s)'}", flush=True)
        if hdrs:
            print(f"[web]   headers: {hdrs}", flush=True)
        if body or want:
            print(f"[web]   body: {body_outline} (content-length {want})", flush=True)
        query = parse_qs(parts.query + ("&" + body.decode("latin-1") if body else ""), keep_blank_values=True, encoding="latin-1")
        q = {k: v[0] for k, v in query.items()}
        leaf = parts.path.rsplit("/", 1)[-1].split(".", 1)[0].lower()
        try:
            if "policy" in target:
                answer = ARGS.policy.read_bytes() if ARGS.policy.exists() else b"Local test server.\n"
            else:
                fn = {"reguser": reguser, "deluser": deluser, "chgpswd": chgpswd}.get(leaf)
                result = fn(q) if fn else "1"
                print(f"[web]   -> {result}", flush=True)
                answer = result.encode()
        except Exception as e:
            print(f"[web]   error: {type(e).__name__}: {e}", file=sys.stderr, flush=True)
            answer = b"1"
        reply_version = "HTTP/1.1" if version == "HTTP/1.1" else "HTTP/1.0"
        head = (f"{reply_version} 200 OK\r\nContent-Type: text/plain\r\nContent-Length: {len(answer)}\r\n"
                f"Connection: close\r\n\r\n").encode()
        try:
            self.connection.sendall(head + answer)
        except OSError:
            pass


class Server(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = False


def main():
    global ARGS
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--mariadb", required=True)
    ap.add_argument("--db", default="mgops")
    ap.add_argument("--db-user", default="mgops")
    ap.add_argument("--password-file", required=True)
    ap.add_argument("--policy", type=Path, default=Path("server/web/policy.txt"))
    ARGS = ap.parse_args()
    ARGS.db_pass = Path(ARGS.password_file).read_text().strip()
    ARGS.mariadb = str(Path(ARGS.mariadb).resolve())   # CreateProcess wants a full path
    srv = Server((ARGS.host, ARGS.port), Handler)
    print(f"[web] listening on {ARGS.host}:{ARGS.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
