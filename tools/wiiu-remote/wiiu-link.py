#!/usr/bin/env python3
"""Drive a remote debug build through relay.py (the developer's side).

    wiiu-link.py [--relay URL] [--console NAME] COMMAND [ARGS]

    consoles                  who is connected to the relay
    info                      build, ROM and system of the console (JSON)
    state                     frame, game mode, area, room, Samus
    log                       the game's mzm-log.txt
    shot OUT.png [bottom]     the frame the game drew (TV, or the GamePad's bottom screen)
    display OUT.png [pad]     EXPERIMENTAL: the renderer's picture for the TV (or the GamePad),
                              read back before it is presented. It arrives in the GPU's tiled
                              layout, not in rows; the layout is still to be undone (Cemu's
                              copy of GPU memory is not reliable for fitting it: needs a capture
                              from a real Wii U)
    update FILE.wuhb          sends a build; the console puts it in place for its next launch
                              (the relay must run with --files)
    dump DIR [N]              VRAM, palettes, OAM, I/O, EWRAM, IWRAM of one frame, as
                              DIR/N-{vram,bgpltt,objpltt,oam,io}.bin (tools/scene-extend's
                              format, GBA byte order) plus N-ewram.bin / N-iwram.bin as the host keeps them
    keys BUTTONS [FRAMES]     hold A+B+LEFT... for FRAMES frames (default 1); NONE releases
    wait [SECONDS]            until a console answers

The relay defaults to http://127.0.0.1:8791 (relay.py on this machine). With a single
console connected, --console can be left out.
"""
import argparse
import json
import os
import struct
import sys
import time
import urllib.error
import urllib.request

BUTTONS = ['A', 'B', 'SELECT', 'START', 'RIGHT', 'LEFT', 'UP', 'DOWN', 'R', 'L']  # GBA KEYINPUT bits 0-9
HALFWORD_REGIONS = {'vram', 'bgpal', 'objpal', 'oam'}  # host-order u16 on a big-endian host
DUMP_NAMES = {'vram': 'vram', 'bgpal': 'bgpltt', 'objpal': 'objpltt', 'oam': 'oam', 'io': 'io',
              'ewram': 'ewram', 'iwram': 'iwram'}


def request(base, path, body=None, timeout=60):
    req = urllib.request.Request(base + path, data=body, method='POST' if body is not None else 'GET')
    if body is not None:
        req.add_header('Content-Type', 'application/json')
    admin = os.environ.get('RELAY_ADMIN_TOKEN')
    if admin:
        req.add_header('X-Admin', admin)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read(), r.headers.get('X-Result-Type', '')


def consoles(base):
    data, _ = request(base, '/a/consoles')
    return json.loads(data)


def pick_console(base, name):
    if name:
        return name
    cons = [c for c in consoles(base) if c['seen'] is not None and c['seen'] < 30]
    if len(cons) == 1:
        return cons[0]['name']
    if not cons:
        sys.exit('wiiu-link: no console has talked to the relay in the last 30 s')
    sys.exit('wiiu-link: several consoles connected, pick one with --console: ' + ', '.join(c['name'] for c in cons))


def command(base, console, cmd, args=None, timeout=60):
    body = json.dumps({'cmd': cmd, 'args': args or {}}).encode()
    try:
        return request(base, f'/a/cmd?console={console}&timeout={timeout}', body, timeout + 10)
    except urllib.error.HTTPError as e:
        sys.exit(f'wiiu-link: {cmd}: {e.code} {e.read().decode("utf-8", "replace")}')


def save_ppm_as(data, out):
    if out.lower().endswith('.ppm'):
        open(out, 'wb').write(data)
        return
    try:
        from PIL import Image
        import io
        Image.open(io.BytesIO(data)).save(out)
    except ImportError:
        out = os.path.splitext(out)[0] + '.ppm'
        open(out, 'wb').write(data)
    print(out)


def split_dump(data, folder, prefix):
    """MZMDUMP1, u8 big-endian host, u8 count, u16 pad, u32 frame (LE); then per region:
    12-byte NUL-padded name, u32 size (LE), the bytes as the host keeps them."""
    if data[:8] != b'MZMDUMP1':
        sys.exit('wiiu-link: not a dump')
    big, count, _, frame = struct.unpack_from('<BBHI', data, 8)
    pos = 16
    os.makedirs(folder, exist_ok=True)
    for _ in range(count):
        name = data[pos:pos + 12].rstrip(b'\0').decode()
        size, = struct.unpack_from('<I', data, pos + 12)
        blob = bytearray(data[pos + 16:pos + 16 + size])
        pos += 16 + size
        if big and name in HALFWORD_REGIONS:
            blob[0::2], blob[1::2] = blob[1::2], blob[0::2]
        path = os.path.join(folder, f'{prefix}-{DUMP_NAMES.get(name, name)}.bin')
        open(path, 'wb').write(blob)
        print(path)
    print(f'frame {frame}, {"big" if big else "little"}-endian host')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--relay', default=os.environ.get('RELAY_URL', 'http://127.0.0.1:8791'))
    ap.add_argument('--console', default=os.environ.get('RELAY_CONSOLE'))
    ap.add_argument('command')
    ap.add_argument('args', nargs='*')
    a = ap.parse_args()
    base = a.relay.rstrip('/')

    if a.command == 'consoles':
        print(json.dumps(consoles(base), indent=1))
        return
    if a.command == 'wait':
        limit = time.time() + float(a.args[0] if a.args else 120)
        while time.time() < limit:
            try:
                cons = [c for c in consoles(base) if c['seen'] is not None and c['seen'] < 15]
                if cons:
                    print(', '.join(c['name'] for c in cons))
                    return
            except OSError:
                pass
            time.sleep(1)
        sys.exit('wiiu-link: no console connected')

    con = pick_console(base, a.console)
    if a.command in ('info', 'state', 'log'):
        data, _ = command(base, con, a.command)
        sys.stdout.write(data.decode('utf-8', 'replace'))
        if not data.endswith(b'\n'):
            print()
    elif a.command == 'shot':
        if not a.args:
            sys.exit('wiiu-link: shot OUT.png [bottom]')
        data, _ = command(base, con, 'shot', {'screen': 'bottom' if 'bottom' in a.args[1:] else 'top'})
        save_ppm_as(data, a.args[0])
    elif a.command == 'display':
        if not a.args:
            sys.exit('wiiu-link: display OUT.png [pad]')
        data, rtype = command(base, con, 'display', {'screen': 'pad' if 'pad' in a.args[1:] else 'tv'})
        if rtype != 'ppm':
            sys.exit('wiiu-link: ' + data.decode('utf-8', 'replace'))
        save_ppm_as(data, a.args[0])
    elif a.command == 'update':
        if not a.args or not os.path.isfile(a.args[0]):
            sys.exit('wiiu-link: update FILE.wuhb')
        name = os.path.basename(a.args[0])
        with open(a.args[0], 'rb') as f:
            request(base, f'/a/file?name={name}', f.read(), 300)
        data, _ = command(base, con, 'update', {'name': name}, timeout=600)
        print(data.decode('utf-8', 'replace'))
    elif a.command == 'dump':
        if not a.args:
            sys.exit('wiiu-link: dump DIR [N]')
        data, _ = command(base, con, 'dump')
        split_dump(data, a.args[0], a.args[1] if len(a.args) > 1 else '01')
    elif a.command == 'keys':
        if not a.args:
            sys.exit('wiiu-link: keys BUTTONS [FRAMES]')
        mask = 0
        if a.args[0].upper() != 'NONE':
            for b in a.args[0].upper().split('+'):
                if b not in BUTTONS:
                    sys.exit(f'wiiu-link: unknown button {b} ({", ".join(BUTTONS)})')
                mask |= 1 << BUTTONS.index(b)
        frames = int(a.args[1]) if len(a.args) > 1 else 1
        data, _ = command(base, con, 'keys', {'mask': mask, 'frames': frames})
        print(data.decode('utf-8', 'replace'))
    else:
        sys.exit(f'wiiu-link: unknown command {a.command}')


if __name__ == '__main__':
    main()
