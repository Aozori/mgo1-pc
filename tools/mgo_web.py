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
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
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


class Handler(BaseHTTPRequestHandler):
    server_version = "mgo-web-local"

    def log_message(self, fmt, *a):
        pass

    def handle(self):
        try:
            super().handle()
        except ConnectionResetError:
            pass   # the game closes with shutdown() right after reading the answer

    def answer(self, body: bytes, ctype="text/plain"):
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def handle_any(self, extra: bytes = b""):
        parts = urlsplit(self.path)
        query = parse_qs(parts.query + ("&" + extra.decode("latin-1") if extra else ""), keep_blank_values=True, encoding="latin-1")
        q = {k: v[0] for k, v in query.items()}
        leaf = parts.path.rsplit("/", 1)[-1].split(".", 1)[0].lower()
        print(f"[web] {self.command} {parts.path} params={sorted(q)}", flush=True)
        try:
            if "policy" in self.path:
                body = ARGS.policy.read_bytes() if ARGS.policy.exists() else b"Local test server.\n"
                return self.answer(body)
            fn = {"reguser": reguser, "deluser": deluser, "chgpswd": chgpswd}.get(leaf)
            result = fn(q) if fn else "1"
        except Exception as e:
            print(f"[web]   error: {type(e).__name__}: {e}", file=sys.stderr, flush=True)
            result = "1"
        print(f"[web]   -> {result}", flush=True)
        self.answer(result.encode())

    def do_GET(self):
        self.handle_any()

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        self.handle_any(self.rfile.read(n) if n else b"")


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
    srv = ThreadingHTTPServer((ARGS.host, ARGS.port), Handler)
    print(f"[web] listening on {ARGS.host}:{ARGS.port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
