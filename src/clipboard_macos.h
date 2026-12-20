// The few AppKit calls the macOS client needs, implemented in Objective-C in
// clipboard_macos.m and kept out of the C code.
#pragma once

#include <stddef.h>

long ClipChangeCount (void);
// Copies the clipboard's text as UTF-8 into buf. Returns its length,
// -1 if the clipboard holds no text, -2 if it doesn't fit, or -3 if
// skipConcealed is set and a password manager marked the entry as secret
// (http://nspasteboard.org: org.nspasteboard.ConcealedType).
long ClipGetText (char *buf, size_t cap, int skipConcealed);
void ClipSetText (const char *text, size_t len);
double DoubleClickInterval (void);
