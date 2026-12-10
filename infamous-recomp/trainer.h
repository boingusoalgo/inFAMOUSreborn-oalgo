#pragma once
/* inFamous in-game trainer (F10).  Always built; TRAINER=0 in the environment turns it off.
 *
 * Content and cheats live here (trainer.cpp); the page itself is drawn by the port overlay
 * (ps3recomp/libs/video/rsx_ui_overlay.c) through the table in rsx_ui_trainer.h.  Cheats are applied once per frame
 * on the game's main PPU thread (cellPadGetData port 0).
 *
 * Working now:
 *   God Mode, Infinite Energy, Refill Health, Max Health x2/x5/x10, Add 1000 XP, Karma +/-100,
 *   Kill Enemies, Kill Civilians, Super Speed (x1.5 .. x5), Player Model (play as a story character).
 *   Save Position (F7) / Restore Position (F9): Cole's position and heading, kept in a file
 *   (TRAINER_POS_FILE, default trainer-position.txt in the game folder) so a bench scene starts in the same spot.
 * Listed but locked until their memory is mapped:
 *   Super Jump, Teleport to Waypoint. */

#ifdef __cplusplus
extern "C" {
#endif

void infamous_trainer_install(void);   /* stubs.cpp ps3_load_prx_modules() */

/* trainer_keys.c: 1 while the key is held and the game window has focus. */
enum { TRAINER_KEY_SAVE_POS = 1, TRAINER_KEY_RESTORE_POS = 2 };
int infamous_trainer_key_down(int key);

#ifdef __cplusplus
}
#endif
