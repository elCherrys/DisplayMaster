#include <gtest/gtest.h>

#include <cmath>
#include <vector>

#include "audio/audio_hub.h"

using namespace dm;

TEST(AudioHelpers, ModeRoundtrip) {
    for (auto m : {AudioMode::Virtual, AudioMode::Default, AudioMode::Off}) {
        EXPECT_EQ(audio_mode_from_name(audio_mode_name(m)), m);
    }
    EXPECT_EQ(audio_mode_from_name("auto"), AudioMode::Virtual);
    EXPECT_EQ(audio_mode_from_name("unknown"), AudioMode::Virtual);
}

TEST(AudioHelpers, RecognizesWhqlVirtualSpeakers) {
    EXPECT_TRUE(audio_detail::is_virtual_audio_device("CABLE Input (VB-Audio Virtual Cable)", "CABLE Input", ""));
    EXPECT_TRUE(audio_detail::is_virtual_audio_device("Speakers (Steam Streaming Speakers)", "", ""));
    EXPECT_TRUE(audio_detail::is_virtual_audio_device("Speakers (Virtual Audio Driver by MTT)", "", ""));
    EXPECT_FALSE(audio_detail::is_virtual_audio_device("Speakers (Realtek(R) Audio)", "Realtek High Definition Audio", ""));
}

TEST(AudioHelpers, FloatToS16ClampsAndScales) {
    const float in[] = {-1.5f, -1.0f, 0.0f, 0.5f, 1.0f, 1.5f};
    int16_t out[6]{};
    audio_detail::float_to_s16(in, out, 6);
    EXPECT_EQ(out[0], -32767);
    EXPECT_EQ(out[1], -32767);
    EXPECT_EQ(out[2], 0);
    EXPECT_NEAR(out[3], 16384, 2);
    EXPECT_EQ(out[4], 32767);
    EXPECT_EQ(out[5], 32767);
}

TEST(AudioHelpers, ConvertMono44100FloatTo48kStereo) {
    // 441 frames (10 ms at 44.1 kHz) -> 480 stereo frames (960 samples).
    std::vector<float> mono(441, 0.25f);
    std::vector<int16_t> out;
    audio_detail::convert_to_48k_stereo_s16(reinterpret_cast<const uint8_t*>(mono.data()), mono.size(), 44100, 1,
                                            true, out);
    EXPECT_EQ(out.size(), 480u * 2);
    EXPECT_NEAR(out[100], 8192, 4);
    EXPECT_EQ(out[100], out[101]);
}

TEST(AudioHelpers, SilenceDetection) {
    std::vector<int16_t> quiet(16, 0);
    quiet[3] = 1;
    quiet[4] = -2;
    EXPECT_TRUE(audio_detail::is_silent_s16(quiet.data(), quiet.size()));
    quiet[5] = 200;
    EXPECT_FALSE(audio_detail::is_silent_s16(quiet.data(), quiet.size()));
}
