# Writes buildstamp.c with the date and time of this build. CMakeLists.txt runs
# it on every build, so 'status' and 'version' always show when the firmware
# was really built (__DATE__ / __TIME__ only change when their own source file
# happens to be recompiled).
#   cmake -DOUT=<file> -P buildstamp.cmake
string(TIMESTAMP BUILD_DATE "%b %d %Y")
string(TIMESTAMP BUILD_TIME "%H:%M:%S")
file(WRITE ${OUT}
"// Generated on every build by buildstamp.cmake: do not edit\n\
#include \"buildinfo.h\"\n\
#include \"console.h\"\n\
#define SHRED_IDENT_VERSION CURRENT_BUILD_VERSION\n\
const char build_date[] = \"${BUILD_DATE}\";\n\
const char build_time[] = \"${BUILD_TIME}\";\n\
// what the firmware update reads in an image to know it's shred OS, and which\n\
const char build_ident[] = \"SHREDOS-IDENT:\" SHRED_IDENT_VERSION \" built ${BUILD_DATE} ${BUILD_TIME}\";\n")
