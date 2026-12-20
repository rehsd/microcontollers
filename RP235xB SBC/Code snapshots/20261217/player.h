#ifndef PLAYER_H
#define PLAYER_H

// Audio file player: WAV and MP3 files from the SD card (or a thumb drive) to
// the WM8960 (I2S), and MP3 streams for the internet radio (radio.c).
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

// An MP3 stream instead of a file (radio.c). read() gives what has arrived
// (0 if nothing yet); ended() says no more will come; poll() (may be NULL) is
// called between frames, to keep the data coming. Decodes the first frame
// before returning, so call it with a few KB waiting. NULL, or what's wrong.
#include <stddef.h>
#include <stdint.h>
const char *player_stream_start(const char *label, size_t (*read)(uint8_t *buf, size_t max), bool (*ended)(void),
                                void (*poll)(void));
bool player_streaming(void);
void player_set_paused(bool paused);
typedef struct {
    int      kbps, hz, channels, buffer_pct;
    uint32_t buffered_ms, underruns, played_s;
    bool     paused;
    bool     file, mp3;         // playing a file (not a stream); an MP3
    uint32_t length_s;          // a file's length (MP3: estimated from the average bit rate so far)
    const char *name;           // the file, or the stream's label
} player_info_t;
void player_stream_info(player_info_t *info);     // for files too ("stream" is historical)
// Play a .wav or .mp3 file, stopping whatever plays now. NULL, or what's wrong.
const char *player_play_file(const char *path);

#endif // PLAYER_H
