#include <gtest/gtest.h>

#include "capture/shared_capture.h"
#include "capture/wgc_capture.h"
#include "service/secure_desktop.h"

using namespace dm;

TEST(CaptureHelpers, MethodRoundtrip) {
    for (auto m : {CaptureMethod::Auto, CaptureMethod::Wgc, CaptureMethod::Dda}) {
        EXPECT_EQ(capture_method_from_name(capture_method_name(m)), m);
    }
    EXPECT_EQ(capture_method_from_name("unknown"), CaptureMethod::Auto);
    EXPECT_EQ(capture_method_from_name(""), CaptureMethod::Auto);
}

TEST(CaptureHelpers, ProbesDoNotCrash) {
    // Headless CI runners may report true or false depending on OS/session, but probing must be safe.
    (void)WgcCapture::is_supported();
    (void)is_game_bar_visible();
    (void)is_secure_desktop_active();
}
