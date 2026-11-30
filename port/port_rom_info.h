/* What ROM was loaded: its header, CRC32 and SHA-1, and whether it is one of
 * the dumps this port is built for (port_rom_info.c). Printed at the top of the
 * log so a report from a player's console says which ROM it ran. */
#ifndef PORT_ROM_INFO_H
#define PORT_ROM_INFO_H

#include <stdint.h>
#include <stdio.h>

typedef enum {
    PORT_ROM_DUMP_UNKNOWN = 0, /* not a dump this port knows: patched, trimmed, bad, or another release */
    PORT_ROM_DUMP_RETAIL,      /* a retail cartridge dump the type maps were made from */
    PORT_ROM_DUMP_BETA,        /* a prototype: same game code in the header, different layout */
} PortRomDumpKind;

uint32_t Port_Crc32(const uint8_t* data, uint32_t size);

/* Writes the ROM's header fields, size, CRC32 and SHA-1 and what it was
 * identified as to `out`, one "[ROM]" line each. For a ROM that is not a known
 * dump it also writes the CRC32 of each MiB, so a report can be compared with
 * the retail dump block by block. Returns what it was identified as. */
PortRomDumpKind Port_RomLogInfo(FILE* out, const uint8_t* rom, uint32_t size);

#endif /* PORT_ROM_INFO_H */
