/* Identifies the loaded ROM for the log (port_rom_info.h). The game's data is
 * read at addresses taken from the decomp's builds of the retail ROMs, so any
 * other dump with the same game code (a prototype, a patched or trimmed ROM)
 * loads but reads the wrong bytes: wrong colours, broken collision. The SHA-1
 * says which one a player has. */
#include "port_rom_info.h"

#include <string.h>

/* ---- CRC32 (the zlib/7-Zip one, so players can check it themselves) ---- */

uint32_t Port_Crc32(const uint8_t* data, uint32_t size) {
    static uint32_t table[256];
    static int ready;
    uint32_t crc = 0xFFFFFFFFu, i;
    if (!ready) {
        uint32_t n, k, c;
        for (n = 0; n < 256; n++) {
            c = n;
            for (k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
        ready = 1;
    }
    for (i = 0; i < size; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* ---- SHA-1 (FIPS 180-1), byte-order independent ---- */

typedef struct {
    uint32_t h[5];
    uint8_t block[64];
    uint32_t used;
    uint64_t length;
} Sha1;

static uint32_t Rol(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

static void Sha1Block(Sha1* s, const uint8_t* p) {
    uint32_t w[80], a, b, c, d, e, f, k, t;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) |
               p[i * 4 + 3];
    for (i = 16; i < 80; i++)
        w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    for (i = 0; i < 80; i++) {
        if (i < 20)
            f = (b & c) | (~b & d), k = 0x5A827999u;
        else if (i < 40)
            f = b ^ c ^ d, k = 0x6ED9EBA1u;
        else if (i < 60)
            f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
        else
            f = b ^ c ^ d, k = 0xCA62C1D6u;
        t = Rol(a, 5) + f + e + k + w[i];
        e = d, d = c, c = Rol(b, 30), b = a, a = t;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e;
}

static void Sha1Digest(const uint8_t* data, uint32_t size, char hex[41]) {
    Sha1 s = { { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u }, { 0 }, 0, 0 };
    uint32_t i;
    int j;
    for (i = 0; i + 64 <= size; i += 64)
        Sha1Block(&s, data + i);
    s.length = (uint64_t)size * 8;
    s.used = size - i;
    memcpy(s.block, data + i, s.used);
    s.block[s.used++] = 0x80;
    if (s.used > 56) {
        memset(s.block + s.used, 0, 64 - s.used);
        Sha1Block(&s, s.block);
        s.used = 0;
    }
    memset(s.block + s.used, 0, 56 - s.used);
    for (j = 0; j < 8; j++)
        s.block[56 + j] = (uint8_t)(s.length >> (56 - 8 * j));
    Sha1Block(&s, s.block);
    for (j = 0; j < 20; j++) {
        static const char kHex[] = "0123456789abcdef";
        const uint8_t byte = (uint8_t)(s.h[j / 4] >> (24 - 8 * (j % 4)));
        hex[j * 2] = kHex[byte >> 4];
        hex[j * 2 + 1] = kHex[byte & 15];
    }
    hex[40] = '\0';
}

/* ---- Known dumps (the decomp's mzm_*.sha1) ---- */

static const struct {
    const char* sha1;
    PortRomDumpKind kind;
    const char* name;
} kKnownDumps[] = {
    { "0fd107445a42e6f3a3e5ce8c865f412583179903", PORT_ROM_DUMP_RETAIL, "retail EU (Europe)" },
    { "5de8536afe1f0078ee6fe1089f890e8c7aa0a6e8", PORT_ROM_DUMP_RETAIL, "retail US (USA, Australia)" },
    { "096f07685a3dc9286e71aa0b761f233b5efa2fcd", PORT_ROM_DUMP_RETAIL, "retail JP (Japan)" },
    { "3c0b7ccd303c30ac5c4ffc9fb0aa7137a533ad69", PORT_ROM_DUMP_BETA, "EU beta prototype" },
    { "58986c4d6f2e5ccdc04936cc8b7c9d378570710c", PORT_ROM_DUMP_BETA, "US beta prototype" },
};

static void HeaderString(const uint8_t* rom, uint32_t size, uint32_t offset, uint32_t len, char* out) {
    uint32_t i;
    for (i = 0; i < len; i++) {
        const uint8_t c = offset + i < size ? rom[offset + i] : 0;
        out[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
    }
    out[len] = '\0';
}

PortRomDumpKind Port_RomLogInfo(FILE* out, const uint8_t* rom, uint32_t size) {
    char title[13], code[5], maker[3], sha1[41];
    PortRomDumpKind kind = PORT_ROM_DUMP_UNKNOWN;
    const char* name = NULL;
    uint32_t i;

    HeaderString(rom, size, 0xA0, 12, title);
    HeaderString(rom, size, 0xAC, 4, code);
    HeaderString(rom, size, 0xB0, 2, maker);
    Sha1Digest(rom, size, sha1);
    fprintf(out, "[ROM] Header: title '%s', game code %s, maker %s, version %u; %u bytes\n", title, code, maker,
            size > 0xBC ? (unsigned)rom[0xBC] : 0u, (unsigned)size);
    fprintf(out, "[ROM] CRC32 %08X, SHA-1 %s\n", (unsigned)Port_Crc32(rom, size), sha1);
    for (i = 0; i < sizeof(kKnownDumps) / sizeof(kKnownDumps[0]); i++) {
        if (strcmp(sha1, kKnownDumps[i].sha1) == 0) {
            kind = kKnownDumps[i].kind;
            name = kKnownDumps[i].name;
            break;
        }
    }
    if (kind == PORT_ROM_DUMP_RETAIL) {
        fprintf(out, "[ROM] Identified: %s, a supported dump\n", name);
    } else if (kind == PORT_ROM_DUMP_BETA) {
        fprintf(out, "[ROM] WARNING: this is the %s, not a retail ROM. It is not supported: expect broken "
                     "graphics and collision\n", name);
    } else {
        fprintf(out, "[ROM] WARNING: not a known retail dump (patched, trimmed, Virtual Console, bad dump or "
                     "another release?). The game reads its data where the retail ROM has it: expect broken "
                     "graphics and collision. CRC32 per MiB:\n");
        for (i = 0; i < size; i += 0x100000) {
            const uint32_t len = size - i < 0x100000 ? size - i : 0x100000;
            fprintf(out, "[ROM]   %07X: %08X\n", (unsigned)i, (unsigned)Port_Crc32(rom + i, len));
        }
    }
    return kind;
}
