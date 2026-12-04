#include "capture_auth.h"
#include "capture_auth_internal.h"

#import <AVFoundation/AVMediaFormat.h>
#import <Foundation/Foundation.h>
#include <Security/AuthSession.h>
#include <unistd.h>

static int check_prompt(void)
{
    const pid_t group = getpgrp();
    SessionAttributeBits attributes;
    /* Require a local graphical login and a foreground terminal. SSH, root,
     * and background/launchd jobs must not wait on an invisible dialog. */
    if (geteuid() == 0 || (tcgetpgrp(STDIN_FILENO) != group &&
                           tcgetpgrp(STDOUT_FILENO) != group &&
                           tcgetpgrp(STDERR_FILENO) != group) ||
        SessionGetInfo(callerSecuritySession, NULL, &attributes) != errSessionSuccess ||
        (attributes & (sessionHasGraphicAccess | sessionIsRemote)) != sessionHasGraphicAccess) {
        bm_log(BM_LOG_ERROR, "Core Audio microphone consent has not been granted. Run BreadMix "
               "with an input route in a foreground terminal on the Mac desktop, respond to the "
               "macOS prompt, then retry.");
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
