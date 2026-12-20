#ifndef BATCH_H
#define BATCH_H

// Batch files: text files of commands, one per line, run in order.
//
//   \AUTOEXEC.BAT runs at the end of start-up, if the SD card has one
//   NAME or NAME.bat typed at the prompt runs NAME.bat (here, then in \BIN)
//
// In a batch file:
//   rem TEXT, or a line starting ::   a comment
//   echo TEXT        print TEXT          echo.        print an empty line
//   echo off / on    stop / start showing each command before it runs
//   @COMMAND         don't show this one command
//   pause            wait for a key
// Any key stops a batch file between commands (not at start-up).
// echo, rem and pause also work when typed at the prompt.

#include <stdbool.h>

// Run a batch file. quiet: say nothing if it doesn't exist. True if it ran.
bool batch_run(const char *path, bool quiet);

// \AUTOEXEC.BAT, if there is one (call at the end of start-up)
void batch_autoexec(void);

// echo, rem, pause. Returns true if the line was handled.
bool batch_handle(const char *line);

// A line that is no command: if its first word names a batch file, run it and
// return true
bool batch_try_run(const char *line);

#endif // BATCH_H
