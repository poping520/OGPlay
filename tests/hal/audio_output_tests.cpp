#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <stdexcept>
#include <vector>

#include "ogplay/hal/audio.h"


TEST_CASE("SDL dummy audio output queues complete PCM frames") {
    auto output = ogplay::hal::CreateSdlAudioOutput(
        {48000U, 2U, ogplay::hal::AudioSampleFormat::signed_16_le},
        ogplay::hal::AudioBackend::dummy);
    CHECK(output->Config() == ogplay::hal::AudioStreamConfig{
                                  48000U, 2U,
                                  ogplay::hal::AudioSampleFormat::signed_16_le});
    CHECK_FALSE(output->IsStarted());
    const std::array<std::byte, 16> samples{};
    output->Submit(samples);
    CHECK(output->QueuedFrames() == 4U);
    CHECK_THROWS_AS(output->Submit(std::span{samples}.first(15U)),
                    std::invalid_argument);
    const std::vector<std::byte> backlog(48000U * 4U);
    output->Submit(backlog);
    output->Start();
    CHECK(output->IsStarted());
    output->Start();
    output->Stop();
    CHECK_FALSE(output->IsStarted());
    const auto queued = output->QueuedFrames();
    REQUIRE(queued > 0U);
    output->Stop();
    output->Submit(samples);
    CHECK(output->QueuedFrames() == queued + 4U);
    output->Start();
    CHECK(output->IsStarted());
    output->Submit(samples);
    output->Stop();
    CHECK(output->QueuedFrames() > 0U);
}

TEST_CASE("SDL audio output rejects invalid stream configs") {
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::hal::CreateSdlAudioOutput(
            {0U, 2U, ogplay::hal::AudioSampleFormat::signed_16_le},
            ogplay::hal::AudioBackend::dummy)),
        std::invalid_argument);
    CHECK_THROWS_AS(
        static_cast<void>(ogplay::hal::CreateSdlAudioOutput(
            {48000U, 0U, ogplay::hal::AudioSampleFormat::signed_16_le},
            ogplay::hal::AudioBackend::dummy)),
        std::invalid_argument);
}

