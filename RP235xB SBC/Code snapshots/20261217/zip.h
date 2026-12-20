#ifndef ZIP_H
#define ZIP_H
// 'zip' and 'unzip' (zip.c): ZIP files, deflate-compressed or stored
#include <stdbool.h>

bool zip_handle(const char *line, void (*idle)(void));

#endif // ZIP_H
