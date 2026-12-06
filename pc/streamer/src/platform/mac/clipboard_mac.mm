#include "input/clipboard.h"

#import <AppKit/AppKit.h>

namespace rcs::clipboard {

uint64_t SequenceNumber() {
    @autoreleasepool {
        return uint64_t([[NSPasteboard generalPasteboard] changeCount]);
    }
}

bool ReadText(std::string& out) {
    out.clear();
    @autoreleasepool {
        NSString* str = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (!str || !str.length) return false;
        const char* utf8 = str.UTF8String;
        if (!utf8 || !utf8[0]) return false;
        std::string text(utf8);
        if (text.size() > kMaxBytes) return false;
        out = std::move(text);
        return true;
    }
}

bool WriteText(const std::string& utf8) {
    if (utf8.empty() || utf8.size() > kMaxBytes) return false;
    @autoreleasepool {
        NSString* ns = [[NSString alloc] initWithBytes:utf8.data() length:utf8.size() encoding:NSUTF8StringEncoding];
        if (!ns || !ns.length) return false;
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        return [pb setString:ns forType:NSPasteboardTypeString] == YES;
    }
}

}  // namespace rcs::clipboard
