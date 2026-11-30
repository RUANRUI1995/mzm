/* Remote debugging for testers' consoles (tools/wiiu-remote/relay.py).
 *
 * Only in builds made with REMOTE=1 (PORT_REMOTE), and only when the game's
 * folder holds remote.txt:
 *
 *     url=https://relay.example/      (where relay.py answers)
 *     token=...                       (this tester's token from the relay's tokens file)
 *
 * The game connects out to the relay and polls it for commands; nothing ever
 * listens on the console. Neither the address nor the token is in the
 * repository or in a published build. */
#ifndef PORT_REMOTE_H
#define PORT_REMOTE_H

#include <stdint.h>

#ifdef PORT_REMOTE
/* Reads remote.txt and starts the connection thread; does nothing without it. */
void Remote_Init(void);
/* Once a frame, on the game's thread, after the frame was drawn: serves what
 * the connection thread asked for (captures, dumps, state) and shows the
 * notice on the GamePad when the connection comes up or goes away. */
void Remote_FrameHook(const uint32_t* top, const uint32_t* bottom, uint32_t frame);
/* The keys a remote "keys" command holds this frame, OR'ed into the player's. */
uint16_t Remote_Keys(void);
void Remote_Shutdown(void);
#else
static inline void Remote_Init(void) {}
static inline void Remote_FrameHook(const uint32_t* top, const uint32_t* bottom, uint32_t frame) {
    (void)top; (void)bottom; (void)frame;
}
static inline uint16_t Remote_Keys(void) { return 0; }
static inline void Remote_Shutdown(void) {}
#endif

#endif /* PORT_REMOTE_H */
