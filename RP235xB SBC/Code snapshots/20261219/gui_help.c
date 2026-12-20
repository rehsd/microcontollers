// shredx Help: a page for each app and for getting around the desktop, and
// the console's commands (the same text 'help TOPIC' prints, caught when
// Help opens, so it never falls behind). Pages are listed on the left; the
// box above them searches every page, and the matches are marked in the
// page shown (Enter: the next one). F1 anywhere opens the page for the
// window in front.
//
// A page's text: "# " starts a heading, "- " a point (wrapped under itself),
// a blank line a gap. Command pages are shown in the fixed-width font, as
// the console has them.

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "tusb.h"
#include "gui.h"
#include "gui_widgets.h"
#include "console.h"

#define HW_W        620
#define HW_H        400
#define LIST_W      150
#define PAD         8
#define SEARCH_H    22
#define ROWS_MAX    3000
#define CMD_TEXT    (12 * 1024)         // one console topic's text, at most

typedef struct { const char *title, *text; } page_t;

static const page_t pages[] = {
{ "Getting around",
"# The desktop\n"
"- The icons on the left start the apps; double-click one. The Start button (or the Windows key, or Ctrl+Esc) lists them too, with Exit to text console at the bottom.\n"
"- Shortcuts: right-click a file or folder in Files (or a program in Programs) > Add to desktop. Right-click a shortcut to open, rename or remove it; double-click opens it. They're kept in \\CONFIG\\DESKTOP.CFG.\n"
"- A command as a shortcut: right-click the desktop > New command shortcut..., type the command (security report, selftest, dir \\BIN) and a name. Double-clicking it runs the command in the Terminal.\n"
"- Right-click the desktop > Hide the apps' icons leaves only your shortcuts (the Start menu still has every app); the same menu shows them again.\n"
"- Search: with the Start menu open, just type. Apps come up at once (\"music\" finds the Media Player), with Doom, NES, the programs in \\shredx and your desktop shortcuts by name; then files and folders on the SD card whose names have it in them. Up and Down pick one, Enter (or a click) opens it; Backspace or Esc goes back to the menu.\n"
"- The taskbar has a button for each open window: click one to bring it to the front, or click the one in front to minimize it.\n"
"- At the right end: the speaker (volume) and the clock (a calendar). See \"Clock and volume\".\n"
"\n"
"# Windows\n"
"- Drag the title bar to move a window. Drag its right edge, bottom edge or bottom-right corner to resize it (the pointer turns into a two-way arrow there).\n"
"- The buttons at the top right minimize, maximize (or restore) and close.\n"
"- Each kind of window opens again where you left it, and at the same size if it can be resized (kept in \\CONFIG\\WINDOWS.CFG).\n"
"\n"
"# Keys\n"
"- Alt+Tab: hold Alt and press Tab to see every window, with a picture of each, most recently used first. Tab moves on (Shift+Tab, or the arrows, go back); let go of Alt to switch to the one picked. A click picks one too; Esc leaves things as they were. A quick Alt+Tab swaps the two front windows.\n"
"- Alt+F4: close the window in front.\n"
"- Alt + a menu's underlined letter opens that menu; then the underlined letter picks an item.\n"
"- Print Screen: the whole screen to a PNG in \\Pictures. Alt+Print Screen: just the window in front.\n"
"- F1: this Help, at the page for the window in front.\n"
"\n"
"# Locking and blanking\n"
"- With the console login on (Settings > Security), the screen locks after the idle time and asks for the password. Programs and copies keep running meanwhile.\n"
"- The screen can also go black after some minutes with no key or mouse (Settings > General > Blank after). A key or the mouse brings it back; that key isn't typed.\n"
"- Settings > General > When blank: a black picture with the HDMI signal still on, or the signal off too, so the monitor goes to sleep (it takes a second or two to wake). Remote control works either way and doesn't wake the monitor.\n"
"- If someone has remote control of the screen, the lock screen says so, and from where.\n"
},
{ "Remote control",
"# From a browser\n"
"- The web page's Screen tab shows this screen. With remote control allowed, Take control there lets a PC use the keyboard and mouse here: type and click over the picture as if it were this screen.\n"
"- Buttons send the keys a PC keeps for itself: Win, Alt+F4, Alt+Tab, Ctrl+W, Ctrl+C and Esc. Full screen fills the PC's screen with it.\n"
"- Let go ends it, as does closing the page (after 10 seconds). One PC has control at a time: another taking control ends the first one's.\n"
"\n"
"# Here\n"
"- REMOTE shows on the taskbar while someone has control, and a message says who took it or let go. The consoles, a locked screen included, say so too.\n"
"- The keyboard and mouse here keep working alongside.\n"
"\n"
"# Allowing it\n"
"- Off at first: Settings > Security > Remote control, or 'web remote on' in the Terminal. It needs the web server on with HTTPS, and its password.\n"
"- 'web remote end' (or turning it off) cuts off whoever has control. Each session is in \\Reports\\security.log.\n"
},
{ "Clock and volume",
"# Clock\n"
"- Click the time for a calendar: the time with seconds, today's date, and the month with today marked.\n"
"- The arrows (or the mouse wheel) go to other months; click the month's name to come back to this one.\n"
"- The time comes from the board's clock, set by NTP over the network or with 'date set'. The time zone is in Settings > General.\n"
"\n"
"# Volume\n"
"- Click the speaker for a slider: drag it, click along it, or turn the wheel. Mute remembers the level to go back to.\n"
"- Turning the wheel over the speaker changes the volume without opening anything.\n"
"- The level is kept for the next start once the slider closes (or a moment after the wheel stops).\n"
},
{ "Files",
"# Getting around\n"
"- Double-click a folder (or Enter) to open it. Back, and Up (or Backspace, Alt+Up) go back. The places on the left are the SD card and any thumb drives.\n"
"- Click a column's title to sort by it; again to reverse. The list keeps up by itself (it looks every 2 seconds while it shows); F5 reads the folder again at once.\n"
"- Type a path in the box at the top and press Enter to go there.\n"
"\n"
"# Opening files\n"
"- Double-click (or Enter): text in Notepad, .RTF documents in WordPad, pictures in the Image viewer, MP3 and WAV in the Media Player, programs (.bin, .binx) run, .BAS files run in QBasic's window (Ctrl+Enter, or right-click > Edit in QBasic, opens one in the editor).\n"
"- A ZIP shows what's in it (in the Terminal); right-click > Extract all takes it apart into a folder of its name.\n"
"\n"
"# Changing things\n"
"- Ctrl+C copy, Ctrl+X cut, Ctrl+V paste, F2 rename, Delete deletes (it asks first; there is no recycle bin). Copies run in the background, with progress at the bottom.\n"
"- Ctrl-click and Shift-click pick several items.\n"
"- Right-click for the menu: New folder, Add to ZIP..., and Properties.\n"
"- Properties (Alt+Enter): type, what opens it, size and space taken on the card, what a folder holds, the date, and the attributes (read-only, hidden, system, archive), which can be changed. With nothing picked: the folder itself, or at the top of a drive, the drive (file system, size, free space).\n"
},
{ "Notepad",
"# Text\n"
"- Plain text files up to 512 KB. Files with Windows line ends (CR LF) are saved with them again.\n"
"- Ctrl+N new, Ctrl+O open, Ctrl+S save; File > Save as.\n"
"- Format > Word wrap breaks long lines at the window's edge (for this session).\n"
"- QBasic (.BAS) and C (.C, .H) files are shown in color: keywords, strings, numbers and comments. Format > Syntax colors turns it off (for this session).\n"
"\n"
"# Editing\n"
"- Ctrl+Z undo, Ctrl+Y (or Ctrl+Shift+Z) redo. Typing comes back a word at a time; Replace all comes back in one step.\n"
"- Ctrl+X, Ctrl+C, Ctrl+V cut, copy and paste; Ctrl+A selects everything. Double-click selects a word.\n"
"- Ctrl+Left and Ctrl+Right move a word at a time; Ctrl+Home and Ctrl+End to the start and end.\n"
"- Ctrl+G goes to a line by its number (the file's lines, not word wrap's rows).\n"
"\n"
"# Find and Replace\n"
"- Ctrl+F finds (what's selected is filled in). F3 finds the next, Shift+F3 the one before.\n"
"- Ctrl+H replaces: Replace changes the one found and finds the next; Replace all changes every one.\n"
"- Match case and Wrap around are boxes in the Find window.\n"
},
{ "WordPad",
"# Documents\n"
"- Documents with formatting, kept as RTF (.rtf): WordPad, Word and LibreOffice on a PC open them, and their RTF opens here (what WordPad can show of it: fonts become Sans or Mono, sizes the nearest of four, colors the nearest of 16; pictures and tables are left out).\n"
"- Plain .txt files open too (in the Mono font). Saving with a .txt name keeps just the text.\n"
"- Ctrl+N new, Ctrl+O open, Ctrl+S save; File > Save as. Up to 256 KB of text.\n"
"- Double-clicking a .rtf file in Files opens it here.\n"
"\n"
"# Formatting\n"
"- The toolbar: Sans or Mono, the size (9, 11, 13 or 15 points; - and + or a click on the number), bold, italic, underline, strikeout, the text color, alignment, bullets, numbering and indents. Its buttons show what's at the cursor.\n"
"- With text selected a button changes it; with nothing selected it changes what you type next.\n"
"- Ctrl+B bold, Ctrl+I italic, Ctrl+U underline, Ctrl+] bigger, Ctrl+[ smaller, Ctrl+Space plain.\n"
"- Ctrl+L left, Ctrl+E center, Ctrl+R right. Tab at the start of a list item (or with lines selected) indents, Shift+Tab outdents; Enter on an empty list item ends the list.\n"
"\n"
"# Editing\n"
"- Ctrl+Z undo (formatting changes too), Ctrl+Y redo.\n"
"- Ctrl+X, Ctrl+C, Ctrl+V cut, copy and paste. Pasting what WordPad copied keeps its formatting; other programs get the text.\n"
"- Ctrl+F finds, F3 finds the next; Ctrl+H replaces every one.\n"
},
{ "Paint",
"# Drawing\n"
"- Pencil (P), brush (B), line (L), rectangle (R), ellipse (E), fill (F), eraser (X) and color picker (I). Rectangles and ellipses come as outlines or filled.\n"
"- The left button draws in the first color, the right button in the second.\n"
"- Ctrl+Z undoes. Zoom with 1, 2, 4 and 8; the arrows move around a zoomed picture.\n"
"\n"
"# Files\n"
"- Saves 8-bit BMP or PNG (by the name's ending). Opens BMP, PNG, JPEG and GIF; bigger pictures are shrunk to fit 1024 x 768.\n"
"- Ctrl+N new, Ctrl+O open, Ctrl+S save.\n"
},
{ "Image viewer",
"- PNG, JPEG, GIF and BMP pictures (an animated GIF: its first frame), shrunk to fit the window, or at their real size (Z or Enter switches) and dragged around with the mouse.\n"
"- Left and Right (or Page Up / Page Down, Space, Backspace) go through the other pictures in the same folder.\n"
"- Ctrl+O opens another. Screenshots are kept in \\Pictures.\n"
},
{ "Media Player",
"- MP3 and WAV files through the headphones and speaker, with the other files in the same folder as a playlist; the next one starts when one ends.\n"
"- Space plays and pauses. Ctrl+Right and Ctrl+Left go to the next and previous file. + and - (or Ctrl+Up, Ctrl+Down) change the volume.\n"
"- The music carries on with the window closed (as 'play' does at the console); Task Manager can stop it.\n"
"- Ctrl+O opens a file.\n"
},
{ "Calculator",
"- Ordinary arithmetic in decimal, and whole numbers in hex and binary as 32-bit values (negative ones as two's complement), with AND, OR, XOR, NOT, shifts and MOD.\n"
"- The value always shows in all three bases; click one (or F6 decimal, F5 hex, F8 binary) to work in it.\n"
"- Keys: digits, A-F in hex, + - * / = Enter, Backspace, Esc (clear all), Delete (clear entry), & | ^ ~ < > %. Ctrl+C and Ctrl+V copy and paste the value.\n"
"- Right-click the display for a menu.\n"
},
{ "AI",
"# Asking\n"
"- Type a question in the box at the bottom and press Enter (Shift+Enter starts a new line). The answer appears as it's written; Esc or Stop ends it early. Up, in an empty box, brings back what you last asked.\n"
"- It remembers the conversation: the newest part that fits goes with each question. New chat starts over.\n"
"- Answers come from Groq's language models (api.groq.com). They know a lot about how things work, code, and writing, but nothing live (weather, news, prices), and they can get exact details wrong: check numbers against a datasheet.\n"
"\n"
"# Copying\n"
"- Drag over text to highlight it, then Ctrl+C (or right-click > Copy). With nothing highlighted, Ctrl+C copies the last answer.\n"
"- Right-click a code block > Copy this code block: just the code, ready to paste into Notepad and save (a QBasic program as a .BAS, say).\n"
"- Right-click a message to copy it, or the whole conversation.\n"
"\n"
"# The API key\n"
"- Get a free key at console.groq.com (API Keys), then type 'ai key set' at the console. It's kept encrypted in the EEPROM, locked with the console password, never shown, and sent only to api.groq.com over HTTPS.\n"
"- Signing in at the console unlocks it ('ai unlock' does too). 'ai key' says whether one is stored and unlocked.\n"
"\n"
"# Settings\n"
"- Settings opens \\CONFIG\\AI.CFG in Notepad: the model (openai/gpt-oss-120b; openai/gpt-oss-20b is faster), options such as reasoning_effort, the longest answer, and the instructions the model is given. Changes count from the next question.\n"
"- The free plan allows a few questions a minute and about a hundred a day.\n"
"- At the prompt (also over telnet or SSH): ai QUESTION prints the answer.\n"
},
{ "Hex editor",
"# What it opens\n"
"- A file (Ctrl+O, or in Files: right-click > Open in Hex editor), up to 2 MB.\n"
"- The EEPROM (File > Open the EEPROM): the whole chip, whatever its size. Saving writes only the bytes that changed, after asking, and checks each one; the security log notes it. It holds the passwords, keys and settings, so make an 'eeprom backup' first.\n"
"- Memory (File > View boot ROM, flash, PSRAM or SRAM), read-only, at its real addresses, read again twice a second.\n"
"\n"
"# Editing\n"
"- Bytes are overwritten, never inserted or deleted, so offsets don't move. Type hex digits in the hex column, or characters in the text column; Tab moves between them.\n"
"- Changed bytes are red until saved. Ctrl+Z undo, Ctrl+Y redo. Ctrl+S saves; File > Save as writes a copy.\n"
"- Select with Shift and the arrows, or drag. Ctrl+C copies hex text (\"4E 45 53\") from the hex column, or the characters from the text column; Ctrl+V overwrites from the cursor the same way. File > Save selection as writes the selected bytes to a file (a piece of flash, say).\n"
"\n"
"# Finding your way\n"
"- Ctrl+F finds bytes in hex (4E 45 53 1A) or text in quotes (\"NES\"); F3 and Shift+F3 find the next and the one before.\n"
"- Ctrl+G goes to an offset in hex (1F00), or in decimal after # (#7936); in memory, an address (20001000) also works.\n"
"- The status bar shows the byte at the cursor in hex, decimal and as a character, and the 16- and 32-bit values starting there (little-endian).\n"
},
{ "Terminal",
"- The HDMI console in a window: every command works here (see the Commands pages). There is one console, so one Terminal: closing it only hides it.\n"
"- Programs (.bin) run in it; desktop programs (.binx) get windows of their own.\n"
"- Some things in Files (ZIPs, running .BAS programs) type their command into the Terminal, so you can watch them.\n"
},
{ "Programs",
"- Desktop programs (NAME.binx) in \\shredx on the SD card, as icons; double-click one (or Enter) to run it. Several can run at once.\n"
"- Doom and NES come first when they're installed in flash (Doom also needs its WAD, \\DOOM\\DOOM1.WHX, on the SD card). Starting one restarts the board into it (it asks first); quit Doom, or NES's Settings > Return to boot loader, to come back.\n"
"- Right-click a program > Add to desktop puts a shortcut to it on the desktop.\n"
"- A program's icon: NAME.icn beside NAME.binx (the program kit makes one from a PNG). It shows here, in the Start menu's Programs list and search, on desktop shortcuts and in the program's window. Without one, the usual program icon is used.\n"
"- Programs copied in while it's open show up when the window comes to the front.\n"
"- Programs come from the program kit (shred OS SDK): browser, mines, radio, speak, talk, qbasic, Visual Basic and others.\n"
},
{ "Visual Basic",
"- A program from the kit (vb.binx in \\shredx), named Visual Basic in the Start menu's Programs. A Visual Basic in the style of Visual Basic 6: draw forms with controls, then write what happens when they're used (Command1_Click).\n"
"- The window is laid out as VB6's is: the toolbox on the left, the form or its code in the middle with the Immediate window under it, the Project and Properties windows on the right.\n"
"- Controls: Label, TextBox, CommandButton, CheckBox, OptionButton, Frame, ListBox, ComboBox, scroll bars, PictureBox, Image, Shape, Line, Timer, the Drive, Dir and File list boxes, and Board (the board's 7-segment display, OLED, LED, GPIO pins, MCP23S17, temperature and supply voltages).\n"
"- F5 runs the program; F9 sets a breakpoint, F8 steps, and the Immediate window works while it's paused. The AI menu asks Groq about your code.\n"
"- Projects are saved as VB6 .vbp and .frm files. File > Make Project.binx makes a project a program of its own, in \\shredx.\n"
"- In the Terminal: 'vb \\VB\\CLOCK.VBP' opens a project; 'vb /run \\VB\\CLOCK.VBP' just runs it.\n"
},
{ "Web browser",
"# Pages\n"
"- A program from the kit (browser.binx in \\shredx). Text, headings, lists, links, tables, pictures (PNG, JPEG, GIF), forms, and JavaScript (a page's scripts run on the page; jQuery works). The home page has a search box and bookmarks.\n"
"- Big web apps still don't come out (no fetch or XMLHttpRequest, canvas or CSS layout), so lite and text-only sites work best. F1 in the browser lists its limits.\n"
"- HTTPS sites are checked against \\CONFIG\\CACERTS.PEM. Files that aren't pages are saved in \\DOWNLOAD.\n"
"\n"
"# Cookies and the cache\n"
"- Cookies are kept in memory only, never on the card, and forgotten when the browser closes.\n"
"- Pages, scripts and pictures are cached in \\CACHE\\WEB (16 MB at most), so Back and Forward are quick. The round arrow button, Ctrl+F5 or Shift+F5 loads a page fresh; Ctrl+Shift+Delete forgets the cookies and empties the cache.\n"
"\n"
"# Keys\n"
"- Ctrl+L (or F6): the address; type an address, or words to search. Enter goes; Esc stops.\n"
"- Alt+Left and Alt+Right (or Backspace, the mouse's side buttons): back and forward. F5 reloads. Alt+Home: the home page.\n"
"- Ctrl+Plus and Ctrl+Minus: the text size (Normal, Large, Larger); Ctrl+0: Normal. It's kept for next time.\n"
"- Ctrl+D bookmarks the page (BOOKMARK.TXT beside the program). Space, Page Up/Down, the arrows and the wheel scroll.\n"
"- Ctrl+J turns JavaScript off and on; F12 turns on a debug log (\\Reports\\browser.log). Both show at the right end of the status bar, where a click turns either over. F1 lists every key.\n"
},
{ "Task Manager",
"- What's running now: the program or console command (and on which console), the servers that are on, music or the radio, thumb drives, and the windows. It looks again every second.\n"
"- The button on the right does what fits the item: Stop (a command gets Ctrl+C; a server goes off; the music stops), Eject (a thumb drive) or Close (a window). Delete does the same.\n"
"- Switch to brings a window to the front (or double-click it).\n"
"- The top line has how busy each core is and the free memory. The System monitor has graphs.\n"
},
{ "System monitor",
"- How busy each processor core is, the chip's temperature, and the 5 V and 3.3 V supplies, as graphs of the last minute; memory and how long it's been running.\n"
"- Details (on the RAM bars): the Memory window. Where the internal RAM goes (the frame buffer, code and variables, the heap in use and free), the most the heap has reached and the most one allocation can get, each core's stack at its deepest since start-up, the PSRAM by owner (with each running program), and the heap and the PSRAM pool over the last ten minutes. 'memory' in the Terminal shows the same.\n"
"- Map (on the PSRAM bar): the PSRAM map. A strip of all of the PSRAM, colored by what it's for, and a list: shred OS's own buffers (by part: HTTPS, SSH, the consoles' scrollback...), shredx's windows, buffers shred OS borrows for a while (zip, edit, the radio), each program, and what's free. Click a row to see it on the strip, or the strip to find its row; click a column's title to sort by it (Size: biggest first).\n"
"- Hardware lists everything on the board and plugged into it, and what each is doing (every two seconds).\n"
},
{ "Firmware Update",
"- Start > System > Firmware Update puts a new shred OS on the board: Choose the rp235x.uf2 your build made (on the SD card or a thumb drive), and it's checked first. Nothing changes until Install.\n"
"- Install asks first, then the board restarts after a 10-second countdown on every console ('update cancel' at a console stops it). The bootloader copies the new version in (the LED blinks fast for a while) and starts it. Don't switch the board off meanwhile.\n"
"- The version that was running is kept as the rollback copy. If the new one fails to start three times, the bootloader puts the rollback copy back by itself; Roll back does it by hand.\n"
"- The new version checks in after it has run for 30 seconds (the screen blanks for a moment). A power cut part-way through an update is finished at the next start.\n"
"- The same is in the Terminal ('help update') and on the web page's Firmware tab (HTTPS and the web password). Installs and rollbacks go in the security log.\n"
},
{ "Settings",
"# General\n"
"- Pointer speed; Blank after (the screen goes black when no one has used it for that long) and When blank (keep the HDMI signal on, or turn it off so the monitor sleeps); the time zone and daylight saving.\n"
"- The volume is on the taskbar: click the speaker.\n"
"\n"
"# Network\n"
"- The W5500's link, and the address: from DHCP or set by hand (IP address, subnet mask, gateway, DNS server; Apply puts it in use).\n"
"\n"
"# Services\n"
"- Telnet (a console, port 23), FTP (files in \\ftproot, port 21), the web page (status, files and a console, HTTP or HTTPS), SSH (a console and SFTP, encrypted, port 22).\n"
"- Each needs its own password before it starts; only a salted hash is kept, in the EEPROM. Each can start at power-on.\n"
"- Telnet and FTP aren't encrypted: SSH and HTTPS are.\n"
"\n"
"# Security\n"
"- The console login for the USB serial port and this screen: on or off, its password, and how long before an idle console locks.\n"
"- Remote control: whether the web page's Screen tab may use this screen's keyboard and mouse (see \"Remote control\").\n"
"\n"
"# Backup\n"
"- When the last backup was made, how fast the last ones went (to a thumb drive, and as a web download), and a nightly backup: a scheduled task at 2:00 AM ('backup thumb1 /y'), on or off. The drive has to be in.\n"
"- A backup is the whole SD card as one ZIP: 'backup thumb1' in the Terminal, or Back up the SD card on the web page's Files tab.\n"
"\n"
"# Advanced\n"
"- The PSRAM's speed, the W5500's SPI speed, the SD card's speed, and whether to restart the board if it stops responding (after 30, 60 or 120 seconds). Changes here wait for Apply, which warns first and asks you to confirm.\n"
"- A new PSRAM speed is tried before it's kept: the board restarts with it and asks whether to keep it. If that start-up crashes, hangs or gets no answer in two minutes, the next start uses the old speed.\n"
"- A new SD card speed is tried on the card first. If the card misbehaves later, 'advanced sd 21' in the Terminal sets it back, and 'advanced reset' puts the network, SD card and hang settings back as they came.\n"
},
{ "ZIP files",
"- 'zip NAME.zip ITEMS...' makes a ZIP of files, folders (with everything in them) and wildcards (*.txt). It's compressed (deflate); /9 is the smallest, /0 only stores. Pictures, sound and ZIPs are stored as they are (they're compressed already).\n"
"- 'unzip NAME.zip' takes it apart into a folder named after it, beside it ('unzip NAME.zip .' puts it in the folder you're in). It asks before replacing a file (/y doesn't).\n"
"- 'unzip NAME.zip /l' lists what's in it; /t tests it (every file read and checked).\n"
"- A password: 'zip NAME.zip ITEMS /p' asks for one (typed twice, shown as *) and encrypts each file with AES-256, which 7-Zip, WinRAR and WinZip open. /p /c uses ZipCrypto instead: weak, but anything opens it, Windows' File Explorer too. File names and sizes show either way. unzip asks for the password when it meets an encrypted file, and reads both kinds.\n"
"- In Files: open a ZIP to see what's in it; right-click > Extract all; pick items and right-click > Add to ZIP... It asks for the ZIP's name, how much to compress (Normal, Smallest or No compression) and whether it has a password (AES-256 or ZipCrypto, typed twice in hidden boxes), then shows how it goes in a small window, with Stop.\n"
"- ZIPs from a PC work, as do 'backup' ZIPs. Names that would put files outside the folder (\"..\") are refused.\n"
},
};
#define NPAGES ((int)(sizeof pages / sizeof pages[0]))

// The console's help topics follow the pages above. Their text is caught
// when Help opens and let go when it closes (shredx's memory starts afresh
// each time shredx does); the titles are in that memory too, not in SRAM.
#define CMD_MAX 16
static char *cmd_text[CMD_MAX];
static char (*cmd_title)[32];
static int ncmd;

typedef struct { uint32_t off; uint16_t len; uint8_t style; int16_t x; } row_t;   // style: 0 text, 1 heading, 2 fixed
enum { S_TEXT, S_HEAD, S_FIXED, S_GAP };

typedef struct {
    gw_form_t form;
    gw_t *search, *list;
    int shown[NPAGES + CMD_MAX];    // the pages in the list (those the search finds)
    int nshown, page;               // page: an index into all pages (-1: none)
    row_t *rows;
    int nrows, top, laid_w;
    int match_row;                  // (Enter in the search box: the row of the match shown)
    bool thumb_drag;
    int thumb_off;
} help_t;

static gui_win_t *help_win;

static int npages_all(void) { return NPAGES + ncmd; }
static const char *page_title(int i) { return i < NPAGES ? pages[i].title : cmd_title[i - NPAGES]; }
static const char *page_text(int i) { return i < NPAGES ? pages[i].text : cmd_text[i - NPAGES]; }
static bool page_fixed(int i) { return i >= NPAGES; }

static const char *find_ci(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return NULL;
    for (; *hay; hay++) if (!strncasecmp(hay, needle, n)) return hay;
    return NULL;
}

// The console's help, a topic at a time (once a shredx session)
static void catch_commands(void) {
    if (ncmd) return;
    if (!cmd_title) cmd_title = gui_alloc(CMD_MAX * sizeof cmd_title[0]);
    if (!cmd_title) return;
    int n = console_help_count();
    for (int i = 0; i < n && ncmd < CMD_MAX; i++) {
        const char *name, *summary;
        console_help_topic(i, &name, &summary);
        char *t = gui_alloc(CMD_TEXT);
        if (!t) break;
        console_capture_begin(t, CMD_TEXT);
        print_help(name);
        console_capture_end();
        // (the heading's own line is dropped: the page's title says it)
        char *s = t;
        while (*s == '\n' || *s == '\r') s++;
        if (s != t) memmove(t, s, strlen(s) + 1);
        cmd_text[ncmd] = t;
        snprintf(cmd_title[ncmd], sizeof cmd_title[0], "Commands: %s", name);
        bool caps = strlen(name) <= 3;              // ("sd", "usb": SD, USB; "system": System)
        for (char *c = cmd_title[ncmd] + 10; *c; c++) if (caps || c == cmd_title[ncmd] + 10) *c = (char)toupper((unsigned char)*c);
        ncmd++;
    }
}

// ---------------------------------------------------------------------------
// Laying out a page into rows
// ---------------------------------------------------------------------------

static gfx_rect_t text_rect(gui_win_t *w) {
    return gfx_rect(LIST_W + 2 * PAD, PAD, w->client.w - LIST_W - 3 * PAD - GW_SCROLL_W, w->client.h - 2 * PAD);
}

static void add_row(help_t *h, uint32_t off, int len, int style, int x) {
    if (h->nrows >= ROWS_MAX) return;
    h->rows[h->nrows++] = (row_t){ off, (uint16_t)len, (uint8_t)style, (int16_t)x };
}

static int width_of(const gfx_font_t *f, const char *s, int n) {
    int wpx = 0;
    for (int i = 0; i < n; i++) wpx += gfx_char_width(f, s[i]);
    return wpx;
}

static void layout(gui_win_t *w) {
    help_t *h = w->data;
    h->nrows = 0;
    h->laid_w = w->client.w;
    if (h->page < 0) return;
    const char *t = page_text(h->page);
    bool fixed = page_fixed(h->page);
    int avail = text_rect(w).w;
    for (const char *line = t; *line; ) {
        const char *end = strchr(line, '\n');
        int len = end ? (int)(end - line) : (int)strlen(line);
        while (len && line[len - 1] == '\r') len--;
        int style = fixed ? S_FIXED : S_TEXT, indent = 0, skip = 0;
        const gfx_font_t *f = fixed ? &font_term : &font_ui;
        if (!len) add_row(h, (uint32_t)(line - t), 0, S_GAP, 0);
        else {
            if (!fixed && line[0] == '#' && line[1] == ' ') { style = S_HEAD; skip = 2; f = &font_ui_bold; }
            else if (!fixed && line[0] == '-' && line[1] == ' ') { skip = 2; indent = 14; }
            const char *p = line + skip;
            int left = len - skip, x = indent, first = 1;
            while (left > 0) {                          // wrap at the last space that fits
                int fit = 0, last_sp = -1, wpx = 0, room = avail - x;
                while (fit < left) {
                    int cw = gfx_char_width(f, p[fit]);
                    if (wpx + cw > room) break;
                    wpx += cw;
                    if (p[fit] == ' ') last_sp = fit;
                    fit++;
                }
                int take = fit;
                if (fit < left && last_sp > 0) take = last_sp + 1;
                if (take <= 0) take = 1;
                add_row(h, (uint32_t)(p - t), take, style, x | (first && indent && style == S_TEXT ? 0x4000 : 0));
                p += take;
                left -= take;
                first = 0;
                if (fixed) x = 16 * 6 < avail / 2 ? 16 * 6 : 0;   // (a wrapped command line goes on under its text, as the console's do)
            }
        }
        if (!end) break;
        line = end + 1;
    }
}

static int row_h(int style) { return style == S_FIXED ? 13 : style == S_GAP ? 8 : style == S_HEAD ? 22 : 17; }

static int rows_fit(gui_win_t *w, int from) {
    help_t *h = w->data;
    int y = 0, n = 0, H = text_rect(w).h;
    for (int i = from; i < h->nrows; i++) { y += row_h(h->rows[i].style); if (y > H) break; n++; }
    return n;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

static void draw_page(gui_win_t *w) {
    help_t *h = w->data;
    gfx_rect_t tr = text_rect(w);
    gfx_surf_t s = gfx_sub(&w->client, tr.x - PAD, 0, tr.w + 2 * PAD + GW_SCROLL_W, w->client.h);
    gfx_fill(&s, 0, 0, s.w, s.h, 0xFF);
    gfx_frame(&s, 0, 0, s.w, s.h, GUI_C_INACTIVE);
    if (h->page < 0) {
        gfx_text(&s, PAD, PAD, &font_ui, "Nothing found.", GUI_C_TEXT_DIM, GFX_NONE, 0);
        gui_dirty(w, gfx_rect(tr.x - PAD, 0, s.w, s.h));
        return;
    }
    const char *t = page_text(h->page);
    const char *q = h->search->text;
    size_t qn = strlen(q);
    int y = PAD;
    for (int i = h->top; i < h->nrows; i++) {
        row_t *r = &h->rows[i];
        int rh = row_h(r->style);
        if (y + rh > s.h - PAD + 4) break;
        const gfx_font_t *f = r->style == S_FIXED ? &font_term : r->style == S_HEAD ? &font_ui_bold : &font_ui;
        int x = PAD + (r->x & 0x3FFF);
        if (r->x & 0x4000) {                            // a point's bullet
            gfx_fill(&s, PAD + 4, y + font_ui.h / 2 - 1, 4, 4, GUI_C_ACCENT);
        }
        char buf[256];
        int n = r->len < 255 ? r->len : 255;
        memcpy(buf, t + r->off, (size_t)n);
        buf[n] = '\0';
        int ty = y + (r->style == S_HEAD ? 6 : 1);
        if (qn) {                                       // the search's matches, marked
            for (int k = 0; k + (int)qn <= n; k++) {
                if (strncasecmp(buf + k, q, qn)) continue;
                int mx = x + width_of(f, buf, k), mw = width_of(f, buf + k, (int)qn);
                gfx_fill(&s, mx, ty - 1, mw, f->h + 2, i == h->match_row ? VIDEO_RGB(255, 182, 0) : VIDEO_RGB(255, 255, 85));
            }
        }
        gfx_text(&s, x, ty, f, buf, r->style == S_HEAD ? GUI_C_ACCENT : GUI_C_TEXT, GFX_NONE, s.w - x - GW_SCROLL_W - 2);
        y += rh;
    }
    gfx_surf_t sb = gfx_sub(&s, s.w - GW_SCROLL_W - 1, 1, GW_SCROLL_W, s.h - 2);
    gw_vscroll_paint(&sb, 0, 0, sb.h, h->nrows, rows_fit(w, h->top), h->top);
    gui_dirty(w, gfx_rect(tr.x - PAD, 0, s.w, s.h));
}

static void help_paint(gui_win_t *w) {
    help_t *h = w->data;
    if (h->laid_w != w->client.w) layout(w);
    gfx_fill(&w->client, 0, 0, w->client.w, w->client.h, GUI_C_FACE);
    h->list->r = gfx_rect(PAD, PAD + SEARCH_H + 6, LIST_W, w->client.h - 2 * PAD - SEARCH_H - 6);
    gw_form_paint(&h->form);
    draw_page(w);
}

static void scroll_to(gui_win_t *w, int top) {
    help_t *h = w->data;
    int fit = rows_fit(w, 0), maxtop = h->nrows - fit;
    if (top > maxtop) top = maxtop;
    if (top < 0) top = 0;
    if (top != h->top) { h->top = top; draw_page(w); }
}

static void show_page(gui_win_t *w, int page) {
    help_t *h = w->data;
    h->page = page;
    h->top = 0;
    h->match_row = -1;
    layout(w);
    const char *q = h->search->text;
    if (q[0] && page >= 0) {                            // the first match in view
        const char *t = page_text(page), *m = find_ci(t, q);
        if (m) for (int i = 0; i < h->nrows; i++)
            if ((uint32_t)(m - t) >= h->rows[i].off && (uint32_t)(m - t) < h->rows[i].off + h->rows[i].len + 1u) {
                h->match_row = i;
                h->top = i > 2 ? i - 2 : 0;
                break;
            }
    }
    draw_page(w);
}

// The list: every page, or those the search finds
static const char *cell(gw_t *g, int row, int col, const uint8_t **icon) {
    (void)col; (void)icon;
    help_t *h = g->form->win->data;
    return row >= 0 && row < h->nshown ? page_title(h->shown[row]) : "";
}

static void refilter(gui_win_t *w, int want) {
    help_t *h = w->data;
    const char *q = h->search->text;
    h->nshown = 0;
    for (int i = 0; i < npages_all(); i++)
        if (!q[0] || find_ci(page_title(i), q) || find_ci(page_text(i), q)) h->shown[h->nshown++] = i;
    gw_list_set_rows(h->list, h->nshown);
    int sel = 0;
    for (int k = 0; k < h->nshown; k++) if (h->shown[k] == want) sel = k;
    if (h->nshown) gw_list_select(h->list, sel, true);
    gw_redraw(h->list);
    show_page(w, h->nshown ? h->shown[sel] : -1);
}

static void on_search(gw_t *g) {
    gui_win_t *w = g->form->win;
    help_t *h = w->data;
    refilter(w, h->page);
}

static void on_pick(gw_t *g) {
    gui_win_t *w = g->form->win;
    help_t *h = w->data;
    int r = gw_list_selected(g);
    if (r >= 0 && r < h->nshown && h->shown[r] != h->page) show_page(w, h->shown[r]);
}

// Enter in the search box: the next match on this page (then the next page's)
static void next_match(gui_win_t *w) {
    help_t *h = w->data;
    const char *q = h->search->text;
    if (!q[0] || h->page < 0) return;
    const char *t = page_text(h->page);
    for (int i = h->match_row + 1; i < h->nrows; i++) {
        char buf[256];
        int n = h->rows[i].len < 255 ? h->rows[i].len : 255;
        memcpy(buf, t + h->rows[i].off, (size_t)n);
        buf[n] = '\0';
        if (find_ci(buf, q)) {
            h->match_row = i;
            int fit = rows_fit(w, h->top);
            if (i < h->top || i >= h->top + fit) h->top = i > 2 ? i - 2 : 0;
            scroll_to(w, h->top);
            draw_page(w);
            return;
        }
    }
    int k = 0;                                          // on to the next page that has it
    while (k < h->nshown && h->shown[k] != h->page) k++;
    if (h->nshown > 1) {
        k = (k + 1) % h->nshown;
        gw_list_select(h->list, k, true);
        gw_redraw(h->list);
        show_page(w, h->shown[k]);
    }
}

static bool help_event(gui_win_t *w, const gui_event_t *e) {
    help_t *h = w->data;
    gfx_rect_t tr = text_rect(w);
    switch (e->type) {
        case GUI_EV_RESIZE:
            layout(w);
            return true;
        case GUI_EV_KEY:
            if (e->key == HID_KEY_ESCAPE) {
                if (h->search->text[0]) { gw_set_text(h->search, ""); refilter(w, h->page); }
                else gui_window_close(w);
                return true;
            }
            if (h->form.focus == h->search && (e->key == HID_KEY_ENTER || e->key == HID_KEY_KEYPAD_ENTER)) { next_match(w); return true; }
            if (e->key == HID_KEY_PAGE_DOWN) { scroll_to(w, h->top + rows_fit(w, h->top) - 1); return true; }
            if (e->key == HID_KEY_PAGE_UP) { scroll_to(w, h->top - rows_fit(w, 0) + 1); return true; }
            if (h->form.focus != h->search && e->key == HID_KEY_HOME) { scroll_to(w, 0); return true; }
            if (h->form.focus != h->search && e->key == HID_KEY_END) { scroll_to(w, h->nrows); return true; }
            if ((e->mods & (KEYBOARD_MODIFIER_LEFTCTRL | KEYBOARD_MODIFIER_RIGHTCTRL)) && e->key == HID_KEY_F) { gw_focus(h->search); return true; }
            break;
        case GUI_EV_WHEEL:
            if (e->x >= tr.x - PAD) { scroll_to(w, h->top - e->wheel * 3); return true; }
            break;
        case GUI_EV_MOUSE_DOWN:
            if (e->x >= tr.x + tr.w && e->x < tr.x + tr.w + GW_SCROLL_W + PAD) {      // the page's scroll bar
                int off = 0, fit = rows_fit(w, h->top);
                int hit = gw_vscroll_hit(e->y - 1, w->client.h - 2, h->nrows, fit, h->top, &off);
                if (hit == 0) { h->thumb_drag = true; h->thumb_off = off; }
                else scroll_to(w, h->top + (hit == -1 ? -1 : hit == 1 ? 1 : hit == -2 ? -(fit - 1) : fit - 1));
                return true;
            }
            break;
        case GUI_EV_MOUSE_MOVE:
            if (h->thumb_drag) { scroll_to(w, gw_vscroll_drag(e->y - 1, w->client.h - 2, h->nrows, rows_fit(w, h->top), h->thumb_off)); return true; }
            break;
        case GUI_EV_MOUSE_UP:
            h->thumb_drag = false;
            break;
    }
    return gw_form_event(&h->form, e);
}

static void help_destroy(gui_win_t *w) {
    help_t *h = w->data;
    for (int i = 0; i < h->form.n; i++) { gui_free(h->form.g[i]->sel); gui_free(h->form.g[i]); }
    gui_free(h->rows);
    gui_free(h);
    help_win = NULL;
    for (int i = 0; i < ncmd; i++) gui_free(cmd_text[i]);     // (caught again next time)
    gui_free(cmd_title);
    cmd_title = NULL;
    ncmd = 0;
}

// The page for a kind of window ("Notepad"), or the first
static int page_titled(const char *title) {
    for (int i = 0; i < NPAGES; i++) if (!strcasecmp(pages[i].title, title)) return i;
    return 0;
}

static int page_for(const char *kind) {
    if (!kind) return 0;
    for (int i = 0; i < NPAGES; i++) if (!strcasecmp(pages[i].title, kind)) return i;
    if (!strncasecmp(kind, "Files", 5)) return page_titled("Files");
    if (!strcasecmp(kind, "Hardware")) return page_titled("System monitor");
    if (!strcasecmp(kind, "Browser")) return page_titled("Web browser");
    if (!strcasecmp(kind, "Pictures") || !strcasecmp(kind, "Image viewer")) return page_titled("Image viewer");
    return 0;
}

void gui_help_open(const char *kind) {
    if (help_win) {
        help_t *h = help_win->data;
        gui_window_show(help_win);
        if (kind) { gw_set_text(h->search, ""); refilter(help_win, page_for(kind)); }
        return;
    }
    gui_win_t *w = gui_window_new("Help", icon_help16, HW_W, HW_H, GUI_WIN_NORMAL);
    if (!w) return;
    help_t *h = gui_alloc(sizeof *h);
    row_t *rows = gui_alloc(ROWS_MAX * sizeof(row_t));
    if (!h || !rows) { gui_free(h); gui_free(rows); gui_window_close(w); return; }
    memset(h, 0, sizeof *h);
    h->rows = rows;
    h->page = -1;
    w->data = h;
    w->min_w = 400;
    w->min_h = 200;
    help_win = w;
    catch_commands();
    gw_form_init(&h->form, w);
    h->form.bg = GUI_C_FACE;
    h->search = gw_add(&h->form, GW_TEXT, PAD, PAD, LIST_W, SEARCH_H, "");
    h->list = gw_add(&h->form, GW_LIST, PAD, PAD + SEARCH_H + 6, LIST_W, HW_H - 2 * PAD - SEARCH_H - 6, NULL);
    if (!h->search || !h->list || !gw_list_setup(h->list, NPAGES + CMD_MAX)) { gui_window_close(w); return; }
    h->list->ncols = 1;
    h->list->cols[0] = (gw_col_t){ "Pages", 0, false };
    h->list->cell = cell;
    h->list->on_change = on_pick;
    h->search->on_change = on_search;
    w->paint = help_paint;
    w->event = help_event;
    w->destroy = help_destroy;
    refilter(w, page_for(kind));
    gw_focus(h->list);
    gui_window_repaint(w);
}
