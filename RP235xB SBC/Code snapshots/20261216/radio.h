#ifndef RADIO_H
#define RADIO_H

// Internet radio: MP3 streams over HTTP (Icecast / SHOUTcast) to the WM8960,
// in the background (see radio.c). Console: radio URL, radio, radio stop.

#include <stdbool.h>
#include <stdint.h>

enum { RADIO_OFF, RADIO_CONNECTING, RADIO_BUFFERING, RADIO_PLAYING, RADIO_ERROR };

typedef struct {
    int      state;                 // RADIO_*
    char     url[200];
    char     station[64];           // icy-name
    char     genre[48];
    char     title[128];            // "now playing" (ICY StreamTitle)
    uint32_t title_changes;         // goes up with each new title
    char     error[80];             // why it stopped (RADIO_ERROR)
    int      kbps, hz, channels;
    uint32_t seconds;               // played
    int      buffer_pct, buffered_s;
    uint32_t rebuffers, underruns;  // times it ran dry; output frames of silence
    uint64_t bytes, started;
    bool     ever_played;
} radio_status_t;

// Connect and start (playback follows once a few seconds have arrived).
// Waits for the connection: up to about 10 s. False: radio_get_status()'s
// error says why.
bool radio_play(const char *url);
void radio_stop(void);
bool radio_active(void);
void radio_get_status(radio_status_t *st);
void radio_task(void);                      // background (main.c)
void radio_set_idle_hook(void (*fn)(void)); // while connecting
int  radio_socket(void);                    // the W5500 socket it's using, or -1
bool radio_handle(const char *line);        // console

#endif // RADIO_H
