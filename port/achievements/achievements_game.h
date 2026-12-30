/* achievements_game.h - ffcc-pc's names for a shared RetroAchievements client (achievements.cpp,
 * http.cpp): the one file a game writes.
 *
 * The program's name in the User-Agent, the prefix of its test switches, its settings file, and the
 * memory the conditions read. A GameCube game's set reads MEM1 as Dolphin shows rcheevos (physical
 * address A = the console's 0x80000000 + A, big-endian; rcheevos consoleinfo.c: 0x000000-0x17FFFF). The
 * port's objects are native, so achievements.cpp asks this game for its view instead of a RAM image
 * (ACH_GAME_READ): port/achievements/ra_view.cpp shows the globals whose GameCube layout
 * is known (tools/port/gen_ra_view.py), byte for byte as the console has them, and nothing else: a read
 * there returns 0 bytes, and rcheevos disables an achievement that reads it (rc_client_validate_addresses).
 */
#pragma once

#include <stdint.h>

#define ACH_AGENT_NAME "ffcc-pc"               /* the User-Agent's product */
#define ACH_ENV(name)  "FFCC_" name            /* FFCC_RA_FAKE, FFCC_RA_SKIP_RESTORE, FFCC_RA_LAYOUT_PLANT, ... */
#define ACH_INI_NAME   "achievements.ini"      /* [achievements] in the user dir (port/achievements/ach_port.cpp) */
#define ACH_LOG_TAG    "[achievements]"

/* The game supplies the conditions' reads (achievements.cpp's read_memory calls these in place of the
   template's RAM image at A^1): */
#define ACH_GAME_READ 1
/* RetroAchievements address `address`, up to n bytes into buf: the number of leading bytes the view shows
   (0: nothing there). plant (FFCC_RA_LAYOUT_PLANT=1): the native byte order, the layout the sets were NOT
   made on, so a check's byte-order control is seen to catch it. Built once per frame at the first read. */
extern "C" uint32_t port_ra_read(uint32_t address, uint8_t *buf, uint32_t n, int plant);
/* a new frame (or a restore): the view is built again at the next read */
extern "C" void port_ra_frame(void);
static inline uint32_t ach_game_read(uint32_t address, uint8_t *buf, uint32_t n, int plant)
{
    return port_ra_read(address, buf, n, plant);
}
static inline void ach_game_frame(void) { port_ra_frame(); }
