#ifndef LANG_H
#define LANG_H

#include <stdbool.h>
#include <stddef.h>

// The interface strings. Sonix Plorp is English only: one flat UTF-8 INI on
// the read-only rootfs, /usr/resource/sonix/language/English.ini, one entry
// per line, split at the FIRST '=' so a value may contain one:
//
//     [testi]
//     Alimentazione = Power
//     %d brani = %d tracks
//
// The key is the text as written in the source (some are Italian, most are
// English or tags), so a missing line shows the key itself rather than nothing.

#include "src/system/core/respath.h"

#define LANG_DIR SONIX_RESOURCE_DIR "/language"

#define LANG_FILE "English.ini"

// Reads LANG_FILE out of `dir` (LANG_DIR when empty). A missing file is not an
// error: tr() then hands keys back unchanged.
void lang_init(const char *dir);

// The translation of `text`, or `text` itself when there is none. The returned
// pointer stays valid for the life of the program.
const char *tr(const char *text);

#endif /* LANG_H */
