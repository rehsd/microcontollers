#ifndef SCHED_H
#define SCHED_H

// Scheduled tasks: console commands run at set times, from \CONFIG\SCHEDULE.CFG
// on the SD card (the folder is made with the first 'sched add'). One task a line:
//
//   2:00am daily ntp                 a time (12- or 24-hour), the days, a command
//   07:30 mon-fri echo Good morning  days: daily, weekdays, weekends, or a list
//   18:00 sat,sun backup             of mon..sun with ranges (mon-fri,sun)
//   every 15 temp >> \temp.log       every N minutes, counted from midnight
//   # a comment (also :: and rem)    (1 to 1440)
//
// The command can be anything typed at the prompt, a batch file included; its
// output goes to every console. Use full paths (\temp.log): a task runs in
// whatever folder the console is in.
//
// Tasks run from the main loop, between commands: a task that comes due while
// a command (the editor, a game, a long copy) is running starts when it ends,
// up to 10 minutes late; after that it waits for its next time. Each timed
// task runs at most once a day, so the clock going back an hour (daylight
// time ending) doesn't run it twice. The clock is the DS3231's local time.
//
//   sched                        the tasks and when each runs next
//   sched add TIME DAYS COMMAND  add a line to the file
//   sched add every N COMMAND
//   sched del N                  remove task N
//   sched run N                  run task N now
//
// The file can also be changed with 'edit \config\schedule.cfg'; it is read again
// within a minute of changing.

#include <stdbool.h>
#include "fs.h"                     // CONFIG_DIR

#define SCHED_FILE          CONFIG_DIR "/SCHEDULE.CFG"
#define SCHED_SHOWN         "\\CONFIG\\SCHEDULE.CFG"    // as the user types it
#define SCHED_MAX           16              // tasks
#define SCHED_LATE_MIN      10              // how late a task may still start

// From the main loop only (never from inside a command): runs a task that
// is due. Cheap when there is nothing to do.
void sched_poll(void);

bool sched_handle(const char *line);

// For Settings. find: the first task whose command is 'word' (and its
// arguments), as "2:00 AM daily: backup thumb1 /y". add: a line as for 'sched
// add' (NULL, or why not). remove: every task whose command is 'word'.
bool sched_find(const char *word, char *out, size_t n);
const char *sched_add(const char *spec);
const char *sched_remove(const char *word);

#endif // SCHED_H
