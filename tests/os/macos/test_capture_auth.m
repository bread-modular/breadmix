/* Test the preflight with fake consent callbacks only; no TCC or audio I/O. */
#include "bm_test.h"
#include "../../../src/os/macos/privacy/capture_auth_internal.h"

static void (^late_completion)(BOOL);

static int no_prompt_check(void)
{
    BM_CHECK(false);
    return BM_ERR_ACCESS;
}

static int foreground(void) { return BM_OK; }
static int background(void) { return BM_ERR_ACCESS; }

static void no_request(void (^completion)(BOOL))
{
    (void)completion;
    BM_CHECK(false);
}

static void allow(void (^completion)(BOOL))
{
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ completion(YES); });
}

static void refuse(void (^completion)(BOOL)) { completion(NO); }
static void delay(void (^completion)(BOOL)) { late_completion = completion; }

BM_TEST(determined_does_not_request)
{
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusAuthorized, no_prompt_check, no_request, 0), BM_OK);
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusDenied, no_prompt_check, no_request, 0), BM_ERR_ACCESS);
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusRestricted, no_prompt_check, no_request, 0), BM_ERR_ACCESS);
}

BM_TEST(undetermined_background_does_not_request)
{
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusNotDetermined, background, no_request, 0), BM_ERR_ACCESS);
}

BM_TEST(foreground_consent)
{
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusNotDetermined, foreground, allow,
                                   2 * (int64_t)NSEC_PER_SEC), BM_OK);
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusNotDetermined, foreground, refuse, 0), BM_ERR_ACCESS);
}

BM_TEST(timeout_with_late_reply)
{
    BM_CHECK_EQ_I(capture_preflight(AVAuthorizationStatusNotDetermined, foreground, delay, 0), BM_ERR_TIMEOUT);
    BM_REQUIRE(late_completion != nil);
    late_completion(YES);
    late_completion = nil;
}

BM_TEST_MAIN("capture_auth", BM_CASE(determined_does_not_request),
             BM_CASE(undetermined_background_does_not_request), BM_CASE(foreground_consent),
             BM_CASE(timeout_with_late_reply))
