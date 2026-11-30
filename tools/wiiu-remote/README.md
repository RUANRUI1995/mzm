# wiiu-remote: debugging a tester's console from here

For bugs that only show on someone else's hardware (the Wii U builds: Cemu does not
emulate the caches, uninitialised memory or real timing). A debug build connects **out**
to a relay; the developer talks to the relay. Nothing listens on the console and the
tester opens no ports.

```
console (debug build + remote.txt)    --HTTP polls-->  relay.py  <--  wiiu-link.py (developer)
```

## Pieces

| File | What |
|---|---|
| `relay.py` | The relay. Python standard library only. Keeps every answer under `--data`. |
| `wiiu-link.py` | The developer's side: `info`, `state`, `log`, `shot`, `dump`, `keys`, `update`, `display` (experimental), `consoles`, `wait`. |
| `platform/pc/source/port_remote.c` | The game's side, built only into the debug build, `make OS_TARGET=wiiu DEBUG_TOOLS=1` (or `REMOTE=1`). |

`update FILE.wuhb` uploads a build to the relay (started with `--files`) and has the console put
it in place for its next launch, checked by reading it back (Cemu cannot replace the WUHB it is
running: there the build stays as `mzm-wiiu.wuhb.part` and the command says so).

The Wii U builds also log a `[CRC]` line every 300 frames and on each game mode change (EWRAM,
IWRAM, VRAM, palettes, OAM, I/O and the PPU's picture): the same replay on a real Wii U and on
Cemu gives the same lines until the first frame where they part.

`dump` writes `N-{vram,bgpltt,objpltt,oam,io}.bin` in GBA byte order, the format of
`tools/scene-extend/gba_dump.py`, plus `N-ewram.bin` / `N-iwram.bin` as the host keeps them.

## Nothing secret in the repository or in a published build

- Published builds are made without `DEBUG_TOOLS=1` or `REMOTE=1`: the code is not in them.
- A debug build stays off unless the game's folder holds `remote.txt`
  (`sd:/wiiu/apps/mzm/remote.txt`), sent to the tester privately:

  ```
  url=https://<the relay's address>
  token=<this tester's token>
  ```

- The relay reads its tokens from a file kept outside git (`--tokens`, one `name token`
  per line, 16 characters at least). A console without a valid token gets 403; a token can
  be withdrawn by deleting its line and restarting the relay.
- The developer's endpoints (`/a/...`) answer only to the relay's own machine, never to a
  request that came through a tunnel, unless `--admin-token` is set and sent.
- The game never writes the relay's address to its log (testers post logs).
- While connected, the GamePad shows a REMOTE DEBUG notice; deleting `remote.txt` turns it off.

## Running it

On this machine, for Cemu (its sockets go through the PC):

```sh
python relay.py --tokens ../../../mzm-wiiu-test/relay/tokens.txt --data ../../../mzm-wiiu-test/relay/data
# remote.txt in Cemu's sdcard/wiiu/apps/mzm/: url=http://127.0.0.1:8791 and the token
python wiiu-link.py wait && python wiiu-link.py state
```

For a tester's console, the same relay on an always-on machine published through a tunnel
(Tailscale Funnel, Cloudflare Tunnel), so the home address and ports stay hidden; the
developer runs `wiiu-link.py` there (SSH) or points `--relay` at it with `RELAY_ADMIN_TOKEN`.
