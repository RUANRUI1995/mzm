#!/usr/bin/env python3
"""Generate the RetroAchievements IWRAM address map for the 3DS port.

RetroAchievements addresses GBA memory as IWRAM at 0x0000-0x7fff (GBA
0x03000000) followed by EWRAM from 0x8000 (GBA 0x02000000).  EWRAM is easy:
platform/3ds/ewram_symbols.ld already places the decomp's EWRAM globals at
their real offsets inside gEwram, so gEwram[addr - 0x8000] is genuinely the
right byte.

IWRAM is not.  Its globals are ordinary C variables in src/globals1.c and
src/globals2.c, placed by the host compiler wherever it likes, so an RA
IWRAM address means nothing on its own.  This script pairs each of them with
its address on the GBA, so the RA memory-read callback can translate one
into the other.  It emits platform/3ds/source/port_ra_iwram_map.c, which is
committed: the generator needs the matching GBA build and a cross compiler,
a plain 3DS build needs neither.

The GBA addresses are read from the linker map of the matching GBA build
(`make` at the repository root writes mzm_us.map; the EU and JP builds lay
IWRAM out identically).  They are not reconstructed: an earlier version of
this script rebuilt the layout from declaration order and alignment rules,
and got 282 of 360 variables wrong by 1 to 290 bytes -- the in-game timer,
the Chozodia alarm, the sprite array and the ending results among them --
which is what kept several achievements from ever unlocking (#41).

Sizes come from this build: a probe translation unit is compiled with the
3DS flags and asked for sizeof of every variable, read back out of the
object file.  Where a variable is larger here than the gap the GBA leaves
before the next one, the entry is trimmed to that gap and reported: those
are structs whose fields may not line up inside, and an achievement that
reads one of those fields would need a per-field mapping.

The result is checked against RetroAchievements' own public code notes
(dorequest.php?r=codenotes2), which describe ~120 of these addresses in
English, in two ways:

  * no noted address may land in padding between two variables -- notes
    describe real state, so a note in a gap means something is off;
  * every pairing in EXPECTED, read off the notes by hand, must hold.

Both are hard errors.

Usage (after `make` has built the matching GBA ROM):
    DEVKITARM=/opt/devkitpro/devkitARM python3 tools/gen_ra_iwram_map.py [--gba-map mzm_us.map]
"""

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GLOBALS = ["src/globals1.c", "src/globals2.c"]
OUT_C = "platform/3ds/source/port_ra_iwram_map.c"
NOTES_URL = "https://retroachievements.org/dorequest.php?r=codenotes2&g=534"

IWRAM_SIZE = 0x8000

# Pairings read directly off the code notes.  These are the assertions that
# make the reconstruction checkable rather than plausible.
EXPECTED = {
    0x0002: "gFrameCounter16Bit",      # [16-bit] Frame Counter from Boot
    0x0004: "gStereoFlag",             # [8-bit] Sound Option
    0x0005: "gSubGameModeStage",       # [8-bit] Pause Menu Transition State
    0x0014: "gFileScreenOptionsUnlocked",  # [8-bit] Gallery Unlocks
    0x0020: "gLanguage",               # [8-bit] Language
    0x0024: "gGameCompletion",         # Completed Game Map switch
    0x002C: "gDifficulty",             # [8-bit] Difficulty
    0x0030: "gMusicTrackInfo",         # Current Room's Music
    0x004A: "gHideHud",                # [8-bit] HUD Visibility Flag
    0x0054: "gCurrentArea",            # [8-bit] Area ID
    0x0055: "gCurrentRoom",            # [8-bit] Room ID
    0x0058: "gDisplayLocationText",    # Room Pop-up
    0x0059: "gMinimapX",               # [8-bit] Minimap Horizontal Coordinate
    0x005A: "gMinimapY",               # [8-bit] Minimap Vertical Coordinate
    0x0063: "gNumberOfItemsCollected", # [8-bit] Items collected in Brinstar
    0x0150: "gInGameTimer",            # [8-bit] In-Game Timer - Hours
    0x01A8: "gAlarmTimer",             # [16-bit] Chozodia Alert Timer
    0x01AC: "gSpriteData",             # Entity Array
    0x095C: "gCurrentEscapeStatus",    # [8-bit] Escape Timer Flag
    0x095E: "gEscapeTimerDigits",      # [8-bit] Escape Timer - 1st Digit of Centiseconds
    0x0C70: "gMainGameMode",           # [8-bit] Game State
    0x137C: "gButtonInput",            # [8-bit] Input Map
    0x137E: "gPreviousButtonInput",    # [16-bit] Input Map Copy
    0x1380: "gChangedInput",           # [16-bit] Input Map Single Frame
    0x13D4: "gSamusData",              # [8-bit] Samus Pose
    0x13F4: "gSamusDataCopy",          # [8-bit] Previous Animation State
    0x1414: "gSamusWeaponInfo",        # [8-bit] L-Aiming State
    0x1530: "gEquipment",              # [16-bit] Maximum Energy
}

# Noted addresses that legitimately do not describe the variable they sit in.
NOTE_EXCEPTIONS = {
    # A header the note author left on the first address ("Credit to @Brian
    # and Ghal416 for the original code notes"), not a description of 0x0000.
    0x0000,
}


def parse_declarations(path):
    """Variable names carrying IWRAM_DATA, in source order.

    Every conditional in these two files is `#ifdef RAM_PADDING`, which the
    3DS build defines (include/config.h, and MODERN is off), so the
    declarations can be taken as they come.
    """
    names = []
    with open(os.path.join(ROOT, path), encoding="utf-8") as handle:
        for line in handle:
            if not line.startswith("IWRAM_DATA"):
                continue
            decl = line[len("IWRAM_DATA"):].split("=")[0].split(";")[0].split("[")[0]
            identifiers = re.findall(r"[A-Za-z_][A-Za-z0-9_]*", decl)
            if not identifiers:
                raise SystemExit("cannot read a name out of: " + line.rstrip())
            names.append(identifiers[-1])
    return names


def probe_metrics(names, cc, cflags):
    """sizeof/__alignof__ per variable, straight from the cross compiler."""
    build = os.path.join(ROOT, "platform/3ds/build/ra_probe")
    os.makedirs(build, exist_ok=True)

    # The probe includes the two translation units whole rather than just
    # their headers: the padding variables (gUnk_300000C and friends) are
    # declared nowhere else, and they take up space like any other.
    body = ['#include "%s"' % os.path.join(ROOT, path).replace("\\", "/") for path in GLOBALS]
    body += ["", "const unsigned rc_probe[] = {"]
    for name in names:
        body.append("    (unsigned)sizeof(%s), (unsigned)__alignof__(%s),"
                    " (unsigned)__builtin_classify_type(%s)," % (name, name, name))
    body.append("};")

    src = os.path.join(build, "probe.c")
    with open(src, "w", encoding="utf-8") as handle:
        handle.write("\n".join(body) + "\n")

    obj = os.path.join(build, "probe.o")
    subprocess.run([cc] + cflags + ["-c", src, "-o", obj], check=True)

    raw = os.path.join(build, "probe.bin")
    objcopy = os.path.join(os.path.dirname(cc), "arm-none-eabi-objcopy")
    subprocess.run([objcopy, "-O", "binary", "--only-section=.rodata", obj, raw], check=True)
    with open(raw, "rb") as handle:
        data = handle.read()

    want = len(names) * 12
    if len(data) < want:
        raise SystemExit("probe produced %d bytes, expected %d" % (len(data), want))
    values = struct.unpack("<%dI" % (want // 4), data[:want])
    return {name: values[i * 3:i * 3 + 3] for i, name in enumerate(names)}


def load_gba_map(path):
    """IWRAM symbol -> offset, from the GBA build's linker map."""
    offsets = {}
    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            match = re.match(r"\s+0x(030[0-9a-fA-F]{5})\s+([A-Za-z_]\w*)\s*$", line)
            if match:
                offsets.setdefault(match.group(2), int(match.group(1), 16) - 0x03000000)
    if not offsets:
        raise SystemExit("no IWRAM symbols in %s: is it the GBA build's map?" % path)
    return offsets


def lay_out(names, metrics, gba):
    """Each variable at its GBA address, with this build's size."""
    missing = [name for name in names if name not in gba]
    if missing:
        raise SystemExit("not in the GBA map: " + ", ".join(missing))

    # A name declared in both branches of an #ifdef is still one variable.
    layout = sorted((gba[name], metrics[name][0], name) for name in dict.fromkeys(names))
    if layout[-1][0] + layout[-1][1] > IWRAM_SIZE:
        raise SystemExit("layout overflows IWRAM")

    trimmed = []
    for index, (offset, size, name) in enumerate(layout):
        if index + 1 < len(layout):
            gap = layout[index + 1][0] - offset
            if size > gap:
                print("note: %s is %d bytes here but %d on the GBA; mapped as %d"
                      % (name, size, gap, gap), file=sys.stderr)
                size = gap
        if size > 0:
            trimmed.append((offset, size, name))
    return trimmed


def load_notes(path):
    if path:
        with open(path, encoding="utf-8") as handle:
            payload = json.load(handle)
    else:
        with urllib.request.urlopen(NOTES_URL, timeout=60) as response:
            payload = json.loads(response.read().decode("utf-8"))
    if not payload.get("Success"):
        raise SystemExit("code notes request failed: %r" % payload)
    return payload["CodeNotes"]


def check(layout, notes):
    """Fail if the reconstruction disagrees with the published code notes."""
    spans = sorted((off, off + max(size, 1), name) for off, size, name in layout)
    starts = {}
    for offset, _, name in layout:
        starts.setdefault(offset, name)

    problems = []
    for address, name in sorted(EXPECTED.items()):
        got = starts.get(address)
        if got != name:
            problems.append("0x%04x: expected %s to start here, found %s"
                            % (address, name, got or "padding"))

    checked = 0
    for note in notes:
        address = int(note["Address"], 16)
        if address >= IWRAM_SIZE or address in NOTE_EXCEPTIONS:
            continue
        if not any(start <= address < end for start, end, _ in spans):
            problems.append("0x%04x: falls in padding, but is documented as %r"
                            % (address, note["Note"].splitlines()[0][:60]))
            continue
        checked += 1
    return checked, problems


def emit(layout, checked, out_path):
    lines = [
        "/* GENERATED by tools/gen_ra_iwram_map.py -- do not edit by hand.",
        " *",
        " * Maps a RetroAchievements IWRAM address (GBA 0x03000000 + offset) onto",
        " * the decomp global that lives there, so rcheevos reads the same bytes the",
        " * achievement author was looking at.  The addresses come from the GBA",
        " * build's linker map; regenerate with:",
        " *",
        " *     make && DEVKITARM=/opt/devkitpro/devkitARM python3 tools/gen_ra_iwram_map.py",
        " *",
        " * Agrees with %d RetroAchievements code notes as of generation." % checked,
        " */",
        "",
        '#include "port_ra_iwram_map.h"',
        "",
    ]
    for _, size, name in layout:
        if size:
            lines.append("extern unsigned char %s[];" % name)
    lines += [
        "",
        "/* Sorted by address, so a lookup can binary-search it. */",
        "const PortRaIwramEntry gPortRaIwramMap[] = {",
    ]
    for offset, size, name in layout:
        if size:
            lines.append("    { 0x%04x, %u, %s }," % (offset, size, name))
    lines += [
        "};",
        "",
        "const unsigned int gPortRaIwramMapCount =",
        "    (unsigned int)(sizeof(gPortRaIwramMap) / sizeof(gPortRaIwramMap[0]));",
        "",
    ]
    with open(out_path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write("\n".join(lines))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--notes", help="local copy of the codenotes2 JSON")
    parser.add_argument("--cc", default=os.environ.get("RA_MAP_CC"))
    parser.add_argument("--dump", action="store_true", help="print the layout")
    parser.add_argument("--gba-map", default=os.path.join(ROOT, "mzm_us.map"),
                        help="linker map of the matching GBA build (default: mzm_us.map)")
    args = parser.parse_args()

    devkitarm = os.environ.get("DEVKITARM", "/opt/devkitpro/devkitARM")
    cc = args.cc or os.path.join(devkitarm, "bin", "arm-none-eabi-gcc")

    cflags = [
        "-O2", "-march=armv6k", "-mtune=mpcore", "-mfloat-abi=hard", "-mtp=soft",
        "-D__3DS__", "-DMZM_3DS", "-DNON_MATCHING=1", '-DMZM_PORT_VERSION="0"',
        "-w", "-Wno-implicit-function-declaration",
        "-I" + os.path.join(ROOT, "port/generated/shadow"),
        "-I" + ROOT,
        "-I" + os.path.join(ROOT, "include"),
        "-I" + os.path.join(ROOT, "port"),
        "-I" + os.path.join(ROOT, "port/generated"),
        "-I" + os.path.join(ROOT, "port/ppu/include"),
    ]

    names = []
    for path in GLOBALS:
        names += parse_declarations(path)

    layout = lay_out(names, probe_metrics(names, cc, cflags), load_gba_map(args.gba_map))

    if args.dump:
        for offset, size, name in layout:
            print("%04x %5d %s" % (offset, size, name))

    checked, problems = check(layout, load_notes(args.notes))
    if problems:
        print("\n".join(problems), file=sys.stderr)
        raise SystemExit("%d disagreement(s) with the code notes" % len(problems))

    emit(layout, checked, os.path.join(ROOT, OUT_C))
    print("wrote %s: %d variables, %d code notes agree" % (OUT_C, len(layout), checked))


if __name__ == "__main__":
    main()
