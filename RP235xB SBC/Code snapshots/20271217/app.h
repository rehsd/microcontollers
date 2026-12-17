#ifndef APP_H
#define APP_H

// Programs from the SD card: 'run NAME [arguments]' loads a flat binary built
// with the program kit (see shredos.h) into PSRAM at SHRED_APP_BASE and calls
// it. The program runs on core 0 like a command, with its own stack, and uses
// shred OS through the function table in shredos.h. There is no memory
// protection: a program that misbehaves can crash shred OS (the fault log
// then says where).
//
// NAME is looked for as given, then with ".bin" and ".binx" added, here, then
// in \BIN, then in \SHREDX. A name typed by itself that isn't a command is
// tried the same way (so 'hello' runs hello.bin). .binx is for desktop
// programs (their own windows in shredx; shredos.h version 8): shredx starts
// those without bringing up the Terminal, and lists \SHREDX\*.binx in the
// Start menu's Programs.

#include <stdbool.h>

// Work to keep doing while a program sleeps (main.c passes its background tasks)
void app_set_idle_hook(void (*fn)(void));

// Core 1 calls this in its loop: runs a job a program gave to core1_start().
void app_core1_service(void);

// Call fn(arg) with the stack pointer moved to [stack_limit, stack_top) (core 1's
// own stack is 2 KB; tls.c lends it a bigger one)
void app_call_on_stack(void (*fn)(void *), void *arg, void *stack_top, void *stack_limit);

// A program is running now
bool app_running(void);
const char *app_program_path(void);           // the running program's file (NULL: none)
bool app_program_exists(const char *name);     // NAME, NAME.bin or NAME.binx in the current folder, \BIN or \SHREDX

// 'run ...'. Returns true if the line was handled.
bool app_handle(const char *line);

// A line that is no command: if its first word names a program, run it and
// return true
bool app_try_run(const char *line);

#endif // APP_H
