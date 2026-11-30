/* Remote debugging for testers' consoles: see port_remote.h and
 * tools/wiiu-remote/relay.py.
 *
 * A thread polls the relay (POST /c/poll) and answers each command
 * (POST /c/result). What has to be read between two frames -- a capture, a
 * memory dump, the game's state -- is handed to the game's thread, which
 * serves it in Remote_FrameHook while the frame is complete, and the thread
 * waits for it. Keys are held through Remote_Keys. */
#ifdef PORT_REMOTE

#include <SDL.h>
#include <curl/curl.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __WIIU__
#include <nn/ac.h>
#include "wiiu_support.h"
#define REMOTE_DIR WIIU_DATA_DIR
#else
#define REMOTE_DIR "."
#endif

#include "port_remote.h"
#include "port_gba_mem.h"
#include "port_rom.h"
#include "port_rom_info.h"
#include "structs/connection.h"
#include "structs/game_state.h"
#include "structs/samus.h"
#include "ui/port_bottom_ui.h"
#ifndef PC_NO_SDL
#include "screens_pc.h"
#endif

#ifndef MZM_PORT_VERSION
#define MZM_PORT_VERSION "v0.0.0"
#endif

#define REMOTE_FILE REMOTE_DIR "/remote.txt"
#define REMOTE_LOG REMOTE_DIR "/mzm-log.txt"
#define REMOTE_FIELD_MAX 256
/* A new build pushed with "update" (the updater's names, platform/pc/source/port_updater_wiiu.c). */
#define REMOTE_WUHB REMOTE_DIR "/mzm-wiiu.wuhb"
#define REMOTE_WUHB_PART REMOTE_DIR "/mzm-wiiu.wuhb.part"
#define REMOTE_WUHB_OLD REMOTE_DIR "/mzm-wiiu.wuhb.old"

/* What the connection thread asked the game's thread for. REQ_DISPLAY_*: what
 * the TV / the GamePad really shows, read back from the renderer at the next
 * present (screens_pc.h), not the game's own picture. */
typedef enum {
    REQ_NONE, REQ_SHOT_TOP, REQ_SHOT_BOTTOM, REQ_DUMP, REQ_STATE, REQ_DISPLAY_TV, REQ_DISPLAY_PAD
} RemoteRequest;
static bool sReadbackAsked; /* under sLock: a REQ_DISPLAY_* is waiting for its present */

static char sUrl[REMOTE_FIELD_MAX];
static char sToken[REMOTE_FIELD_MAX];
static SDL_Thread* sThread;
static SDL_mutex* sLock;
static SDL_cond* sDone;
static volatile bool sStop;

/* Under sLock. */
static RemoteRequest sRequest;
static uint8_t* sReply; /* malloc'd by the game's thread, freed by the connection thread */
static size_t sReplySize;
static bool sReplyReady;
static uint16_t sKeysMask;
static uint32_t sKeysFrames;
static int sConnected; /* 1 up, 0 down; the game's thread shows the change */
static int sShownConnected = -1;
static bool sInstalledNotice; /* an "update" put a new build in place: tell the tester */

/* ---- remote.txt -------------------------------------------------------------- */

static void Trim(char* s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
}

static bool ReadConfig(void) {
    char line[REMOTE_FIELD_MAX + 16];
    FILE* f = fopen(REMOTE_FILE, "r");
    if (!f) return false;
    while (fgets(line, sizeof(line), f)) {
        Trim(line);
        if (strncmp(line, "url=", 4) == 0) snprintf(sUrl, sizeof(sUrl), "%s", line + 4);
        else if (strncmp(line, "token=", 6) == 0) snprintf(sToken, sizeof(sToken), "%s", line + 6);
    }
    fclose(f);
    {
        size_t n = strlen(sUrl);
        while (n && sUrl[n - 1] == '/') sUrl[--n] = '\0';
    }
    return sUrl[0] && sToken[0];
}

/* ---- HTTP ------------------------------------------------------------------------ */

typedef struct {
    uint8_t* data;
    size_t size;
} Buffer;

static size_t BufferWrite(char* ptr, size_t size, size_t nmemb, void* user) {
    Buffer* b = (Buffer*)user;
    size_t n = size * nmemb;
    uint8_t* grown = (uint8_t*)realloc(b->data, b->size + n + 1);
    if (!grown) return 0;
    b->data = grown;
    memcpy(b->data + b->size, ptr, n);
    b->size += n;
    b->data[b->size] = '\0';
    return n;
}

/* POST body to sUrl + path. Returns the HTTP status (0 on a network error); the
 * answer goes to `out` (free its data). */
static long Post(const char* path, const void* body, size_t size, const char* ctype, Buffer* out, long timeout) {
    char url[REMOTE_FIELD_MAX * 2];
    char tokenHeader[REMOTE_FIELD_MAX + 16];
    char typeHeader[64];
    struct curl_slist* headers = NULL;
    long status = 0;
    CURL* curl = curl_easy_init();
    if (!curl) return 0;

    snprintf(url, sizeof(url), "%s%s", sUrl, path);
    snprintf(tokenHeader, sizeof(tokenHeader), "X-Token: %s", sToken);
    snprintf(typeHeader, sizeof(typeHeader), "Content-Type: %s", ctype);
    headers = curl_slist_append(headers, tokenHeader);
    headers = curl_slist_append(headers, typeHeader);
    headers = curl_slist_append(headers, "Expect:");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "mzm-remote/" MZM_PORT_VERSION);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)size);
    /* Like the updater: the console has no CA bundle. The token is what
     * authenticates, and the relay only ever talks to the game. */
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, BufferWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    if (curl_easy_perform(curl) == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return status;
}

static size_t FileWrite(char* ptr, size_t size, size_t nmemb, void* user) {
    return fwrite(ptr, size, nmemb, (FILE*)user) * size;
}

/* GET /c/file?name=... into `path`. Returns the HTTP status (0 on a network error). */
static long Download(const char* name, const char* path) {
    char url[REMOTE_FIELD_MAX * 2];
    char tokenHeader[REMOTE_FIELD_MAX + 16];
    struct curl_slist* headers = NULL;
    long status = 0;
    FILE* f;
    CURL* curl = curl_easy_init();
    if (!curl) return 0;
    f = fopen(path, "wb");
    if (!f) {
        curl_easy_cleanup(curl);
        return 0;
    }
    snprintf(url, sizeof(url), "%s/c/file?name=%s", sUrl, name);
    snprintf(tokenHeader, sizeof(tokenHeader), "X-Token: %s", sToken);
    headers = curl_slist_append(headers, tokenHeader);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "mzm-remote/" MZM_PORT_VERSION);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, FileWrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
    if (curl_easy_perform(curl) == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    fclose(f);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return status;
}

static void SendResult(long id, const char* type, const char* label, const void* body, size_t size) {
    char path[128];
    Buffer ignored = { 0 };
    snprintf(path, sizeof(path), "/c/result?id=%ld&type=%s&label=%s", id, type, label);
    Post(path, body, size, "application/octet-stream", &ignored, 120);
    free(ignored.data);
}

static void SendText(long id, const char* label, const char* text) {
    SendResult(id, "text", label, text, strlen(text));
}

/* ---- the game's thread ------------------------------------------------------------ */

/* Asks the game's thread for `req` and waits for it (or for a few seconds:
 * a game stuck in a loading screen still runs frames). */
static bool AskGame(RemoteRequest req, uint8_t** data, size_t* size) {
    bool ok;
    SDL_LockMutex(sLock);
    sRequest = req;
    sReplyReady = false;
    while (!sReplyReady && !sStop)
        if (SDL_CondWaitTimeout(sDone, sLock, 5000) == SDL_MUTEX_TIMEDOUT) break;
    ok = sReplyReady;
    *data = sReply;
    *size = sReplySize;
    sReply = NULL;
    sReplySize = 0;
    sReplyReady = false;
    sRequest = REQ_NONE;
    sReadbackAsked = false;
    SDL_UnlockMutex(sLock);
    return ok;
}

static uint8_t* MakePpm(const uint32_t* pixels, int w, int h, size_t* size) {
    char header[32];
    int hl = snprintf(header, sizeof(header), "P6\n%d %d\n255\n", w, h);
    uint8_t* out = (uint8_t*)malloc((size_t)hl + (size_t)w * h * 3);
    uint8_t* p;
    int i;
    if (!out) return NULL;
    memcpy(out, header, (size_t)hl);
    p = out + hl;
    for (i = 0; i < w * h; ++i) {
        const uint32_t c = pixels[i]; /* ABGR8888 by value: R in the low byte */
        *p++ = (uint8_t)c;
        *p++ = (uint8_t)(c >> 8);
        *p++ = (uint8_t)(c >> 16);
    }
    *size = (size_t)hl + (size_t)w * h * 3;
    return out;
}

static void Put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* MZMDUMP1, u8 big-endian host, u8 count, u16 pad, u32 frame (all LE); then per
 * region a 12-byte name, u32 size (LE) and its bytes as the host keeps them
 * (wiiu-link.py puts the halfword memories back in GBA order). */
static uint8_t* MakeDump(uint32_t frame, size_t* size) {
    const struct { const char* name; const void* data; uint32_t size; } regions[] = {
        { "io", gIoMem, sizeof(gIoMem) },          { "vram", gVram, sizeof(gVram) },
        { "bgpal", gBgPltt, sizeof(gBgPltt) },     { "objpal", gObjPltt, sizeof(gObjPltt) },
        { "oam", gOamMem, sizeof(gOamMem) },       { "ewram", gEwram, sizeof(gEwram) },
        { "iwram", gIwram, sizeof(gIwram) },
    };
    const int count = (int)(sizeof(regions) / sizeof(regions[0]));
    size_t total = 16;
    uint8_t* out;
    uint8_t* p;
    int i;
    for (i = 0; i < count; ++i) total += 16 + regions[i].size;
    out = (uint8_t*)malloc(total);
    if (!out) return NULL;
    memcpy(out, "MZMDUMP1", 8);
    out[8] = PORT_HOST_BIG_ENDIAN ? 1 : 0;
    out[9] = (uint8_t)count;
    out[10] = out[11] = 0;
    Put32(out + 12, frame);
    p = out + 16;
    for (i = 0; i < count; ++i) {
        memset(p, 0, 12);
        memcpy(p, regions[i].name, strlen(regions[i].name));
        Put32(p + 12, regions[i].size);
        memcpy(p + 16, regions[i].data, regions[i].size);
        p += 16 + regions[i].size;
    }
    *size = total;
    return out;
}

static uint8_t* MakeState(uint32_t frame, size_t* size) {
    char* s = (char*)malloc(256);
    if (!s) return NULL;
    snprintf(s, 256, "frame=%u mode=%02X sub=%02X area=%d room=%d x=%u y=%u energy=%u/%u keys=%04X\n",
             (unsigned)frame, (unsigned)(uint8_t)gMainGameMode, (unsigned)(uint8_t)gSubGameMode1, (int)gCurrentArea,
             (int)gCurrentRoom, (unsigned)gSamusData.xPosition, (unsigned)gSamusData.yPosition,
             (unsigned)gEquipment.currentEnergy, (unsigned)gEquipment.maxEnergy, (unsigned)sKeysMask);
    *size = strlen(s);
    return (uint8_t*)s;
}

void Remote_FrameHook(const uint32_t* top, const uint32_t* bottom, uint32_t frame) {
    int connected;
    if (!sLock) return;
    SDL_LockMutex(sLock);
    connected = sConnected;
    if (sInstalledNotice) {
        sInstalledNotice = false;
        Port_BottomUI_ShowNotice("NEW TEST BUILD", "INSTALLED. CLOSE THE GAME AND OPEN IT AGAIN TO RUN IT.");
    }
    if (sRequest != REQ_NONE && !sReplyReady) {
        bool ready = true;
        switch (sRequest) {
            case REQ_SHOT_TOP: sReply = MakePpm(top, 240, 160, &sReplySize); break;
            case REQ_SHOT_BOTTOM: sReply = bottom ? MakePpm(bottom, 320, 240, &sReplySize) : NULL; break;
            case REQ_DUMP: sReply = MakeDump(frame, &sReplySize); break;
            case REQ_STATE: sReply = MakeState(frame, &sReplySize); break;
            case REQ_DISPLAY_TV:
            case REQ_DISPLAY_PAD:
#ifndef PC_NO_SDL
                if (!sReadbackAsked) {
                    /* Read at this frame's present, handed over on the next frame. */
                    Screens_RequestReadback(sRequest == REQ_DISPLAY_TV ? 0 : 1);
                    sReadbackAsked = true;
                    ready = false;
                } else {
                    uint32_t* px = NULL;
                    int w = 0, h = 0;
                    if (Screens_TakeReadback(&px, &w, &h)) {
                        sReply = px ? MakePpm(px, w, h, &sReplySize) : NULL;
                        free(px);
                        sReadbackAsked = false;
                    } else {
                        ready = false;
                    }
                }
#endif
                break;
            default: break;
        }
        if (ready) {
            sReplyReady = true;
            SDL_CondSignal(sDone);
        }
    }
    SDL_UnlockMutex(sLock);
    /* The tester sees whenever someone can drive the game. */
    /* Not at start-up while the first attempt is still under way: "disconnected"
     * means a connection was lost, not that one has not been made yet. */
    if (connected != sShownConnected && !(sShownConnected < 0 && !connected)) {
        sShownConnected = connected;
        if (connected)
            Port_BottomUI_ShowNotice("REMOTE DEBUG", "CONNECTED. DELETE REMOTE.TXT TO TURN IT OFF.");
        else
            Port_BottomUI_ShowNotice("REMOTE DEBUG", "DISCONNECTED.");
    }
}

uint16_t Remote_Keys(void) {
    uint16_t keys = 0;
    if (!sLock) return 0;
    SDL_LockMutex(sLock);
    if (sKeysFrames > 0) {
        keys = sKeysMask;
        --sKeysFrames;
    }
    SDL_UnlockMutex(sLock);
    return keys;
}

/* ---- commands ---------------------------------------------------------------------- */

/* The value of "key": in a small flat JSON object, or `fallback`. */
static long JsonNumber(const char* json, const char* key, long fallback) {
    char pattern[64];
    const char* p;
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(json, pattern);
    if (!p) return fallback;
    p = strchr(p + strlen(pattern), ':');
    return p ? strtol(p + 1, NULL, 10) : fallback;
}

static void JsonString(const char* json, const char* key, char* out, size_t size) {
    char pattern[64];
    const char* p;
    const char* end;
    out[0] = '\0';
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(json, pattern);
    if (!p || !(p = strchr(p + strlen(pattern), ':')) || !(p = strchr(p, '"'))) return;
    end = strchr(++p, '"');
    if (!end) return;
    snprintf(out, size, "%.*s", (int)(end - p), p);
}

/* CRC32 and size of a file; 0 and -1 if it cannot be read. */
static uint32_t FileCrc(const char* path, long* size) {
    FILE* f = fopen(path, "rb");
    uint8_t* buf;
    uint32_t crc = 0;
    *size = -1;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    *size = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (uint8_t*)malloc(*size > 0 ? (size_t)*size : 1);
    if (buf && *size > 0 && fread(buf, 1, (size_t)*size, f) == (size_t)*size) crc = Port_Crc32(buf, (uint32_t)*size);
    free(buf);
    fclose(f);
    return crc;
}

static void SendFile(long id, const char* label, const char* path) {
    FILE* f = fopen(path, "rb");
    long size;
    char* data;
    if (!f) {
        SendText(id, label, "(no such file)");
        return;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = (char*)malloc(size > 0 ? (size_t)size : 1);
    if (data && size > 0) size = (long)fread(data, 1, (size_t)size, f);
    fclose(f);
    if (data) SendResult(id, "text", label, data, size > 0 ? (size_t)size : 0);
    free(data);
}

static void Info(long id) {
    char text[512];
    snprintf(text, sizeof(text),
             "{\"version\":\"%s\",\"bigEndian\":%d,\"romRegion\":%d,\"romCrc32\":\"%08X\",\"romSize\":%u}",
             MZM_PORT_VERSION, PORT_HOST_BIG_ENDIAN, (int)gRomRegion,
             gRomDataRaw ? (unsigned)Port_Crc32(gRomDataRaw, gRomSize) : 0u, (unsigned)gRomSize);
    SendResult(id, "json", "info", text, strlen(text));
}

static void Run(long id, const char* cmd, const char* json) {
    uint8_t* data = NULL;
    size_t size = 0;
    if (strcmp(cmd, "info") == 0) {
        Info(id);
    } else if (strcmp(cmd, "log") == 0) {
        fflush(stdout);
        fflush(stderr);
        SendFile(id, "log", REMOTE_LOG);
    } else if (strcmp(cmd, "state") == 0) {
        if (AskGame(REQ_STATE, &data, &size) && data) SendResult(id, "text", "state", data, size);
        else SendText(id, "state", "(the game did not answer)");
    } else if (strcmp(cmd, "shot") == 0) {
        char screen[16];
        JsonString(json, "screen", screen, sizeof(screen));
        if (AskGame(strcmp(screen, "bottom") == 0 ? REQ_SHOT_BOTTOM : REQ_SHOT_TOP, &data, &size) && data)
            SendResult(id, "ppm", strcmp(screen, "bottom") == 0 ? "shot-bottom" : "shot", data, size);
        else SendText(id, "shot", "(no picture)");
    } else if (strcmp(cmd, "display") == 0) {
        char screen[16];
        JsonString(json, "screen", screen, sizeof(screen));
        if (AskGame(strcmp(screen, "pad") == 0 ? REQ_DISPLAY_PAD : REQ_DISPLAY_TV, &data, &size) && data)
            SendResult(id, "ppm", strcmp(screen, "pad") == 0 ? "display-pad" : "display-tv", data, size);
        else SendText(id, "display", "(the renderer could not read the picture back)");
    } else if (strcmp(cmd, "update") == 0) {
        /* A new build from the relay's --files folder, put in place as the updater
         * does (the old one kept as .old until the new one is whole). */
        char name[128], text[256];
        long status;
        JsonString(json, "name", name, sizeof(name));
        if (!name[0] || strchr(name, '/') || strchr(name, '\\')) {
            SendText(id, "update", "update: give the file name only");
            return;
        }
        remove(REMOTE_WUHB_PART);
        status = Download(name, REMOTE_WUHB_PART);
        if (status != 200) {
            remove(REMOTE_WUHB_PART);
            snprintf(text, sizeof(text), "update: download failed (%ld)", status);
            SendText(id, "update", text);
            return;
        }
        {
            long size = 0, placedSize = 0;
            const uint32_t crc = FileCrc(REMOTE_WUHB_PART, &size);
            uint32_t placed;
            remove(REMOTE_WUHB_OLD);
            rename(REMOTE_WUHB, REMOTE_WUHB_OLD);
            if (rename(REMOTE_WUHB_PART, REMOTE_WUHB) != 0) rename(REMOTE_WUHB_OLD, REMOTE_WUHB);
            /* Checked by reading it back, not by rename's answer: Cemu says yes
             * and leaves the running WUHB where it was (the file is in use). */
            placed = FileCrc(REMOTE_WUHB, &placedSize);
            if (placed != crc || placedSize != size) {
                snprintf(text, sizeof(text),
                         "update: downloaded (%ld bytes, CRC32 %08X) but could not replace the WUHB in use; "
                         "it is left as mzm-wiiu.wuhb.part", size, (unsigned)crc);
                SendText(id, "update", text);
                return;
            }
            remove(REMOTE_WUHB_OLD);
            snprintf(text, sizeof(text), "installed %s: %ld bytes, CRC32 %08X; it runs from the next launch", name,
                     size, (unsigned)crc);
            fprintf(stdout, "[REMOTE] New build installed (%ld bytes, CRC32 %08X)\n", size, (unsigned)crc);
            fflush(stdout);
            SDL_LockMutex(sLock);
            sInstalledNotice = true;
            SDL_UnlockMutex(sLock);
            SendText(id, "update", text);
        }
    } else if (strcmp(cmd, "dump") == 0) {
        if (AskGame(REQ_DUMP, &data, &size) && data) SendResult(id, "dump", "dump", data, size);
        else SendText(id, "dump", "(the game did not answer)");
    } else if (strcmp(cmd, "keys") == 0) {
        SDL_LockMutex(sLock);
        sKeysMask = (uint16_t)(JsonNumber(json, "mask", 0) & 0x3FF);
        sKeysFrames = (uint32_t)JsonNumber(json, "frames", 1);
        SDL_UnlockMutex(sLock);
        SendText(id, "keys", "ok");
    } else {
        SendText(id, "error", "unknown command");
    }
    free(data);
}

/* ---- the connection thread ----------------------------------------------------------- */

static void SetConnected(int up) {
    SDL_LockMutex(sLock);
    sConnected = up;
    SDL_UnlockMutex(sLock);
}

static int Connection(void* unused) {
    (void)unused;
#ifdef __WIIU__
    ACInitialize();
    ACConnect();
#endif
    curl_global_init(CURL_GLOBAL_DEFAULT);
    while (!sStop) {
        Buffer reply = { 0 };
        char hello[512];
        long status;
        snprintf(hello, sizeof(hello), "{\"version\":\"%s\",\"bigEndian\":%d,\"romRegion\":%d}", MZM_PORT_VERSION,
                 PORT_HOST_BIG_ENDIAN, (int)gRomRegion);
        status = Post("/c/hello", hello, strlen(hello), "application/json", &reply, 20);
        free(reply.data);
        if (status != 200) {
            fprintf(stdout, "[REMOTE] Relay not reachable (%ld); trying again in 10 s\n", status);
            fflush(stdout);
            SetConnected(0);
            SDL_Delay(10000);
            continue;
        }
        fprintf(stdout, "[REMOTE] Connected to the relay\n");
        fflush(stdout);
        SetConnected(1);
        while (!sStop) {
            Buffer cmd = { 0 };
            status = Post("/c/poll", "", 0, "application/json", &cmd, 30);
            if (status == 200 && cmd.data) {
                char name[32];
                JsonString((const char*)cmd.data, "cmd", name, sizeof(name));
                Run(JsonNumber((const char*)cmd.data, "id", 0), name, (const char*)cmd.data);
            } else if (status != 204) {
                free(cmd.data);
                fprintf(stdout, "[REMOTE] Lost the relay (%ld)\n", status);
                fflush(stdout);
                SetConnected(0);
                SDL_Delay(5000);
                break; /* say hello again */
            }
            free(cmd.data);
        }
    }
    curl_global_cleanup();
    return 0;
}

void Remote_Init(void) {
    if (!ReadConfig()) return;
    sLock = SDL_CreateMutex();
    sDone = SDL_CreateCond();
    if (!sLock || !sDone) return;
    /* Not the address: a tester may post the log publicly. */
    fprintf(stdout, "[REMOTE] remote.txt found: remote debugging on\n");
    fflush(stdout);
    sThread = SDL_CreateThread(Connection, "remote", NULL);
}

void Remote_Shutdown(void) {
    if (!sThread) return;
    sStop = true;
    SDL_LockMutex(sLock);
    SDL_CondSignal(sDone);
    SDL_UnlockMutex(sLock);
    SDL_DetachThread(sThread); /* a poll may be waiting on the network */
    sThread = NULL;
}

#endif /* PORT_REMOTE */
