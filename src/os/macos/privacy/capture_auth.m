#include "capture_auth.h"
#include "capture_auth_internal.h"

#import <AVFoundation/AVMediaFormat.h>
#import <Foundation/Foundation.h>
#include <Security/AuthSession.h>
#include <libproc.h>
#include <string.h>
#include <unistd.h>

static NSString *process_path(pid_t pid)
{
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(pid, path, sizeof path) <= 0) return nil;
    return [[NSFileManager defaultManager] stringWithFileSystemRepresentation:path length:strlen(path)];
}

static int check_prompt(void)
{
    const pid_t group = getpgrp();
    const bool tty = tcgetpgrp(STDIN_FILENO) == group || tcgetpgrp(STDOUT_FILENO) == group ||
                     tcgetpgrp(STDERR_FILENO) == group;
    SessionAttributeBits attributes;
    const bool local = SessionGetInfo(callerSecuritySession, NULL, &attributes) == errSessionSuccess &&
                       (attributes & (sessionHasGraphicAccess | sessionIsRemote)) == sessionHasGraphicAccess;
    /* A foreground terminal or the direct child of the menu app can prompt.
     * SSH, root, and standalone background jobs must not wait on a dialog. */
    if (!capture_prompt_allowed(local, geteuid() == 0, tty, tty ? nil : process_path(getpid()),
                                tty ? nil : process_path(getppid()))) {
        bm_log(BM_LOG_ERROR, "Core Audio microphone consent has not been granted. Start BreadMix "
               "from its menu bar app or run it in a foreground terminal on the Mac desktop, "
               "then retry the input route and respond to the macOS prompt.");
        return BM_ERR_ACCESS;
    }

    id usage = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"];
    if (![usage isKindOfClass:NSString.class] || ![(NSString *)usage length]) {
        bm_log(BM_LOG_ERROR, "Core Audio cannot request microphone consent: this executable is "
               "missing NSMicrophoneUsageDescription. Rebuild with the macOS capture Info.plist.");
        return BM_ERR_ACCESS;
    }
    return BM_OK;
}

static void request_microphone(void (^completion)(BOOL)) API_AVAILABLE(macos(10.14));

static void request_microphone(void (^completion)(BOOL))
{
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:completion];
}

int bm_macos_capture_authorize(void)
{
    if (@available(macOS 10.14, *)) {
        @autoreleasepool {
            return capture_preflight([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio],
                                     check_prompt, request_microphone, 30 * (int64_t)NSEC_PER_SEC);
        }
    }
    return BM_OK; /* Microphone consent was introduced in macOS 10.14. */
}
