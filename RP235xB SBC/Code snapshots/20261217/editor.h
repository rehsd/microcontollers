#ifndef EDITOR_H
#define EDITOR_H

// Full-screen text editor for files on the SD card, in the style of nano.
// Works on the HDMI console (USB keyboard) and on a serial terminal (Tera
// Term: the window size is asked for, and the screen is restored on exit).
//
// The text is held in a 1 MB gap buffer in PSRAM. Windows line endings (CRLF)
// are kept as they were; tabs show at 4-column stops.
//
// Keys: arrows, Home/End, PgUp/PgDn, Ctrl+Home/End (start/end of file),
//       Backspace/Delete, Enter, Tab;
//       ^S save, ^X exit, ^F find (Enter on an empty prompt finds again),
//       ^G go to line, ^K cut line (repeat to cut several), ^U paste,
//       ^L redraw. Esc cancels a prompt.
//
// Console: edit FILE

#include <stdbool.h>

// If 'line' is the edit command, run the editor and return true
bool editor_handle(const char *line);

#endif // EDITOR_H
