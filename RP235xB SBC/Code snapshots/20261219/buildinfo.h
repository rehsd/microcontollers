#ifndef BUILDINFO_H
#define BUILDINFO_H

// When this firmware was built (local time of the PC that built it). The
// values are in buildstamp.c, which buildstamp.cmake writes again on every
// build, so they are right even when only one unrelated file was recompiled.
// Use these instead of __DATE__ and __TIME__.
extern const char build_date[];     // "Dec 13 2026"
extern const char build_time[];     // "20:39:13"
extern const char build_ident[];    // "SHREDOS-IDENT:v0.22 built Dec 13 2026 20:39:13" (fwupdate.c finds it in an image)

#endif // BUILDINFO_H
