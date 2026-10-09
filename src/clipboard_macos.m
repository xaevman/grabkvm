// The few AppKit calls the client needs, kept out of the C code.
#import <AppKit/AppKit.h>

#include <stdlib.h>
#include <string.h>

long clip_change_count(void)
{
    @autoreleasepool {
        return (long)[[NSPasteboard generalPasteboard] changeCount];
    }
}

// Returns malloc'd UTF-8 text, or NULL if the clipboard holds no text.
char *clip_get_text(size_t *len)
{
    @autoreleasepool {
        NSString *s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (!s) return NULL;
        NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (!d) return NULL;
        char *out = malloc(d.length + 1);
        if (!out) return NULL;
        memcpy(out, d.bytes, d.length);
        out[d.length] = 0;
        *len = d.length;
        return out;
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
