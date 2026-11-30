#include "port_rom.h"
#include "generated/port_all_rom_init.h"
#include "port_constructor_init.h"
#include "structs/game_state.h"
#include "constants/game_state.h"
#ifdef PLATFORM_PC
#include "port_rom_info.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

u8* gRomData = NULL;
u8* gRomDataRaw = NULL; /* the ROM as loaded; gRomData unless the host is big-endian */
u32 gRomSize = 0;

/* gRomSize for code that includes <3ds.h>, whose u32 is a different type. */
u32 Port_RomSize(void) {
    return gRomSize;
}
PortRomRegion gRomRegion = PORT_ROM_REGION_UNKNOWN;

/* Game code at ROM header offset 0xAC. Matches Makefile GAME_CODE
 * (BMXE/BMXP/BMXJ/BMXC for us/eu/jp/cn). China is the iQue release: same
 * engine, its own localisation, and its own offset tables. */
#define ROM_HEADER_GAME_CODE_OFFSET 0xAC
#define ROM_HEADER_GAME_CODE_SIZE 4
#define ROM_MIN_SIZE (ROM_HEADER_GAME_CODE_OFFSET + ROM_HEADER_GAME_CODE_SIZE)

static PortRomRegion DetectRegion(const u8* data, u32 size) {
    if (size < ROM_MIN_SIZE) {
        return PORT_ROM_REGION_UNKNOWN;
    }
    const u8* code = data + ROM_HEADER_GAME_CODE_OFFSET;
    if (memcmp(code, "BMXE", ROM_HEADER_GAME_CODE_SIZE) == 0) {
        return PORT_ROM_REGION_US;
    }
    if (memcmp(code, "BMXP", ROM_HEADER_GAME_CODE_SIZE) == 0) {
        return PORT_ROM_REGION_EU;
    }
    if (memcmp(code, "BMXJ", ROM_HEADER_GAME_CODE_SIZE) == 0) {
        return PORT_ROM_REGION_JP;
    }
    if (memcmp(code, "BMXC", ROM_HEADER_GAME_CODE_SIZE) == 0) {
        return PORT_ROM_REGION_CN;
    }
    return PORT_ROM_REGION_UNKNOWN;
}

/*
 * Force gLanguage into a value the currently-loaded ROM's region actually
 * has. mzm only region-clamps gLanguage on new-game init (unk_7584c, via
 * #if REGION_* / INVALID_EU_LANGUAGE); a save shared between region builds
 * can therefore hand SramRead_All() a perfectly valid gLanguage that is
 * wrong for this ROM (e.g. LANGUAGE_ENGLISH loaded on a JP ROM), and the
 * intro that plays right after boot would render with that stale language
 * until some later screen re-clamps it. Returns 1 if it changed gLanguage.
 *
 * Valid sets (see MAKE_ENUM(Language) in constants/game_state.h):
 *   JP : JAPANESE, HIRAGANA          default JAPANESE
 *   US : ENGLISH                     default ENGLISH
 *   EU : ENGLISH..SPANISH            default ENGLISH
 */
int Port_ClampLanguageToRegion(void) {
    s8 lang = (s8)gLanguage;
    s8 want = lang;

    switch (gRomRegion) {
        case PORT_ROM_REGION_JP:
            if (lang != LANGUAGE_JAPANESE && lang != LANGUAGE_HIRAGANA)
                want = LANGUAGE_JAPANESE;
            break;
        case PORT_ROM_REGION_US:
            if (lang != LANGUAGE_ENGLISH)
                want = LANGUAGE_ENGLISH;
            break;
        case PORT_ROM_REGION_EU:
            if (lang < LANGUAGE_ENGLISH || lang >= LANGUAGE_COUNT)
                want = LANGUAGE_ENGLISH;
            break;
        case PORT_ROM_REGION_CN:
            /* The iQue release's valid language set is not established yet:
             * it carries Chinese, but whether that is a new enum value or a
             * replaced one is still being worked out. Clamping against the
             * wrong set would rewrite a good save value, so leave it be
             * until the set is known. */
            return 0;
        default:
            return 0;
    }

    if (want == lang)
        return 0;
    gLanguage = (Language)want;
    return 1;
}

const char* Port_RomRegionLabel(PortRomRegion region) {
    switch (region) {
        case PORT_ROM_REGION_US:
            return "US";
        case PORT_ROM_REGION_EU:
            return "EU";
        case PORT_ROM_REGION_JP:
            return "JP";
        case PORT_ROM_REGION_CN:
            return "CN";
        default:
            return "?";
    }
}

int Port_LoadRom(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) {
        return 0;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return 0;
    }
    long size = ftell(file);
    if (size < ROM_MIN_SIZE) {
        fclose(file);
        return 0;
    }
    rewind(file);

#if defined(__3DS__) || (defined(MZM_3DS) && !defined(PLATFORM_PC))
extern void* linearAlloc(size_t size);
extern void linearFree(void* mem);
#define PORT_ROM_ALLOC(sz) linearAlloc(sz)
#define PORT_ROM_FREE(p) do { if (p) linearFree(p); } while(0)
#elif defined(PLATFORM_PC)
/* The PC build places the buffer outside the GBA address ranges itself
 * (platform/pc/source/main_pc.c): on Windows the C heap can sit inside them. */
extern void* Platform_PC_AllocRom(size_t size);
extern void Platform_PC_FreeRom(void* mem);
#define PORT_ROM_ALLOC(sz) Platform_PC_AllocRom(sz)
#define PORT_ROM_FREE(p) do { if (p) Platform_PC_FreeRom(p); } while(0)
#else
#define PORT_ROM_ALLOC(sz) malloc(sz)
#define PORT_ROM_FREE(p) do { if (p) free(p); } while(0)
#endif


    u8* buffer = (u8*)PORT_ROM_ALLOC((size_t)size);
    if (!buffer) {
        fclose(file);
        return 0;
    }

    size_t readBytes = fread(buffer, 1, (size_t)size, file);
    fclose(file);
    if (readBytes != (size_t)size) {
        PORT_ROM_FREE(buffer);
        return 0;
    }

#ifdef PLATFORM_PC
    /* Say which dump it is (the log of a player's console is the report).
     * A beta prototype has a retail game code but another layout: binding
     * its tables crashes, so it is refused here. */
    if (Port_RomLogInfo(stdout, buffer, (u32)size) == PORT_ROM_DUMP_BETA) {
        fprintf(stderr, "[ROM] Refusing the beta prototype: use a retail dump\n");
        PORT_ROM_FREE(buffer);
        return 0;
    }
#endif

    PortRomRegion region = DetectRegion(buffer, (u32)size);
    if (region == PORT_ROM_REGION_UNKNOWN) {
        PORT_ROM_FREE(buffer);
        return 0;
    }

    if (gRomDataRaw != gRomData) PORT_ROM_FREE(gRomDataRaw);
    PORT_ROM_FREE(gRomData);
    gRomData = buffer;
    gRomDataRaw = buffer;
    gRomSize = (u32)size;
    gRomRegion = region;

#ifdef PORT_ROM_SWAP
    /* A big-endian host reads typed ROM data from a byte-swapped copy and keeps
     * the original for byte and GBA-order reads (port_rom_swap.c). */
    if (Port_HostIsBigEndian()) {
        u8* native = (u8*)PORT_ROM_ALLOC((size_t)size);
        if (!native) {
            PORT_ROM_FREE(buffer);
            gRomData = gRomDataRaw = NULL;
            return 0;
        }
        memcpy(native, buffer, (size_t)size);
        Port_RomSwap_Apply(native, (u32)size, region);
        gRomData = native;
    }
#endif

#ifdef MZM_3DS
    {
        /* Diagnostic: on the 3DS, malloc()'d addresses (gRomData included)
         * can plausibly fall inside the 0x02000000-0x0A000000 window that
         * port_resolve_addr()/port_resolve_copy_src() treat as "raw GBA
         * address, needs translating via gba_TryMemPtr()". If gRomData (or
         * gRomData + a real in-ROM offset like sLanguageSelectGfx) lands in
         * that range, an ALREADY-RESOLVED host pointer gets treated as a
         * raw GBA address and translated AGAIN, landing on the wrong ROM
         * bytes entirely -- a real candidate for the LZ77 header corruption
         * seen in sdmc:/luma/dumps/arm11 (Lz77Uncomp buffer overrun,
         * port_bios.c:139), which doesn't reproduce on Linux/x86_64 where
         * malloc() addresses never collide with that range. */
        extern void Port_DebugLog(const char* msg);
        char msg[128];
        __builtin_snprintf(msg, sizeof(msg), "Port_LoadRom: gRomData=%p (in 0x02..0x0A range: %s)",
            (void*)gRomData,
            ((uintptr_t)gRomData >= 0x02000000u && (uintptr_t)gRomData < 0x0A000000u) ? "YES -- SUSPECT" : "no");
        Port_DebugLog(msg);
    }
#endif
    PortGen_All_Init();
    Port_InitConstructorPointers();
    return 1;
}

/*
 * Minimal access logger: counts distinct ROM addresses seen, so a debug
 * build can report coverage without the overhead of tracking every caller.
 * (Left minimal until there's a concrete use case; exists mainly to
 * satisfy the gba_TryMemPtr() call in port_gba_mem.h).
 */
static u32 sRomAccessCount = 0;

void Port_LogRomAccess(u32 gba_addr, const char* caller) {
    (void)gba_addr;
    (void)caller;
    sRomAccessCount++;
}

void Port_PrintRomAccessSummary(void) {
    printf("ROM access log: %u reads recorded\n", sRomAccessCount);
}
