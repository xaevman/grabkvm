// The few AppKit calls the macOS client needs, kept out of the C code.
#include "clipboard_macos.h"

#import <AppKit/AppKit.h>

#include <string.h>

long ClipChangeCount (void) {
    @autoreleasepool {
        return (long)[[NSPasteboard generalPasteboard] changeCount];
    }
}

long ClipGetText (char *buf, size_t cap, int skipConcealed) {
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        if (skipConcealed && [[pb types] containsObject:@"org.nspasteboard.ConcealedType"]) {
            return -3;
        }

        NSString *s = [pb stringForType:NSPasteboardTypeString];
        if (!s) {
            return -1;
        }

        NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (!d) {
            return -1;
        }
        if (d.length > cap) {
            return -2;
        }

        memcpy(buf, d.bytes, d.length);
        return (long)d.length;
    }
}

void ClipSetText (const char *text, size_t len) {
    @autoreleasepool {
        NSString *s = [[NSString alloc] initWithBytes:text
                                               length:len
                                             encoding:NSUTF8StringEncoding];
        if (!s) {
            return;
        }

        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:s forType:NSPasteboardTypeString];
    }
}

double DoubleClickInterval (void) {
    return [NSEvent doubleClickInterval];
}
