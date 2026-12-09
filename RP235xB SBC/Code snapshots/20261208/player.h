#ifndef PLAYER_H
#define PLAYER_H

// Audio file player: WAV and MP3 files from the SD card to the WM8960 (I2S).
//
// The file is read and converted in the main loop (player_task) into a ring
// buffer in PSRAM (~1.4 s); the codec's DMA interrupt only copies finished
// frames out of it, so playback runs in the background while the console
// stays usable. Any sample rate is converted to the codec's 48 kHz.
//
// WAV: PCM 8/16/24/32-bit or 32-bit float, mono or stereo (more channels:
// the first two are played).
// MP3: MPEG-1/2/2.5 layer 3, CBR or VBR, any bitrate (minimp3, mp3dec.c).
// ID3 tags are skipped. The decoder's ~27 KB of working memory comes from
// the heap while an MP3 plays, or from PSRAM if the heap is short.
//
// Console: play FILE, play (status), pause (toggles), stop.

#include <stdbool.h>

void player_task(void);         // call often (idle loop): keeps the buffer full
void player_stop(void);         // stop and release the codec (quietly)
bool player_active(void);
void player_print_status(void); // one or two lines, for 'play' and 'audio'

// If 'line' is a player command, handle it and return true
bool player_handle(const char *line);

#endif // PLAYER_H
