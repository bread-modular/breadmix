/* Run as breadmixd inside a fixture bundle with the real embedded daemon
 * plist. This reproduces NSBundle's identity shadowing without using TCC. */
#include "capture_auth_internal.h"

#include <stdio.h>

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 3) return 2;
        NSString *helper = [NSString stringWithUTF8String:argv[1]];
        NSString *parent = [NSString stringWithUTF8String:argv[2]];
        if (![@"org.breadmix.breadmixd" isEqual:NSBundle.mainBundle.bundleIdentifier]) {
            fputs("capture probe: missing the helper's embedded bundle identity\n", stderr);
            return 1;
        }
        if (!capture_prompt_allowed(true, false, false, helper, parent)) {
            fputs("capture probe: the helper rejected its containing app\n", stderr);
            return 1;
        }
        puts("macOS capture probe: embedded helper identity does not hide the parent app");
        return 0;
    }
}
