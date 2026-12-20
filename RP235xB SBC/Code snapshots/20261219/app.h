#ifndef APP_H
#define APP_H

// Programs from the SD card: 'run NAME [arguments]' loads a program built with
// the program kit (see shredos.h) into its own block of the PSRAM pool and
// calls it. Up to APP_TASKS run at once on core 0, taking turns: each runs
// until it waits (for an event, a key, the time, or yield()), on a stack of
// its own (internal RAM if the heap can spare it, else PSRAM), and uses shred
// OS through the function table in shredos.h. One started at a console has
// that console until it ends; a desktop program (.binx) started from shredx,
// or at a console while shredx is on, runs on its own. There is no memory
// protection: a crash in a program's own code ends just that program, but a
// program that writes where it shouldn't can still crash shred OS (the fault
// log then says where).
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
// own stack is 4 KB; tls.c lends it a bigger one)
void app_call_on_stack(void (*fn)(void *), void *arg, void *stack_top, void *stack_limit);

// Programs take turns (up to APP_TASKS at once), each in its own block of
// PSRAM with its own stack there; see app.c.
#define APP_TASKS   4
bool app_running(void);                         // any program is loaded
int  app_count(void);                           // how many are running
int  app_current(void);                         // the one running this moment (-1: shred OS itself)
const char *app_program_path(void);             // its file (or the first one's; NULL: none)
const char *app_task_path(int i);               // program i's file (NULL: no such program)
uint32_t app_task_memory(int i);                // ... the PSRAM it has
bool app_task_detached(int i);                  // ... started from the desktop
void app_task_kill(int i);                      // Task Manager: end it
void app_task(void);                            // main.c's background work: each program gets a turn
bool app_wants_cpu(void);                       // a program has work waiting (don't sleep)
bool app_wait(bool want_cpu);
bool app_led_taken(void);                       // a program has the heartbeat LED (main.c leaves it alone)                   // inside a program: give the others a turn (false: not in one)
const char *app_launch(const char *line);       // shredx: start 'NAME [args]' on its own (NULL, or why not)
bool app_program_exists(const char *name);     // NAME, NAME.bin or NAME.binx in the current folder, \BIN or \SHREDX
bool app_program_installed(const char *name);  // the same, also while a program runs (then it can't be started yet)

// 'run ...'. Returns true if the line was handled.
bool app_handle(const char *line);

// A line that is no command: if its first word names a program, run it and
// return true
bool app_try_run(const char *line);

#endif // APP_H
