/* Keyboard keys for the trainer that work without opening the F10 page (trainer.cpp polls them once per frame).
 * Kept out of trainer.cpp so <windows.h> stays out of that file.  Only while the game window has focus. */
#include "trainer.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int infamous_trainer_key_down(int key)
{
    const HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (!fg) return 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return 0;
    switch (key) {
    case TRAINER_KEY_SAVE_POS:    return (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    case TRAINER_KEY_RESTORE_POS: return (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    default:                      return 0;
    }
}
#else
int infamous_trainer_key_down(int key) { (void)key; return 0; }
#endif
