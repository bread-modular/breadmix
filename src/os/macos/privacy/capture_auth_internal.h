#ifndef BM_MACOS_CAPTURE_AUTH_INTERNAL_H
#define BM_MACOS_CAPTURE_AUTH_INTERNAL_H

#include "breadmix/bm_util.h"

#import <AVFoundation/AVCaptureDevice.h>
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>

/* Use the executable paths of the live processes, not a launch argument or
 * an inherited environment variable. The .app may have been moved/renamed. */
static inline bool capture_desktop_parent(NSString *helper, NSString *parent)
{
    NSString *directory = parent.stringByDeletingLastPathComponent;
    NSString *contents = directory.stringByDeletingLastPathComponent;
    if (![parent.lastPathComponent isEqualToString:@"BreadMix"] ||
        ![directory.lastPathComponent isEqualToString:@"MacOS"] ||
        ![contents.lastPathComponent isEqualToString:@"Contents"] ||
        ![helper isEqualToString:[directory stringByAppendingPathComponent:@"breadmixd"]])
        return false;
    /* NSBundle can return the helper's embedded Info.plist for the outer
     * bundle path. Read the parent app's own metadata from disk instead. */
    if (@available(macOS 10.13, *)) {
        NSURL *url = [NSURL fileURLWithPath:[contents stringByAppendingPathComponent:@"Info.plist"]];
        NSDictionary *info = [NSDictionary dictionaryWithContentsOfURL:url error:NULL];
        return [@"org.breadmix.desktop" isEqual:info[@"CFBundleIdentifier"]] &&
               [@"BreadMix" isEqual:info[@"CFBundleExecutable"]];
    }
    return false; /* The desktop app itself requires macOS 13. */
}

static inline bool capture_prompt_allowed(bool local_graphical, bool root, bool foreground_tty,
                                          NSString *helper, NSString *parent)
{
    return local_graphical && !root && (foreground_tty || capture_desktop_parent(helper, parent));
}

/* Private policy and wait, shared with the prompt-free test. */
static inline int capture_preflight(AVAuthorizationStatus status, int (*check_prompt)(void),
                                    void (*request)(void (^)(BOOL)), int64_t wait_ns)
    API_AVAILABLE(macos(10.14));

static inline int capture_preflight(AVAuthorizationStatus status, int (*check_prompt)(void),
                                    void (*request)(void (^)(BOOL)), int64_t wait_ns)
{
    switch (status) {
    case AVAuthorizationStatusAuthorized:
        return BM_OK;
    case AVAuthorizationStatusRestricted:
        bm_log(BM_LOG_ERROR, "Core Audio microphone access is restricted by macOS. Check Screen Time "
               "restrictions or contact your administrator.");
        return BM_ERR_ACCESS;
    case AVAuthorizationStatusNotDetermined: {
        int rc = check_prompt();
        if (rc != BM_OK) return rc;

        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block BOOL granted = NO;
        /* ARC keeps the semaphore and byref result alive even after a timeout. */
        request(^(BOOL allow) {
            granted = allow;
            dispatch_semaphore_signal(done);
        });
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, wait_ns))) {
            bm_log(BM_LOG_ERROR, "Core Audio timed out waiting for microphone consent. "
                   "Respond to the macOS prompt, then retry the input route.");
            return BM_ERR_TIMEOUT;
        }
        if (granted) return BM_OK;
        break;
    }
    case AVAuthorizationStatusDenied:
        break;
    default:
        bm_log(BM_LOG_ERROR, "Core Audio could not determine microphone access. "
               "Check System Settings > Privacy & Security > Microphone, then retry.");
        return BM_ERR_ACCESS;
    }
    bm_log(BM_LOG_ERROR, "Core Audio microphone access was not granted. In System Settings > "
           "Privacy & Security > Microphone, allow BreadMix or the terminal app that launched it, "
           "then retry the input route.");
    return BM_ERR_ACCESS;
}

#endif
