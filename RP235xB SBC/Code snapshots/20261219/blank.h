#ifndef BLANK_H
#define BLANK_H
// Screen blanking: the HDMI picture goes black after some minutes with no
// key or mouse at this screen (blank.c).
#include <stdbool.h>

void blank_task(void);                  // from the background loop
bool blank_handle(const char *line);    // 'blank', 'blank MIN', 'blank now'
int  blank_minutes(void);               // 0: never
bool blank_set_minutes(int minutes);    // kept in the EEPROM (false: only until a restart)
bool blank_active(void);
bool blank_sleep(void);                 // true: blanking turns the HDMI signal off (the monitor can sleep)
bool blank_set_sleep(bool on);          // kept in the EEPROM
void blank_now(void);

#endif // BLANK_H
