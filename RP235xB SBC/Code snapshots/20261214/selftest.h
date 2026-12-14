// selftest.h - full system self-test for regression checks (shred OS)
//
//   selftest            Full test (about 5-8 s)
//   selftest quick      Shorter memory and SD tests, no LCD color flash (about 2 s)
//   selftest loop [N]   Repeat the quick test N times (default: until a key is pressed),
//                       printing only warnings, failures and a one-line summary per pass
//
// Every test is non-destructive: the EEPROM scratch bytes are restored, the SD
// card is only read, and PSRAM is tested only above what the program uses.

#ifndef SELFTEST_H
#define SELFTEST_H

#include <stdbool.h>

// Runs the test suite. quick = shorter version; quiet = print only WARN/FAIL lines.
// Returns the number of failures (0 = pass).
int  selftest_run(bool quick, bool quiet);

// Console handler: returns true if the line was a selftest command
bool selftest_handle(const char *line);

#endif
