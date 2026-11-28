#!/usr/bin/env python3
"""Relay between a remote debug build of the game and the developer.

The game never listens: a debug build built with REMOTE=1 and given a remote.txt
on its SD card connects out to this relay and asks it, over and over, whether
there is a command for it (HTTP long polling, so any HTTP tunnel can carry it).
The developer talks to the relay with wiiu-link.py. Everything the game sends is
also kept on disk, so a run nobody watched can be read afterwards.

    relay.py --tokens tokens.txt [--listen 127.0.0.1:8791] [--data DIR] [--files DIR]

tokens.txt holds one "name token" pair per line ('#' comments): the name says
which tester a console belongs to. Keep the file (and the tokens) out of the
repository; a token is all a console needs to talk to the relay.

Console side (header X-Token: <token>):
  POST /c/hello                 JSON about the build, the ROM and the system
  POST /c/poll                  waits up to POLL_WAIT s; 200 + a command, or 204
  POST /c/result?id=N&type=T    the answer to command N (T: text, json, ppm, dump, bin)
  GET  /c/file?name=F           a file from --files (a new build to install)

Developer side (only from this machine, or with header X-Admin: <--admin-token>):
  GET  /a/consoles              who is connected, when each was last seen
  POST /a/file?name=F           puts a file in --files for the consoles to fetch
  POST /a/cmd?console=NAME&timeout=S   body {"cmd": ..., "args": {...}}; waits for the answer
"""
import argparse
import json
import os
import queue
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

POLL_WAIT = 8.0            # seconds a poll is held open when there is nothing to do
MAX_BODY = 64 * 1024 * 1024
RESULT_EXT = {'text': 'txt', 'json': 'json', 'ppm': 'ppm', 'dump': 'dump', 'bin': 'bin'}


class Console:
    def __init__(self, name):
        self.name = name
        self.commands = queue.Queue()
        self.waiting = {}          # command id -> [threading.Event, result type, body]
        self.hello = None
        self.last_seen = 0.0
        self.lock = threading.Lock()


class Relay:
    def __init__(self, tokens, data_dir, files_dir, admin_token):
        self.tokens = tokens       # token -> name
        self.consoles = {}         # name -> Console
        self.data_dir = data_dir
        self.files_dir = files_dir
        self.admin_token = admin_token
        self.next_id = 1
        self.lock = threading.Lock()

    def console(self, name):
        with self.lock:
            if name not in self.consoles:
                self.consoles[name] = Console(name)
            return self.consoles[name]

    def new_id(self):
        with self.lock:
            i = self.next_id
            self.next_id += 1
            return i

    def keep(self, name, label, ext, body):
        """Every answer goes to DATA/<console>/<time>-<label>.<ext> as well."""
        folder = os.path.join(self.data_dir, name)
        os.makedirs(folder, exist_ok=True)
        stamp = time.strftime('%Y%m%d-%H%M%S')
        path = os.path.join(folder, f'{stamp}-{label}.{ext}')
        with open(path, 'wb') as f:
            f.write(body)
        return path


def load_tokens(path):
    tokens = {}
    with open(path, encoding='utf-8') as f:
        for line in f:
            line = line.split('#', 1)[0].strip()
            if not line:
                continue
            name, token = line.split(None, 1)
            if len(token) < 16:
                raise SystemExit(f'{path}: the token for {name} is too short (16 characters at least)')
            tokens[token.strip()] = name
    if not tokens:
        raise SystemExit(f'{path}: no tokens')
    return tokens


class Handler(BaseHTTPRequestHandler):
    relay = None  # set in main()
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):  # one line per request, without the noise of polls
        if '/c/poll' in self.path:
            return
        super().log_message(fmt, *args)

    def reply(self, code, body=b'', ctype='application/octet-stream', headers=None):
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if body:
            self.wfile.write(body)

    def body(self):
        n = int(self.headers.get('Content-Length') or 0)
        if n > MAX_BODY:
            raise ValueError('body too big')
        return self.rfile.read(n) if n else b''

    # --- who is asking ---------------------------------------------------------------
    def console_name(self):
        return self.relay.tokens.get(self.headers.get('X-Token', ''))

    def is_admin(self):
        if self.relay.admin_token and self.headers.get('X-Admin', '') == self.relay.admin_token:
            return True
        return self.client_address[0] in ('127.0.0.1', '::1') and not self.headers.get('X-Forwarded-For') \
            and not self.headers.get('Cf-Connecting-Ip') and not self.headers.get('Tailscale-Funnel-Request')

    # --- routes -------------------------------------------------------------------------
    def do_GET(self):
        url = urlparse(self.path)
        q = parse_qs(url.query)
        if url.path == '/c/file':
            name = self.console_name()
            if not name:
                return self.reply(403)
            fname = os.path.basename(q.get('name', [''])[0])
            path = os.path.join(self.relay.files_dir, fname) if self.relay.files_dir and fname else None
            if not path or not os.path.isfile(path):
                return self.reply(404)
            with open(path, 'rb') as f:
                return self.reply(200, f.read())
        if url.path == '/a/consoles':
            if not self.is_admin():
                return self.reply(403)
            now = time.time()
            out = [{'name': c.name, 'seen': round(now - c.last_seen, 1) if c.last_seen else None, 'hello': c.hello}
                   for c in self.relay.consoles.values()]
            return self.reply(200, json.dumps(out, indent=1).encode(), 'application/json')
        self.reply(404)

    def do_POST(self):
        url = urlparse(self.path)
        q = parse_qs(url.query)
        try:
            body = self.body()
        except ValueError:
            return self.reply(413)

        if url.path.startswith('/c/'):
            name = self.console_name()
            if not name:
                return self.reply(403)
            con = self.relay.console(name)
            con.last_seen = time.time()
            if url.path == '/c/hello':
                try:
                    con.hello = json.loads(body.decode('utf-8', 'replace') or '{}')
                except json.JSONDecodeError:
                    con.hello = {'raw': body.decode('utf-8', 'replace')}
                self.relay.keep(name, 'hello', 'json', body)
                print(f'[relay] {name} connected: {con.hello}', flush=True)
                return self.reply(200, b'{"ok":true}', 'application/json')
            if url.path == '/c/poll':
                try:
                    cmd = con.commands.get(timeout=POLL_WAIT)
                except queue.Empty:
                    return self.reply(204)
                return self.reply(200, json.dumps(cmd).encode(), 'application/json')
            if url.path == '/c/result':
                cid = int(q.get('id', ['0'])[0])
                rtype = q.get('type', ['bin'])[0]
                label = q.get('label', ['result'])[0]
                path = self.relay.keep(name, f'{cid:04d}-{label}', RESULT_EXT.get(rtype, 'bin'), body)
                with con.lock:
                    slot = con.waiting.get(cid)
                    if slot:
                        slot[1], slot[2] = rtype, body
                        slot[0].set()
                print(f'[relay] {name}: {label} #{cid} ({len(body)} bytes) -> {path}', flush=True)
                return self.reply(200, b'{"ok":true}', 'application/json')
            return self.reply(404)

        if url.path == '/a/file':
            # A build for the consoles to fetch with /c/file (wiiu-link.py update).
            if not self.is_admin():
                return self.reply(403)
            fname = os.path.basename(q.get('name', [''])[0])
            if not self.relay.files_dir or not fname:
                return self.reply(400, b'the relay was started without --files, or no name', 'text/plain')
            os.makedirs(self.relay.files_dir, exist_ok=True)
            with open(os.path.join(self.relay.files_dir, fname), 'wb') as f:
                f.write(body)
            print(f'[relay] file {fname} ({len(body)} bytes) ready for the consoles', flush=True)
            return self.reply(200, b'{"ok":true}', 'application/json')

        if url.path == '/a/cmd':
            if not self.is_admin():
                return self.reply(403)
            name = q.get('console', [''])[0]
            timeout = float(q.get('timeout', ['30'])[0])
            if name not in self.relay.consoles:
                return self.reply(404, f'no console called {name!r} has connected'.encode(), 'text/plain')
            con = self.relay.consoles[name]
            try:
                cmd = json.loads(body.decode('utf-8'))
            except json.JSONDecodeError:
                return self.reply(400, b'body must be JSON', 'text/plain')
            cid = self.relay.new_id()
            cmd = {'id': cid, 'cmd': cmd.get('cmd', ''), 'args': cmd.get('args', {})}
            slot = [threading.Event(), None, None]
            with con.lock:
                con.waiting[cid] = slot
            con.commands.put(cmd)
            ok = slot[0].wait(timeout)
            with con.lock:
                con.waiting.pop(cid, None)
            if not ok:
                return self.reply(504, f'no answer to {cmd["cmd"]} #{cid} in {timeout:g} s'.encode(), 'text/plain')
            return self.reply(200, slot[2], 'application/octet-stream', {'X-Result-Type': slot[1]})
        self.reply(404)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--listen', default='127.0.0.1:8791', help='address:port (default 127.0.0.1:8791)')
    ap.add_argument('--tokens', required=True, help='file of "name token" lines (keep it out of git)')
    ap.add_argument('--data', default='relay-data', help='where every answer is kept')
    ap.add_argument('--files', default=None, help='folder the consoles may download from (/c/file)')
    ap.add_argument('--admin-token', default=os.environ.get('RELAY_ADMIN_TOKEN'),
                    help='lets /a/ be used from other machines (default: only from this one)')
    args = ap.parse_args()

    host, port = args.listen.rsplit(':', 1)
    Handler.relay = Relay(load_tokens(args.tokens), args.data, args.files, args.admin_token)
    # Never share the port: on Windows SO_REUSEADDR lets another server keep answering on it.
    ThreadingHTTPServer.allow_reuse_address = False
    server = ThreadingHTTPServer((host, int(port)), Handler)
    server.daemon_threads = True
    print(f'[relay] listening on {host}:{port}, data in {os.path.abspath(args.data)}', flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
