// The few AppKit calls the client needs, kept out of the C code.
#import <AppKit/AppKit.h>

#include <string.h>

long clip_change_count(void)
{
    @autoreleasepool {
        return (long)[[NSPasteboard generalPasteboard] changeCount];
    }
}

// Copies the clipboard's text as UTF-8 into buf. Returns its length,
// -1 if the clipboard holds no text, -2 if it doesn't fit, or -3 if
// skip_concealed is set and a password manager marked the entry as secret
// (http://nspasteboard.org: org.nspasteboard.ConcealedType).
long clip_get_text(char *buf, size_t cap, int skip_concealed)
{
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        if (skip_concealed && [[pb types] containsObject:@"org.nspasteboard.ConcealedType"]) return -3;
        NSString *s = [pb stringForType:NSPasteboardTypeString];
        if (!s) return -1;
        NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (!d) return -1;
        if (d.length > cap) return -2;
        memcpy(buf, d.bytes, d.length);
        return (long)d.length;
    }
}

void clip_set_text(const char *text, size_t len)
{
    @autoreleasepool {
        NSString *s = [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding];
        if (!s) return;
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        [pb setString:s forType:NSPasteboardTypeString];
    }
}

double double_click_interval(void)
{
    return [NSEvent doubleClickInterval];
}
