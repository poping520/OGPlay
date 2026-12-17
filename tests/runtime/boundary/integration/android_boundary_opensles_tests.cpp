#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include "ogplay/hal/clock.h"
#include <future>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <condition_variable>
#include "ogplay/audio/encoded_music.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/video/ffmpeg_video_player.h"
#include "ogplay/runtime/vfs/vfs.h"
#include <unordered_map>
#include <utility>
#include <vector>

#include "ogplay/cpu/interpreter.h"
#include "ogplay/cpu/dynarmic.h"
#include "ogplay/base/logger.h"
#include "ogplay/gles/egl_lifecycle.h"
#include "ogplay/gles/gles_dispatch.h"
#include "ogplay/gles/gles_transfer_state.h"
#include "ogplay/memory/bus.h"
#include "ogplay/loader/link_namespace.h"
#include "ogplay/runtime/boundary/android_boundary_hle.h"
#include "runtime/boundary/core/a32_call_frame.h"
#include "runtime/boundary/modules/gles1/gles1_dispatch.h"
#include "runtime/boundary/modules/gles1/gles1_draw.h"
#include "runtime/boundary/modules/gles1/gles1_query.h"
#include "runtime/boundary/modules/gles1/gles1_support.h"
#include "runtime/boundary/core/boundary_symbols.h"
#include "runtime/boundary/services/graphics_dispatch.h"
#include "runtime/boundary/modules/opensles/opensles_abi.h"

#include "android_boundary_fixture.h"

using namespace ogplay::test::android_boundary;

TEST_CASE("OpenSL ES AOSP IID globals map exact read-only guest ABI") {
    BoundaryFixture fixture;
    const auto variable = fixture.boundary.Symbols().Lookup("libOpenSLES.so", "SL_IID_OBJECT");
    REQUIRE(variable.has_value());
    const auto object = std::find_if(ogplay::runtime::OpenSlesIids().begin(), ogplay::runtime::OpenSlesIids().end(),
                                     [](const auto& iid) { return iid.name == "SL_IID_OBJECT"; });
    REQUIRE(object != ogplay::runtime::OpenSlesIids().end());
    CHECK(*variable == object->variable_address);
    CHECK(fixture.bus.Read32(*variable, 1U) == object->value_address.Value());
    std::array<std::byte, 16> bytes{};
    fixture.memory.Read(object->value_address, bytes, 1U);
    CHECK(bytes == std::array{std::byte{0x60}, std::byte{0x63}, std::byte{0x21}, std::byte{0x79}, std::byte{0xd7},
                              std::byte{0xdd}, std::byte{0xdb}, std::byte{0x11}, std::byte{0x16}, std::byte{0xac},
                              std::byte{0x00}, std::byte{0x02}, std::byte{0xa5}, std::byte{0xd5}, std::byte{0xc5},
                              std::byte{0x1b}});
    CHECK_THROWS(fixture.bus.Write32(*variable, 0U, 1U));
}

TEST_CASE("OpenSL ES guest vtables create and play a PCM buffer queue") {
    std::vector<ogplay::runtime::OpenSlesGuestCallback> callbacks;
    BoundaryFixture fixture(1U, &callbacks);
    const auto call = [&](const std::uint32_t address, const std::initializer_list<std::uint32_t> arguments) {
        const std::vector words(arguments);
        return BoundaryCallAddress(fixture, address, words);
    };
    const auto iid = [](const std::string_view name) {
        const auto found = std::find_if(ogplay::runtime::OpenSlesIids().begin(), ogplay::runtime::OpenSlesIids().end(),
                                        [&](const auto& candidate) { return candidate.name == name; });
        REQUIRE(found != ogplay::runtime::OpenSlesIids().end());
        return found->value_address.Value();
    };
    const auto create = fixture.boundary.Symbols().Lookup("libOpenSLES.so", "slCreateEngine");
    REQUIRE(create.has_value());
    CHECK(call(create->Value(), {fixture.output.Value(), 0U, 0U, 0U, 0U, 0U}) == 0U);
    const auto engine_object = fixture.bus.Read32(fixture.output, 1U);
    const auto object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine_object}, 1U);
    const auto realize = fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable}, 1U);
    CHECK(call(realize, {engine_object, 0U}) == 0U);
    const auto get_interface = fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable + 12U}, 1U);
    CHECK(call(get_interface, {engine_object, iid("SL_IID_ENGINE"), fixture.output.Add(4U).Value()}) == 0U);
    const auto engine = fixture.bus.Read32(fixture.output.Add(4U), 1U);
    const auto engine_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine}, 1U);
    const auto create_output_mix = fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 7U * 4U}, 1U);
    CHECK(call(create_output_mix, {engine, fixture.output.Add(8U).Value(), 0U, 0U, 0U}) == 0U);
    const auto mix_object = fixture.bus.Read32(fixture.output.Add(8U), 1U);
    const auto mix_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object_vtable}, 1U), {mix_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object_vtable + 12U}, 1U),
               {mix_object, iid("SL_IID_OUTPUTMIX"), fixture.output.Add(28U).Value()}) == 0U);
    const auto mix_interface = fixture.bus.Read32(fixture.output.Add(28U), 1U);
    const auto output_mix_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{mix_interface}, 1U);
    const auto device_count = fixture.output.Add(32U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{output_mix_vtable}, 1U),
               {mix_interface, device_count.Value(), 0U}) == 0U);
    CHECK(fixture.bus.Read32(device_count, 1U) == 1U);

    const auto source = fixture.output.Add(0x100U);
    const auto source_locator = fixture.output.Add(0x120U);
    const auto source_format = fixture.output.Add(0x140U);
    const auto sink = fixture.output.Add(0x180U);
    const auto sink_locator = fixture.output.Add(0x1a0U);
    fixture.bus.Write32(source, source_locator.Value(), 1U);
    fixture.bus.Write32(source.Add(4U), source_format.Value(), 1U);
    fixture.bus.Write32(source_locator, 0x800007bdU, 1U);
    fixture.bus.Write32(source_locator.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format, 2U, 1U);
    fixture.bus.Write32(source_format.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format.Add(8U), 48000000U, 1U);
    fixture.bus.Write32(source_format.Add(12U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(16U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(20U), 4U, 1U);
    fixture.bus.Write32(source_format.Add(24U), 2U, 1U);
    fixture.bus.Write32(sink, sink_locator.Value(), 1U);
    fixture.bus.Write32(sink.Add(4U), 0U, 1U);
    fixture.bus.Write32(sink_locator, 4U, 1U);
    fixture.bus.Write32(sink_locator.Add(4U), mix_object, 1U);
    const auto interface_ids = fixture.output.Add(0x1c0U);
    const auto interface_required = fixture.output.Add(0x1d0U);
    fixture.bus.Write32(interface_ids, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), 1U);
    fixture.bus.Write32(interface_ids.Add(4U), iid("SL_IID_VOLUME"), 1U);
    fixture.bus.Write32(interface_ids.Add(8U), iid("SL_IID_ANDROIDCONFIGURATION"), 1U);
    fixture.bus.Write32(interface_required, 1U, 1U);
    fixture.bus.Write32(interface_required.Add(4U), 1U, 1U);
    fixture.bus.Write32(interface_required.Add(8U), 1U, 1U);
    const auto create_player = fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 2U * 4U}, 1U);
    CHECK(call(create_player, {engine, fixture.output.Add(12U).Value(), source.Value(), sink.Value(), 3U,
                               interface_ids.Value(), interface_required.Value()}) == 0U);
    const auto player_object = fixture.bus.Read32(fixture.output.Add(12U), 1U);
    const auto player_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{player_object}, 1U);
    const auto configuration_out = fixture.output.Add(40U);
    CHECK(call(get_interface, {player_object, iid("SL_IID_ANDROIDCONFIGURATION"), configuration_out.Value()}) == 0U);
    const auto configuration = fixture.bus.Read32(configuration_out, 1U);
    REQUIRE(configuration != 0U);
    const auto configuration_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{configuration}, 1U);
    const auto set_config = fixture.bus.Read32(ogplay::memory::GuestAddress{configuration_vtable}, 1U);
    const auto get_config = fixture.bus.Read32(ogplay::memory::GuestAddress{configuration_vtable + 4U}, 1U);
    CHECK_THROWS(fixture.bus.Write32(ogplay::memory::GuestAddress{configuration_vtable}, 0U, 1U));
    const auto key = fixture.output.Add(0x300U);
    const auto value = fixture.output.Add(0x340U);
    const auto size = fixture.output.Add(0x344U);
    WriteGuestString(fixture, key, "androidPlaybackStreamType");
    fixture.bus.Write32(size, 0U, 1U);
    CHECK(call(get_config, {configuration, key.Value(), size.Value(), 0U}) == 0U);
    CHECK(fixture.bus.Read32(size, 1U) == 4U);
    CHECK(call(get_config, {configuration, key.Value(), size.Value(), value.Value()}) == 0U);
    CHECK(fixture.bus.Read32(value, 1U) == 3U);
    CHECK(call(set_config, {configuration, 0U, value.Value(), 4U}) == 2U);
    CHECK(call(set_config, {configuration, key.Value(), 0U, 4U}) == 2U);
    CHECK(call(set_config, {configuration, key.Value(), value.Value(), 0U}) == 2U);
    CHECK(call(set_config, {configuration, key.Value(), value.Value(), 3U}) == 7U);
    CHECK(call(get_config, {configuration, key.Value(), 0U, value.Value()}) == 2U);
    fixture.bus.Write32(size, 3U, 1U);
    fixture.bus.Write32(value, 99U, 1U);
    CHECK(call(get_config, {configuration, key.Value(), size.Value(), value.Value()}) == 7U);
    CHECK(fixture.bus.Read32(size, 1U) == 4U);
    CHECK(fixture.bus.Read32(value, 1U) == 99U);
    CHECK(call(set_config, {configuration, key.Value(), value.Value(), 4U}) == 2U);
    WriteGuestString(fixture, key, "unknown");
    CHECK(call(set_config, {configuration, key.Value(), value.Value(), 4U}) == 2U);
    CHECK(call(get_config, {configuration, key.Value(), size.Value(), value.Value()}) == 2U);
    WriteGuestString(fixture, key, "androidPlaybackStreamType");
    // Every API19 stream is accepted before Realize; the final stream is
    // NOTIFICATION. Muting MUSIC must not silence this player's PCM below.
    for (std::uint32_t stream = 0U; stream <= 5U; ++stream) {
        fixture.bus.Write32(value, stream, 1U);
        CHECK(call(set_config, {configuration, key.Value(), value.Value(), 4U}) == 0U);
        CHECK(call(get_config, {configuration, key.Value(), size.Value(), value.Value()}) == 0U);
        CHECK(fixture.bus.Read32(value, 1U) == stream);
    }
    fixture.boundary.PcmPlayback().SetStreamGain(3, 0.0F);
    // Other interfaces still require Realize, and failures clear the output.
    CHECK(call(get_interface, {player_object, iid("SL_IID_PLAY"), configuration_out.Value()}) == 1U);
    CHECK(fixture.bus.Read32(configuration_out, 1U) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 4U * 4U}, 1U),
               {player_object, 0x60000001U, 0x1234U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable}, 1U), {player_object, 1U}) == 0U);
    fixture.bus.Write32(value, 3U, 1U);
    CHECK(call(set_config, {configuration, key.Value(), value.Value(), 4U}) == 1U);
    CHECK(call(get_config, {configuration, key.Value(), size.Value(), value.Value()}) == 0U);
    CHECK(fixture.bus.Read32(value, 1U) == 5U);
    REQUIRE(callbacks.size() == 1U);
    CHECK(callbacks[0].function == 0x60000001U);
    CHECK(callbacks[0].argument_count == 6U);
    CHECK(callbacks[0].arguments[0] == player_object);
    CHECK(callbacks[0].arguments[1] == 0x1234U);
    CHECK(callbacks[0].arguments[2] == 2U);
    const auto query_itf = [&](const std::string_view name, const ogplay::memory::GuestAddress destination) {
        CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
                   {player_object, iid(name), destination.Value()}) == 0U);
        return fixture.bus.Read32(destination, 1U);
    };
    const auto play = query_itf("SL_IID_PLAY", fixture.output.Add(16U));
    const auto queue = query_itf("SL_IID_ANDROIDSIMPLEBUFFERQUEUE", fixture.output.Add(20U));
    // OpenAL Soft requests ANDROIDSIMPLEBUFFERQUEUE, then asks for BUFFERQUEUE.
    CHECK(query_itf("SL_IID_BUFFERQUEUE", fixture.output.Add(36U)) == queue);
    const auto volume = query_itf("SL_IID_VOLUME", fixture.output.Add(24U));
    const auto queue_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{queue}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 3U * 4U}, 1U),
               {queue, 0x60000003U, 0x5678U}) == 0U);
    const auto pcm = fixture.output.Add(0x200U);
    const std::array pcm_bytes{std::byte{0xe8}, std::byte{0x03}, std::byte{0xd0}, std::byte{0x07}};
    fixture.memory.Write(pcm, pcm_bytes, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U),
               {queue, pcm.Value(), static_cast<std::uint32_t>(pcm_bytes.size())}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U), {queue, 0x12345000U, 4U}) == 7U);
    const auto play_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{play}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 4U * 4U}, 1U),
               {play, 0x60000005U, 0x9abcU}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 5U * 4U}, 1U), {play, 1U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U), {play, 3U}) == 0U);
    const auto volume_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{volume}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{volume_vtable + 5U * 4U}, 1U), {volume, 1U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{volume_vtable + 7U * 4U}, 1U), {volume, 1000U}) == 0U);
    std::array<std::int16_t, 4> mixed{};
    // Entering PLAYING hands off the block before any mix or playback.
    REQUIRE(callbacks.size() == 2U);  // object + queue; no premature HEADATEND
    CHECK(fixture.boundary.MixOpenSlesPcm16({}, 48000U).empty());
    const auto snapshots = fixture.boundary.PcmPlayback().TrySnapshotBufferQueues();
    REQUIRE(snapshots.has_value());
    REQUIRE(snapshots->size() == 1U);
    CHECK(snapshots->front().second.consumed_source_frames == 0U);
    CHECK(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U).empty());
    CHECK(mixed == std::array<std::int16_t, 4>{0, 1000, 0, 2000});
    CHECK(callbacks.size() == 2U);  // exact end has no output hole
    mixed.fill(0);
    CHECK(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U).empty());
    CHECK(mixed == std::array<std::int16_t, 4>{});
    REQUIRE(callbacks.size() == 3U);
    CHECK(callbacks[1].function == 0x60000003U);
    CHECK(callbacks[1].argument_count == 2U);
    CHECK(callbacks[1].arguments[0] == queue);
    CHECK(callbacks[1].arguments[1] == 0x5678U);
    CHECK(callbacks[2].function == 0x60000005U);
    CHECK(callbacks[2].argument_count == 3U);
    CHECK(callbacks[2].arguments[0] == play);
    CHECK(callbacks[2].arguments[1] == 0x9abcU);
    CHECK(callbacks[2].arguments[2] == 1U);
    CHECK(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U).empty());
    CHECK(callbacks.size() == 3U);  // same starvation episode
    const auto queue_state = fixture.output.Add(0x220U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 2U * 4U}, 1U),
               {queue, queue_state.Value()}) == 0U);
    CHECK(fixture.bus.Read32(queue_state, 1U) == 0U);
    CHECK(fixture.bus.Read32(queue_state.Add(4U), 1U) == 1U);

    fixture.boundary.PcmPlayback().SetStreamGain(5, 0.0F);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U),
               {queue, pcm.Value(), static_cast<std::uint32_t>(pcm_bytes.size())}) == 0U);
    mixed.fill(123);
    CHECK(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U).empty());
    CHECK(mixed == std::array<std::int16_t, 4>{123, 123, 123, 123});
    CHECK(callbacks.size() == 4U);  // refill only produces a queue callback
    CHECK(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U).empty());
    CHECK(callbacks.size() == 5U);  // next real hole starts another episode
    fixture.boundary.PcmPlayback().SetStreamGain(5, 1.0F);

    // AndroidConfiguration is explicit: an unrequested interface is absent.
    CHECK(call(create_player, {engine, fixture.output.Add(44U).Value(), source.Value(), sink.Value(), 0U, 0U, 0U}) ==
          0U);
    const auto unconfigured_player = fixture.bus.Read32(fixture.output.Add(44U), 1U);
    CHECK(call(get_interface, {unconfigured_player, iid("SL_IID_ANDROIDCONFIGURATION"), configuration_out.Value()}) ==
          12U);
    CHECK(fixture.bus.Read32(configuration_out, 1U) == 0U);

    const auto enqueue = fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U), {play, 2U}) == 0U);
    CHECK(call(enqueue, {queue, 0U, 4U}) == 2U);
    CHECK(call(enqueue, {queue, pcm.Value(), 0U}) == 2U);
    CHECK(call(enqueue, {queue, pcm.Value(), 1U}) == 0U);
    CHECK(call(enqueue, {queue, pcm.Value(), 1U}) == 7U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 2U * 4U}, 1U),
               {queue, queue_state.Value()}) == 0U);
    CHECK(fixture.bus.Read32(queue_state, 1U) == 1U);
    const auto callback_count = callbacks.size();
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U), {play, 3U}) == 0U);
    CHECK(fixture.boundary.MixOpenSlesPcm16({}, 48000U).empty());
    REQUIRE(callbacks.size() == callback_count + 1U);
    CHECK(callbacks.back().function == 0x60000003U);
    CHECK(callbacks.back().arguments[0] == queue);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 2U * 4U}, 1U),
               {queue, queue_state.Value()}) == 0U);
    CHECK(fixture.bus.Read32(queue_state, 1U) == 0U);
    CHECK(fixture.bus.Read32(queue_state.Add(4U), 1U) == 3U);
    std::string slow_fault;
    try {
        static_cast<void>(call(enqueue, {queue, 0x12345000U, 4U}));
        FAIL("slow OpenSL queue memory call did not fault");
    } catch (const ogplay::memory::MemoryFault& error) {
        slow_fault = error.what();
    }
    ogplay::cpu::DynarmicCpu fast_cpu(fixture.bus);
    fast_cpu.SetHostCallHook(fixture.boundary.FastHostCallHook());
    ogplay::cpu::A32State fast_state;
    fast_state.SetState(ogplay::cpu::ExecutionState::thumb);
    fast_state.SetThreadId(1U);
    fast_state.SetRegister(ogplay::cpu::CoreRegister::pc, enqueue & ~UINT32_C(1));
    fast_state.SetRegister(ogplay::cpu::CoreRegister::r0, queue);
    fast_state.SetRegister(ogplay::cpu::CoreRegister::r1, 0x12345000U);
    fast_state.SetRegister(ogplay::cpu::CoreRegister::r2, 4U);
    fast_state.SetRegister(ogplay::cpu::CoreRegister::sp, fixture.stack.Value());
    fast_cpu.SetState(fast_state);
    const auto stopped = fast_cpu.Run(4U);
    REQUIRE(stopped.reason == ogplay::cpu::RunStopReason::host_call_fault);
    try {
        static_cast<void>(fixture.boundary.Handle(fast_cpu, stopped));
        FAIL("fast OpenSL queue memory fault was not restored");
    } catch (const ogplay::memory::MemoryFault& error) {
        CHECK(std::string(error.what()) == slow_fault);
        CHECK(error.Address() == ogplay::memory::GuestAddress{0x12345000U});
        CHECK(error.ThreadId() == 1U);
    }
}

TEST_CASE("OpenSL ES rejects oversized enqueue before copying guest memory") {
    BoundaryFixture fixture;
    const auto call = [&](const std::uint32_t address, const std::initializer_list<std::uint32_t> arguments) {
        const std::vector words(arguments);
        return BoundaryCallAddress(fixture, address, words);
    };
    const auto iid = [](const std::string_view name) {
        const auto found = std::find_if(ogplay::runtime::OpenSlesIids().begin(), ogplay::runtime::OpenSlesIids().end(),
                                        [&](const auto& candidate) { return candidate.name == name; });
        REQUIRE(found != ogplay::runtime::OpenSlesIids().end());
        return found->value_address.Value();
    };
    const auto create = fixture.boundary.Symbols().Lookup("libOpenSLES.so", "slCreateEngine");
    REQUIRE(create.has_value());
    CHECK(call(create->Value(), {fixture.output.Value(), 0U, 0U, 0U, 0U, 0U}) == 0U);
    const auto engine_object = fixture.bus.Read32(fixture.output, 1U);
    const auto object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable}, 1U), {engine_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable + 12U}, 1U),
               {engine_object, iid("SL_IID_ENGINE"), fixture.output.Add(4U).Value()}) == 0U);
    const auto engine = fixture.bus.Read32(fixture.output.Add(4U), 1U);
    const auto engine_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 7U * 4U}, 1U),
               {engine, fixture.output.Add(8U).Value(), 0U, 0U, 0U}) == 0U);
    const auto mix_object = fixture.bus.Read32(fixture.output.Add(8U), 1U);
    const auto mix_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object_vtable}, 1U), {mix_object, 0U}) == 0U);
    const auto source = fixture.output.Add(0x100U);
    const auto source_locator = fixture.output.Add(0x120U);
    const auto source_format = fixture.output.Add(0x140U);
    const auto sink = fixture.output.Add(0x180U);
    const auto sink_locator = fixture.output.Add(0x1a0U);
    fixture.bus.Write32(source, source_locator.Value(), 1U);
    fixture.bus.Write32(source.Add(4U), source_format.Value(), 1U);
    fixture.bus.Write32(source_locator, 0x800007bdU, 1U);
    fixture.bus.Write32(source_locator.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format, 2U, 1U);
    fixture.bus.Write32(source_format.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format.Add(8U), 48000000U, 1U);
    fixture.bus.Write32(source_format.Add(12U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(16U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(20U), 4U, 1U);
    fixture.bus.Write32(source_format.Add(24U), 2U, 1U);
    fixture.bus.Write32(sink, sink_locator.Value(), 1U);
    fixture.bus.Write32(sink.Add(4U), 0U, 1U);
    fixture.bus.Write32(sink_locator, 4U, 1U);
    fixture.bus.Write32(sink_locator.Add(4U), mix_object, 1U);
    const auto interface_ids = fixture.output.Add(0x1c0U);
    const auto interface_required = fixture.output.Add(0x1d0U);
    fixture.bus.Write32(interface_ids, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), 1U);
    fixture.bus.Write32(interface_required, 1U, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 2U * 4U}, 1U),
               {engine, fixture.output.Add(12U).Value(), source.Value(), sink.Value(), 1U, interface_ids.Value(),
                interface_required.Value()}) == 0U);
    const auto player_object = fixture.bus.Read32(fixture.output.Add(12U), 1U);
    const auto player_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{player_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable}, 1U), {player_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), fixture.output.Add(20U).Value()}) == 0U);
    const auto queue = fixture.bus.Read32(fixture.output.Add(20U), 1U);
    const auto queue_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{queue}, 1U);
    const auto enqueue = fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U);
    CHECK(call(enqueue, {queue, fixture.output.Add(0x200U).Value(),
                         ogplay::audio::OpenSlesPcmMixer::kMaximumBufferBytes + 1U}) == 3U);
}

TEST_CASE("OpenSL single-buffer callbacks refill the track before the next mix") {
    std::vector<ogplay::runtime::OpenSlesGuestCallback> callbacks;
    BoundaryFixture fixture(1U, &callbacks);
    const auto call = [&](const std::uint32_t address, const std::initializer_list<std::uint32_t> arguments) {
        const std::vector words(arguments);
        return BoundaryCallAddress(fixture, address, words);
    };
    const auto iid = [](const std::string_view name) {
        const auto found = std::find_if(ogplay::runtime::OpenSlesIids().begin(), ogplay::runtime::OpenSlesIids().end(),
                                        [&](const auto& candidate) { return candidate.name == name; });
        REQUIRE(found != ogplay::runtime::OpenSlesIids().end());
        return found->value_address.Value();
    };
    const auto create = fixture.boundary.Symbols().Lookup("libOpenSLES.so", "slCreateEngine");
    REQUIRE(create.has_value());
    CHECK(call(create->Value(), {fixture.output.Value(), 0U, 0U, 0U, 0U, 0U}) == 0U);
    const auto engine_object = fixture.bus.Read32(fixture.output, 1U);
    const auto object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable}, 1U), {engine_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable + 12U}, 1U),
               {engine_object, iid("SL_IID_ENGINE"), fixture.output.Add(4U).Value()}) == 0U);
    const auto engine = fixture.bus.Read32(fixture.output.Add(4U), 1U);
    const auto engine_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 7U * 4U}, 1U),
               {engine, fixture.output.Add(8U).Value(), 0U, 0U, 0U}) == 0U);
    const auto mix_object = fixture.bus.Read32(fixture.output.Add(8U), 1U);
    const auto mix_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object_vtable}, 1U), {mix_object, 0U}) == 0U);
    const auto source = fixture.output.Add(0x100U);
    const auto source_locator = fixture.output.Add(0x120U);
    const auto source_format = fixture.output.Add(0x140U);
    const auto sink = fixture.output.Add(0x180U);
    const auto sink_locator = fixture.output.Add(0x1a0U);
    fixture.bus.Write32(source, source_locator.Value(), 1U);
    fixture.bus.Write32(source.Add(4U), source_format.Value(), 1U);
    fixture.bus.Write32(source_locator, 0x800007bdU, 1U);
    fixture.bus.Write32(source_locator.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format, 2U, 1U);
    fixture.bus.Write32(source_format.Add(4U), 2U, 1U);
    fixture.bus.Write32(source_format.Add(8U), 44100000U, 1U);
    fixture.bus.Write32(source_format.Add(12U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(16U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(20U), 3U, 1U);
    fixture.bus.Write32(source_format.Add(24U), 2U, 1U);
    fixture.bus.Write32(sink, sink_locator.Value(), 1U);
    fixture.bus.Write32(sink.Add(4U), 0U, 1U);
    fixture.bus.Write32(sink_locator, 4U, 1U);
    fixture.bus.Write32(sink_locator.Add(4U), mix_object, 1U);
    const auto interface_ids = fixture.output.Add(0x1c0U);
    const auto interface_required = fixture.output.Add(0x1d0U);
    fixture.bus.Write32(interface_ids, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), 1U);
    fixture.bus.Write32(interface_required, 1U, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 2U * 4U}, 1U),
               {engine, fixture.output.Add(12U).Value(), source.Value(), sink.Value(), 1U, interface_ids.Value(),
                interface_required.Value()}) == 0U);
    const auto player_object = fixture.bus.Read32(fixture.output.Add(12U), 1U);
    const auto player_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{player_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable}, 1U), {player_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), fixture.output.Add(20U).Value()}) == 0U);
    const auto queue = fixture.bus.Read32(fixture.output.Add(20U), 1U);
    const auto queue_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{queue}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 3U * 4U}, 1U),
               {queue, 0x60000003U, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_PLAY"), fixture.output.Add(24U).Value()}) == 0U);
    const auto play = fixture.bus.Read32(fixture.output.Add(24U), 1U);
    const auto play_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{play}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 4U * 4U}, 1U), {play, 0x60000005U, 0U}) ==
          0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 5U * 4U}, 1U), {play, 7U}) == 0U);
    const auto pcm = fixture.output.Add(0x400U);
    std::vector<std::byte> pcm_bytes(1024U);
    for (std::size_t offset = 0; offset < pcm_bytes.size(); offset += 2U) {
        pcm_bytes[offset] = std::byte{0xe8};
        pcm_bytes[offset + 1U] = std::byte{0x03};
    }
    fixture.memory.Write(pcm, pcm_bytes, 1U);
    const auto enqueue = fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U);
    const auto set_state = fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U);
    const auto queue_state = fixture.output.Add(0x300U);
    const auto get_state = [&] {
        REQUIRE(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 8U}, 1U),
                     {queue, queue_state.Value()}) == 0U);
        return std::pair{fixture.bus.Read32(queue_state, 1U), fixture.bus.Read32(queue_state.Add(4U), 1U)};
    };
    SUBCASE("enqueue and PLAYING pull immediately but play events require playback") {
        for (const auto state : {1U, 2U}) {
            REQUIRE(call(set_state, {play, state}) == 0U);
            REQUIRE(call(enqueue, {queue, pcm.Value(), 1024U}) == 0U);
            CHECK(callbacks.empty());
            CHECK(get_state() == std::pair{1U, 0U});
            REQUIRE(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 4U}, 1U), {queue}) == 0U);
        }
        REQUIRE(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 7U * 4U}, 1U), {play, 1U}) == 0U);
        REQUIRE(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 10U * 4U}, 1U), {play, 1U}) == 0U);
        REQUIRE(call(enqueue, {queue, pcm.Value(), 1024U}) == 0U);
        REQUIRE(call(set_state, {play, 3U}) == 0U);
        CHECK(callbacks.size() == 1U);
        CHECK(get_state() == std::pair{0U, 1U});
        // Seven whole blocks fit in the 1881-frame track; the eighth is partly pulled.
        for (std::size_t index = 0; index < 7U; ++index)
            REQUIRE(call(enqueue, {queue, pcm.Value(), 1024U}) == 0U);
        REQUIRE(callbacks.size() == 7U);
        CHECK(get_state() == std::pair{1U, 7U});
        CHECK(call(enqueue, {queue, pcm.Value(), 1024U}) == 7U);
        const auto snapshots = fixture.boundary.PcmPlayback().TrySnapshotBufferQueues();
        REQUIRE(snapshots.has_value());
        REQUIRE(snapshots->size() == 1U);
        const auto player = snapshots->front().first;
        CHECK(fixture.boundary.PcmPlayback().PositionFrames(player) == 0U);
        for (const auto& callback : callbacks)
            CHECK(callback.function == 0x60000003U);
        std::array<std::int16_t, 512> output{};
        static_cast<void>(fixture.boundary.MixOpenSlesPcm16(output, 48000U));
        CHECK(get_state() == std::pair{0U, 8U});
        CHECK(fixture.boundary.PcmPlayback().PositionFrames(player) > 0U);
        const auto count_event = [&](std::uint32_t event) {
            return std::count_if(callbacks.begin(), callbacks.end(), [&](const auto& cb) {
                return cb.function == 0x60000005U && cb.arguments[2] == event;
            });
        };
        CHECK(count_event(1U) == 0);
        CHECK(count_event(2U) == 1);
        CHECK(count_event(4U) == 1);
        const auto old = callbacks.front();
        CHECK(fixture.boundary.OpenSlesCallbackCurrent(old.object_key, old.generation));
        REQUIRE(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 4U}, 1U), {queue}) == 0U);
        CHECK_FALSE(fixture.boundary.OpenSlesCallbackCurrent(old.object_key, old.generation));
        return;
    }
    SUBCASE("single-slot callback refill keeps up with output") {}
    std::size_t dispatched{};
    const auto refill = [&] {
        std::size_t iterations{};
        while (dispatched < callbacks.size() && iterations++ < 32U) {
            const auto callback = callbacks[dispatched++];
            REQUIRE(fixture.boundary.OpenSlesCallbackCurrent(callback.object_key, callback.generation));
            if (callback.function == 0x60000003U) REQUIRE(call(enqueue, {queue, pcm.Value(), 1024U}) == 0U);
        }
        REQUIRE(dispatched == callbacks.size());
    };
    REQUIRE(call(enqueue, {queue, pcm.Value(), 1U}) == 0U);
    REQUIRE(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U), {play, 3U}) == 0U);
    refill();
    std::array<std::int16_t, 2048> output{};
    std::uint64_t player{};
    for (std::size_t round = 0; round < 32U; ++round) {
        output.fill(0);
        const auto consumed = fixture.boundary.MixOpenSlesPcm16(output, 48000U);
        if (!consumed.empty()) player = consumed[0].player;
        refill();
        if (round != 0U) CHECK(std::all_of(output.begin(), output.end(), [](auto sample) { return sample == 1000; }));
    }
    REQUIRE(player != 0U);
    const auto snapshot = fixture.boundary.PcmPlayback().Snapshot(player);
    CHECK(snapshot.underrun_count <= 1U);
    CHECK(snapshot.underrun_output_frames <= 1024U);
    const auto expected = 32U * 1024U * 44100U / 48000U;
    CHECK(snapshot.consumed_source_frames >= expected - 256U);
    CHECK(snapshot.consumed_source_frames <= expected + 256U);
}

TEST_CASE("OpenSL ES caps pending callbacks in one mix") {
    std::vector<ogplay::runtime::OpenSlesGuestCallback> callbacks;
    BoundaryFixture fixture(1U, &callbacks);
    const auto call = [&](const std::uint32_t address, const std::initializer_list<std::uint32_t> arguments) {
        const std::vector words(arguments);
        return BoundaryCallAddress(fixture, address, words);
    };
    const auto iid = [](const std::string_view name) {
        const auto found = std::find_if(ogplay::runtime::OpenSlesIids().begin(), ogplay::runtime::OpenSlesIids().end(),
                                        [&](const auto& candidate) { return candidate.name == name; });
        REQUIRE(found != ogplay::runtime::OpenSlesIids().end());
        return found->value_address.Value();
    };
    const auto create = fixture.boundary.Symbols().Lookup("libOpenSLES.so", "slCreateEngine");
    REQUIRE(create.has_value());
    CHECK(call(create->Value(), {fixture.output.Value(), 0U, 0U, 0U, 0U, 0U}) == 0U);
    const auto engine_object = fixture.bus.Read32(fixture.output, 1U);
    const auto object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable}, 1U), {engine_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable + 12U}, 1U),
               {engine_object, iid("SL_IID_ENGINE"), fixture.output.Add(4U).Value()}) == 0U);
    const auto engine = fixture.bus.Read32(fixture.output.Add(4U), 1U);
    const auto engine_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 7U * 4U}, 1U),
               {engine, fixture.output.Add(8U).Value(), 0U, 0U, 0U}) == 0U);
    const auto mix_object = fixture.bus.Read32(fixture.output.Add(8U), 1U);
    const auto mix_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object_vtable}, 1U), {mix_object, 0U}) == 0U);
    const auto source = fixture.output.Add(0x100U);
    const auto source_locator = fixture.output.Add(0x120U);
    const auto source_format = fixture.output.Add(0x140U);
    const auto sink = fixture.output.Add(0x180U);
    const auto sink_locator = fixture.output.Add(0x1a0U);
    fixture.bus.Write32(source, source_locator.Value(), 1U);
    fixture.bus.Write32(source.Add(4U), source_format.Value(), 1U);
    fixture.bus.Write32(source_locator, 0x800007bdU, 1U);
    fixture.bus.Write32(source_locator.Add(4U), 255U, 1U);
    fixture.bus.Write32(source_format, 2U, 1U);
    fixture.bus.Write32(source_format.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format.Add(8U), 48000000U, 1U);
    fixture.bus.Write32(source_format.Add(12U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(16U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(20U), 4U, 1U);
    fixture.bus.Write32(source_format.Add(24U), 2U, 1U);
    fixture.bus.Write32(sink, sink_locator.Value(), 1U);
    fixture.bus.Write32(sink.Add(4U), 0U, 1U);
    fixture.bus.Write32(sink_locator, 4U, 1U);
    fixture.bus.Write32(sink_locator.Add(4U), mix_object, 1U);
    const auto interface_ids = fixture.output.Add(0x1c0U);
    const auto interface_required = fixture.output.Add(0x1d0U);
    fixture.bus.Write32(interface_ids, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), 1U);
    fixture.bus.Write32(interface_required, 1U, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 2U * 4U}, 1U),
               {engine, fixture.output.Add(12U).Value(), source.Value(), sink.Value(), 1U, interface_ids.Value(),
                interface_required.Value()}) == 0U);
    const auto player_object = fixture.bus.Read32(fixture.output.Add(12U), 1U);
    const auto player_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{player_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable}, 1U), {player_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), fixture.output.Add(20U).Value()}) == 0U);
    const auto queue = fixture.bus.Read32(fixture.output.Add(20U), 1U);
    const auto queue_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{queue}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 3U * 4U}, 1U),
               {queue, 0x60000003U, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_PLAY"), fixture.output.Add(24U).Value()}) == 0U);
    const auto play = fixture.bus.Read32(fixture.output.Add(24U), 1U);
    const auto play_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{play}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 4U * 4U}, 1U), {play, 0x60000005U, 0U}) ==
          0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable + 5U * 4U}, 1U), {play, 7U}) == 0U);
    const auto pcm = fixture.output.Add(0x200U);
    const std::array pcm_bytes{std::byte{0xe8}, std::byte{0x03}};
    fixture.memory.Write(pcm, pcm_bytes, 1U);
    const auto enqueue = fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U);
    for (std::uint32_t index = 0; index < 255U; ++index) {
        CHECK(call(enqueue, {queue, pcm.Value(), 2U}) == 0U);
    }
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U), {play, 3U}) == 0U);
    std::vector<std::int16_t> mixed(512U);
    static_cast<void>(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U));
    CHECK(callbacks.size() == ogplay::runtime::kMaximumOpenSlesPendingCallbacks);
}

TEST_CASE("OpenSL ES recycles destroyed object slots and drops stale callbacks") {
    std::vector<ogplay::runtime::OpenSlesGuestCallback> callbacks;
    BoundaryFixture fixture(1U, &callbacks);
    const auto call = [&](const std::uint32_t address, const std::initializer_list<std::uint32_t> arguments) {
        const std::vector words(arguments);
        return BoundaryCallAddress(fixture, address, words);
    };
    const auto iid = [](const std::string_view name) {
        const auto found = std::find_if(ogplay::runtime::OpenSlesIids().begin(), ogplay::runtime::OpenSlesIids().end(),
                                        [&](const auto& candidate) { return candidate.name == name; });
        REQUIRE(found != ogplay::runtime::OpenSlesIids().end());
        return found->value_address.Value();
    };
    const auto create = fixture.boundary.Symbols().Lookup("libOpenSLES.so", "slCreateEngine");
    REQUIRE(create.has_value());
    CHECK(call(create->Value(), {fixture.output.Value(), 0U, 0U, 0U, 0U, 0U}) == 0U);
    const auto first_engine = fixture.bus.Read32(fixture.output, 1U);
    const auto object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{first_engine}, 1U);
    const auto destroy = fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable + 6U * 4U}, 1U);
    CHECK(call(destroy, {first_engine}) == 0U);
    CHECK(call(create->Value(), {fixture.output.Add(4U).Value(), 0U, 0U, 0U, 0U, 0U}) == 0U);
    const auto reused_engine = fixture.bus.Read32(fixture.output.Add(4U), 1U);
    CHECK(reused_engine == first_engine);

    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable}, 1U), {reused_engine, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{object_vtable + 12U}, 1U),
               {reused_engine, iid("SL_IID_ENGINE"), fixture.output.Add(8U).Value()}) == 0U);
    const auto engine = fixture.bus.Read32(fixture.output.Add(8U), 1U);
    const auto engine_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{engine}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 7U * 4U}, 1U),
               {engine, fixture.output.Add(12U).Value(), 0U, 0U, 0U}) == 0U);
    const auto mix_object = fixture.bus.Read32(fixture.output.Add(12U), 1U);
    const auto mix_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{mix_object_vtable}, 1U), {mix_object, 0U}) == 0U);
    const auto source = fixture.output.Add(0x100U);
    const auto source_locator = fixture.output.Add(0x120U);
    const auto source_format = fixture.output.Add(0x140U);
    const auto sink = fixture.output.Add(0x180U);
    const auto sink_locator = fixture.output.Add(0x1a0U);
    fixture.bus.Write32(source, source_locator.Value(), 1U);
    fixture.bus.Write32(source.Add(4U), source_format.Value(), 1U);
    fixture.bus.Write32(source_locator, 0x800007bdU, 1U);
    fixture.bus.Write32(source_locator.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format, 2U, 1U);
    fixture.bus.Write32(source_format.Add(4U), 1U, 1U);
    fixture.bus.Write32(source_format.Add(8U), 48000000U, 1U);
    fixture.bus.Write32(source_format.Add(12U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(16U), 16U, 1U);
    fixture.bus.Write32(source_format.Add(20U), 4U, 1U);
    fixture.bus.Write32(source_format.Add(24U), 2U, 1U);
    fixture.bus.Write32(sink, sink_locator.Value(), 1U);
    fixture.bus.Write32(sink.Add(4U), 0U, 1U);
    fixture.bus.Write32(sink_locator, 4U, 1U);
    fixture.bus.Write32(sink_locator.Add(4U), mix_object, 1U);
    const auto interface_ids = fixture.output.Add(0x1c0U);
    const auto interface_required = fixture.output.Add(0x1d0U);
    fixture.bus.Write32(interface_ids, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), 1U);
    fixture.bus.Write32(interface_required, 1U, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{engine_vtable + 2U * 4U}, 1U),
               {engine, fixture.output.Add(16U).Value(), source.Value(), sink.Value(), 1U, interface_ids.Value(),
                interface_required.Value()}) == 0U);
    const auto player_object = fixture.bus.Read32(fixture.output.Add(16U), 1U);
    const auto player_object_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{player_object}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable}, 1U), {player_object, 0U}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_ANDROIDSIMPLEBUFFERQUEUE"), fixture.output.Add(20U).Value()}) == 0U);
    const auto queue = fixture.bus.Read32(fixture.output.Add(20U), 1U);
    const auto queue_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{queue}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 3U * 4U}, 1U),
               {queue, 0x60000003U, 0x5678U}) == 0U);
    const auto pcm = fixture.output.Add(0x200U);
    const std::array pcm_bytes{std::byte{0xe8}, std::byte{0x03}, std::byte{0xd0}, std::byte{0x07}};
    fixture.memory.Write(pcm, pcm_bytes, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable}, 1U),
               {queue, pcm.Value(), static_cast<std::uint32_t>(pcm_bytes.size())}) == 0U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{player_object_vtable + 12U}, 1U),
               {player_object, iid("SL_IID_PLAY"), fixture.output.Add(24U).Value()}) == 0U);
    const auto play = fixture.bus.Read32(fixture.output.Add(24U), 1U);
    const auto play_vtable = fixture.bus.Read32(ogplay::memory::GuestAddress{play}, 1U);
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{play_vtable}, 1U), {play, 3U}) == 0U);
    std::array<std::int16_t, 4> mixed{};
    CHECK(fixture.boundary.MixOpenSlesPcm16(mixed, 48000U).empty());
    REQUIRE(callbacks.size() == 1U);
    const auto generation = callbacks[0].generation;
    CHECK(fixture.boundary.OpenSlesCallbackCurrent(callbacks[0].object_key, generation));
    CHECK(call(fixture.bus.Read32(ogplay::memory::GuestAddress{queue_vtable + 4U}, 1U), {queue}) == 0U);
    CHECK_FALSE(fixture.boundary.OpenSlesCallbackCurrent(callbacks[0].object_key, generation));
    CHECK(call(destroy, {reused_engine}) == 0U);
    CHECK_THROWS_AS(static_cast<void>(call(destroy, {player_object})), std::runtime_error);
}

namespace {

// This fixture exercises the actual guest vtables, shared VFS capture and
// session ordering (encoded music mixed once, before the OpenSL event pump).
struct FdPlayerFixture final {
    ogplay::runtime::VirtualFileSystem vfs;
    ogplay::audio::EncodedMusicMixer music{ogplay::video::MakeFfmpegAudioDecoder()};
    std::vector<ogplay::runtime::OpenSlesGuestCallback> callbacks;
    std::size_t captures{};
    bool media_enabled{true};
    std::int32_t fd{};
    std::size_t encoded_size{};
    std::function<std::shared_ptr<const ogplay::audio::EncodedAudioDataSource>(std::int32_t, std::uint64_t,
                                                                               std::uint64_t, std::string&)>
        capture_override;
    BoundaryFixture f{1U,
                      &callbacks,
                      {},
                      true,
                      {},
                      false,
                      ogplay::gles::CompressedTextureFamily::all,
                      0,
                      {},
                      {},
                      {},
                      {[this](auto descriptor, auto offset, auto length, auto& error) {
                           ++captures;
                           if (capture_override) return capture_override(descriptor, offset, length, error);
                           return ogplay::runtime::CaptureDescriptorAudioSource(&vfs, descriptor, offset, length,
                                                                                error);
                       },
                       media_enabled ? &music : nullptr}};
    const ogplay::memory::GuestAddress source{f.output.Add(0x100U)};
    const ogplay::memory::GuestAddress locator{f.output.Add(0x120U)};
    const ogplay::memory::GuestAddress format{f.output.Add(0x140U)};
    const ogplay::memory::GuestAddress sink{f.output.Add(0x180U)};
    const ogplay::memory::GuestAddress sink_locator{f.output.Add(0x1a0U)};
    const ogplay::memory::GuestAddress ids{f.output.Add(0x1c0U)};
    const ogplay::memory::GuestAddress required{f.output.Add(0x1e0U)};
    std::uint32_t engine{}, mix{}, player{}, play{}, seek{}, volume{};

    std::uint32_t Read(ogplay::memory::GuestAddress address) { return f.bus.Read32(address, 1U); }

    void Write(ogplay::memory::GuestAddress address, std::uint32_t value) { f.bus.Write32(address, value, 1U); }

    void Write64(ogplay::memory::GuestAddress address, std::uint64_t value) {
        Write(address, static_cast<std::uint32_t>(value));
        Write(address.Add(4U), static_cast<std::uint32_t>(value >> 32U));
    }

    std::uint32_t Iid(std::string_view name) {
        for (const auto& iid : ogplay::runtime::OpenSlesIids())
            if (iid.name == name) return iid.value_address.Value();
        FAIL("unknown IID");
        return 0;
    }

    std::uint32_t Call(std::uint32_t handle, std::uint32_t slot, std::initializer_list<std::uint32_t> args = {}) {
        std::vector<std::uint32_t> words{handle};
        words.insert(words.end(), args);
        const auto table = Read(ogplay::memory::GuestAddress{handle});
        return BoundaryCallAddress(f, Read(ogplay::memory::GuestAddress{table}.Add(slot * 4U)), words);
    }

    std::uint32_t Interface(std::uint32_t object, std::string_view name) {
        REQUIRE(Call(object, 3, {Iid(name), f.output.Value()}) == 0U);
        return Read(f.output);
    }

    void Requests(std::initializer_list<std::pair<std::string_view, bool>> interfaces) {
        std::size_t i{};
        for (const auto& [name, needed] : interfaces) {
            Write(ids.Add(i * 4U), Iid(name));
            Write(required.Add(i * 4U), needed ? 1U : 0U);
            ++i;
        }
    }

    std::uint32_t Create(std::uint32_t count = 3) {
        const auto result =
            Call(engine, 2, {f.output.Value(), source.Value(), sink.Value(), count, ids.Value(), required.Value()});
        player = Read(f.output);
        return result;
    }

    void Realize() {
        REQUIRE(Call(player, 0, {0}) == 0U);
        play = Interface(player, "SL_IID_PLAY");
        seek = Interface(player, "SL_IID_SEEK");
        volume = Interface(player, "SL_IID_VOLUME");
    }

    std::uint32_t Value(std::uint32_t handle, std::uint32_t slot) {
        REQUIRE(Call(handle, slot, {f.output.Value()}) == 0U);
        return Read(f.output);
    }

    std::vector<std::int64_t> Pump(std::size_t frames = 480) {
        std::vector<std::int64_t> pcm(frames * 2U);
        music.MixIntoAccumulator(pcm, 48000);
        static_cast<void>(f.boundary.MixOpenSlesIntoAccumulator(pcm, 48000));
        return pcm;
    }

    void WaitPrepared() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (Value(play, 2) == 0xffffffffU && std::chrono::steady_clock::now() < deadline) {
            Pump(0);
            std::this_thread::yield();
        }
        REQUIRE(Value(play, 2) != 0xffffffffU);
    }

    explicit FdPlayerFixture(bool enabled = true) : media_enabled(enabled) {
        std::ifstream input(std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/audio/short-cbr-mp3.mp3",
                            std::ios::binary);
        REQUIRE(input.good());
        const std::vector<char> bytes{std::istreambuf_iterator<char>{input}, {}};
        encoded_size = bytes.size();
        std::vector<std::byte> pak(37U, std::byte{0xa5});
        for (auto byte : bytes)
            pak.push_back(static_cast<std::byte>(byte));
        pak.insert(pak.end(), 29U, std::byte{0x5a});
        vfs.PutFile("/music.pak", pak, false);
        fd = vfs.Open("/music.pak", {.read = true});
        const auto create = f.boundary.Symbols().Lookup("libOpenSLES.so", "slCreateEngine");
        REQUIRE(create);
        const std::array args{f.output.Value(), 0U, 0U, 0U, 0U, 0U};
        REQUIRE(BoundaryCallAddress(f, create->Value(), args) == 0U);
        const auto object = Read(f.output);
        REQUIRE(Call(object, 0, {0}) == 0U);
        engine = Interface(object, "SL_IID_ENGINE");
        REQUIRE(Call(engine, 7, {f.output.Value(), 0, 0, 0}) == 0U);
        mix = Read(f.output);
        REQUIRE(Call(mix, 0, {0}) == 0U);
        Write(source, locator.Value());
        Write(source.Add(4), format.Value());
        Write(locator, 0x800007bcU);
        Write(locator.Add(4), static_cast<std::uint32_t>(fd));
        Write64(locator.Add(8), 37);
        Write64(locator.Add(16), encoded_size);
        Write(format, 1);
        Write(format.Add(4), 0);
        Write(format.Add(8), 0);
        Write(sink, sink_locator.Value());
        Write(sink.Add(4), 0);
        Write(sink_locator, 4);
        Write(sink_locator.Add(4), mix);
        Requests({{"SL_IID_SEEK", true}, {"SL_IID_VOLUME", true}, {"SL_IID_ANDROIDCONFIGURATION", true}});
    }
};

class CancelledAudioSource final : public ogplay::audio::EncodedAudioDataSource {
public:
    std::promise<void> entered;

    std::uint64_t Size() const noexcept override { return 1024; }

    std::size_t ReadAt(std::uint64_t, std::span<std::byte>, std::stop_token stop) const override {
        std::call_once(once, [this] { const_cast<CancelledAudioSource*>(this)->entered.set_value(); });
        std::unique_lock lock(mutex);
        condition.wait(lock, stop, [] { return false; });
        return 0;
    }

private:
    // call_once uses a flag shared only by this source's decoder reads.
    mutable std::once_flag once;
    mutable std::mutex mutex;
    mutable std::condition_variable_any condition;
};

}  // namespace

TEST_CASE("OpenSL engine reports the API19 extension including its terminator") {
    FdPlayerFixture t;
    const auto length = t.f.output;
    const auto name = length.Add(8);
    CHECK(t.Value(t.engine, 12) == 1);
    t.Write(length, 0xabcd0000);
    REQUIRE(t.Call(t.engine, 13, {0, 0, length.Value()}) == 0U);
    CHECK(t.Read(length) == 0xabcd0015U);
    t.Write(length, 4);
    CHECK(t.Call(t.engine, 13, {0, name.Value(), length.Value()}) == 7U);
    CHECK(t.Read(length) == 21);
    CHECK(t.Read(name) == 0x00444e41U);
    REQUIRE(t.Call(t.engine, 13, {0, name.Value(), length.Value()}) == 0U);
    CHECK(t.Call(t.engine, 14, {name.Value(), length.Value()}) == 0U);
    CHECK(t.Read(length) == 1);
}

TEST_CASE("OpenSL FD exposes required seek mute solo and volume with prefetch callbacks") {
    FdPlayerFixture t;
    t.Requests({{"SL_IID_SEEK", true},
                {"SL_IID_MUTESOLO", true},
                {"SL_IID_VOLUME", true},
                {"SL_IID_PREFETCHSTATUS", true},
                {"SL_IID_PLAYBACKRATE", true}});
    REQUIRE(t.Create(5) == 0U);
    t.Realize();
    const auto channels = t.Interface(t.player, "SL_IID_MUTESOLO");
    const auto prefetch = t.Interface(t.player, "SL_IID_PREFETCHSTATUS");
    const auto rate = t.Interface(t.player, "SL_IID_PLAYBACKRATE");
    CHECK(t.Call(rate, 0, {2000}) == 0U);
    CHECK((t.Value(channels, 4) & 0xffU) == 0U);
    CHECK(t.Call(channels, 0, {0, 1}) == 12U);
    CHECK(t.Value(prefetch, 0) == 1U);
    CHECK(t.Value(prefetch, 1) == 0U);
    CHECK(t.Value(prefetch, 6) == 100U);
    CHECK(t.Call(prefetch, 2, {0x60000001U, 42}) == 0U);
    CHECK(t.Call(prefetch, 3, {3}) == 0U);
    SUBCASE("ready") {
        REQUIRE(t.Call(t.play, 0, {3}) == 0U);
        t.WaitPrepared();
        CHECK(t.Value(prefetch, 0) == 2U);
        CHECK(t.Value(prefetch, 1) == 1000U);
        REQUIRE(t.callbacks.size() == 2U);
        CHECK(t.callbacks[0].arguments[0] == prefetch);
        CHECK(t.callbacks[0].arguments[1] == 42U);
        CHECK(t.callbacks[0].arguments[2] == 1U);
        CHECK(t.callbacks[1].arguments[2] == 2U);
        CHECK((t.Value(channels, 4) & 0xffU) == 1U);
        t.Pump(480);
        CHECK(t.Value(t.play, 3) == 20U);
    }
    SUBCASE("prepare failure combines events only with both bits") {
        bool both = true;
        SUBCASE("status alone") {
            both = false;
            CHECK(t.Call(prefetch, 3, {1}) == 0U);
        }
        SUBCASE("both") {}
        t.vfs.Close(t.fd);
        REQUIRE(t.Call(t.play, 0, {2}) == 0U);
        t.Pump();
        REQUIRE(t.callbacks.size() == (both ? 1U : 0U));
        if (both) CHECK(t.callbacks.front().arguments[2] == 3U);
        CHECK(t.Value(prefetch, 0) == 1U);
        CHECK(t.Value(prefetch, 1) == 0U);
    }
}

TEST_CASE("OpenSL PCM required rate direct gain and starvation through guest vtables") {
    FdPlayerFixture t;
    t.Write(t.locator, 6);
    t.Write(t.locator.Add(4), 1);
    t.Write(t.format, 2);
    t.Write(t.format.Add(4), 1);
    t.Write(t.format.Add(8), 48000000);
    t.Write(t.format.Add(12), 16);
    t.Write(t.format.Add(16), 16);
    t.Write(t.format.Add(20), 4);
    t.Write(t.format.Add(24), 2);
    t.Requests({{"SL_IID_MUTESOLO", true}});
    CHECK(t.Create(1) == 12U);
    CHECK(t.player == 0U);
    t.Requests({{"SL_IID_PLAYBACKRATE", true},
                {"SL_IID_MUTESOLO", false},
                {"SL_IID_EFFECTSEND", true},
                {"SL_IID_VOLUME", true},
                {"SL_IID_PREFETCHSTATUS", true}});
    REQUIRE(t.Create(5) == 0U);
    REQUIRE(t.Call(t.player, 0, {0}) == 0U);
    CHECK(t.Call(t.player, 3, {t.Iid("SL_IID_MUTESOLO"), t.f.output.Value()}) == 12U);
    const auto rate = t.Interface(t.player, "SL_IID_PLAYBACKRATE");
    const auto effect = t.Interface(t.player, "SL_IID_EFFECTSEND");
    const auto volume = t.Interface(t.player, "SL_IID_VOLUME");
    const auto play = t.Interface(t.player, "SL_IID_PLAY");
    const auto queue = t.Interface(t.player, "SL_IID_BUFFERQUEUE");
    const auto prefetch = t.Interface(t.player, "SL_IID_PREFETCHSTATUS");
    t.Write(t.f.output, 0);
    CHECK(t.Value(rate, 1) == 1000U);
    CHECK(t.Call(rate, 0, {499}) == 2U);
    CHECK(t.Call(rate, 0, {2001}) == 2U);
    CHECK(t.Call(rate, 0, {2000}) == 0U);
    CHECK(t.Value(rate, 1) == 2000U);
    CHECK(t.Call(rate, 2, {0x800}) == 12U);
    CHECK(t.Value(rate, 3) == 0x400U);
    CHECK(t.Call(effect, 2, {1}) == 2U);
    CHECK(t.Call(effect, 2, {static_cast<unsigned>(-2000)}) == 0U);
    CHECK(static_cast<std::int16_t>(t.Value(effect, 3)) == -2000);
    CHECK(t.Call(effect, 0, {0, 1, 0}) == 2U);
    CHECK(t.Call(volume, 7, {1000}) == 0U);
    CHECK(t.Call(volume, 5, {7}) == 0U);
    CHECK(t.Call(play, 4, {0x60000001U, 42}) == 0U);
    CHECK(t.Call(play, 5, {0x18}) == 0U);
    CHECK(t.Call(play, 0, {3}) == 0U);
    t.Write(t.f.output, 0x03e803e8);
    CHECK(t.Call(queue, 0, {t.f.output.Value(), 4}) == 0U);
    CHECK(t.Value(prefetch, 0) == 2U);
    CHECK(t.Pump(1) == std::vector<std::int64_t>{0, 100});
    t.Pump(2);
    t.Pump(2);
    CHECK(t.Value(prefetch, 0) == 1U);
    REQUIRE(t.callbacks.size() == 1U);
    CHECK(t.callbacks.front().arguments[2] == 0x10U);
}

TEST_CASE("OpenSL ES FD player prepares the pak window and controls encoded music") {
    FdPlayerFixture t;
    REQUIRE(t.Create() == 0U);
    CHECK(t.captures == 0U);
    const auto config = t.Interface(t.player, "SL_IID_ANDROIDCONFIGURATION");
    WriteGuestString(t.f, t.f.output.Add(0x300), "androidPlaybackStreamType");
    t.Write(t.f.output, 5);
    REQUIRE(t.Call(config, 0, {t.f.output.Add(0x300).Value(), t.f.output.Value(), 4}) == 0U);
    t.music.SetStreamGain(3, 0.0F);
    t.Realize();
    CHECK(t.captures == 0U);
    CHECK(t.Value(t.play, 2) == 0xffffffffU);
    CHECK(t.Value(t.play, 3) == 0U);
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    CHECK(t.captures == 1U);
    t.vfs.Close(t.fd);                      // first prepare has already captured the owning lease
    REQUIRE(t.Call(t.play, 0, {2}) == 0U);  // pause while preparing cancels pending play
    t.WaitPrepared();
    CHECK(t.Value(t.play, 1) == 2U);
    const auto paused = t.Pump();
    CHECK(std::all_of(paused.begin(), paused.end(), [](auto sample) { return sample == 0; }));
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    CHECK(t.Value(t.play, 2) == 300U);
    const auto pcm = t.Pump();
    CHECK(std::any_of(pcm.begin(), pcm.end(), [](auto sample) { return sample != 0; }));
    CHECK(t.Value(t.play, 3) == 10U);
    REQUIRE(t.Call(t.play, 0, {2}) == 0U);
    t.Pump();
    CHECK(t.Value(t.play, 3) == 10U);
    CHECK(t.Call(t.seek, 0, {100, 2}) == 0U);
    CHECK(t.Value(t.play, 3) == 100U);
    CHECK(t.Call(t.seek, 0, {0xffffffffU, 1}) == 0U);
    CHECK(t.Value(t.play, 3) == 300U);
    CHECK(t.Call(t.seek, 0, {0, 0}) == 2U);
    CHECK(t.Call(t.play, 0, {1}) == 0U);
    CHECK(t.Value(t.play, 3) == 0U);
    CHECK(t.Value(t.play, 1) == 1U);
    CHECK(t.Call(t.seek, 1, {1, 20, 20}) == 2U);
    CHECK(t.Call(t.seek, 1, {1, 1, 100}) == 12U);
    CHECK(t.Call(t.seek, 1, {7, 0, 100}) == 0U);  // API19 &&, normalize boolean
    CHECK(t.Call(t.seek, 1, {1, 1, 0xffffffffU}) == 0U);
    REQUIRE(t.Call(t.seek, 2, {t.f.output.Value(), t.f.output.Add(4).Value(), t.f.output.Add(8).Value()}) == 0U);
    CHECK(t.Read(t.f.output) == 1U);
    CHECK(t.Read(t.f.output.Add(4)) == 0U);
    CHECK(t.Read(t.f.output.Add(8)) == 0xffffffffU);
    CHECK(t.Call(t.seek, 1, {0, 0, 0xffffffffU}) == 0U);
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    REQUIRE(t.Call(t.volume, 3, {1}) == 0U);
    const auto muted = t.Pump();
    CHECK(std::all_of(muted.begin(), muted.end(), [](auto sample) { return sample == 0; }));
    CHECK(t.Value(t.play, 3) == 10U);
    CHECK(t.Call(t.volume, 3, {0}) == 0U);
    CHECK(t.Call(t.volume, 0, {static_cast<std::uint32_t>(-600)}) == 0U);
    CHECK(t.Call(t.volume, 5, {1}) == 0U);
    CHECK(t.Call(t.volume, 7, {1000}) == 0U);
    const auto panned = t.Pump();
    for (std::size_t i = 0; i < panned.size(); i += 2)
        CHECK(panned[i] == 0);
    CHECK(std::any_of(panned.begin(), panned.end(), [](auto sample) { return sample != 0; }));
    CHECK(t.Call(t.player, 6) == 0U);
    CHECK(t.music.CachedDecodedBytes() == 0U);
}

TEST_CASE("OpenSL ES FD player posts end marker and periodic callbacks outside locks") {
    FdPlayerFixture t;
    REQUIRE(t.Create() == 0U);
    t.Realize();
    REQUIRE(t.Call(t.play, 4, {0x60000001U, 77}) == 0U);
    REQUIRE(t.Call(t.play, 5, {7}) == 0U);
    REQUIRE(t.Call(t.play, 7, {5}) == 0U);
    REQUIRE(t.Call(t.play, 10, {10}) == 0U);
    REQUIRE(t.Call(t.play, 0, {2}) == 0U);
    t.WaitPrepared();
    CHECK(t.Value(t.play, 1) == 2U);
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    t.Pump(48000 * 2);
    CHECK(t.Value(t.play, 1) == 2U);
    CHECK(t.Value(t.play, 3) == 300U);
    const auto count = [&](auto event) {
        return std::count_if(t.callbacks.begin(), t.callbacks.end(),
                             [&](const auto& callback) { return callback.arguments[2] == event; });
    };
    CHECK(count(1U) == 1);
    CHECK(count(2U) == 1);
    CHECK(count(4U) == 1);
    for (const auto& callback : t.callbacks) {
        CHECK(callback.arguments[0] == t.play);
        CHECK(callback.arguments[1] == 77U);
        CHECK(t.f.boundary.OpenSlesCallbackCurrent(callback.object_key, callback.generation));
    }
    t.Pump();
    CHECK(count(1U) == 1);
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    CHECK(t.Value(t.play, 3) == 0U);  // restart after end
    REQUIRE(t.Call(t.seek, 1, {1, 0, 0xffffffffU}) == 0U);
    t.callbacks.clear();
    t.Pump(48000 * 3);
    CHECK(count(1U) == 0);
    CHECK(t.Value(t.play, 1) == 3U);
}

TEST_CASE("OpenSL ES FD source interfaces reject required queues and unsupported transports") {
    FdPlayerFixture t;
    for (auto name : {"SL_IID_BUFFERQUEUE", "SL_IID_ANDROIDSIMPLEBUFFERQUEUE"}) {
        t.Requests({{name, true}});
        CHECK(t.Create(1) == 12U);
        CHECK(t.player == 0U);
        t.Requests({{name, false}});
        REQUIRE(t.Create(1) == 0U);
        REQUIRE(t.Call(t.player, 0, {0}) == 0U);
        CHECK(t.Call(t.player, 3, {t.Iid(name), t.f.output.Value()}) == 12U);
        CHECK(t.Read(t.f.output) == 0U);
        CHECK(t.Call(t.player, 6) == 0U);
    }
    t.Write(t.locator, 1);
    CHECK(t.Create(0) == 9U);  // URI
    t.Write(t.locator, 0x800007bcU);
    t.Write(t.sink_locator, 6);
    CHECK(t.Create(0) == 9U);
    t.Write(t.sink_locator, 4);
    t.Write(t.locator, 0x800007beU);
    CHECK(t.Create(0) == 9U);
    t.Write(t.locator, 0x800007bcU);
    t.Write(t.format, 2);
    CHECK(t.Create(0) == 9U);
    t.Write(t.format, 1);
    t.Write(t.locator.Add(4), 0xffffffffU);
    CHECK(t.Create(0) == 2U);
    // PCM can optionally expose SEEK, but cannot require it (data.c).
    t.Write(t.locator, 6);
    t.Write(t.locator.Add(4), 1);
    t.Write(t.format, 2);
    t.Write(t.format.Add(4), 2);
    t.Write(t.format.Add(8), 48000000);
    t.Write(t.format.Add(12), 16);
    t.Write(t.format.Add(16), 16);
    t.Write(t.format.Add(20), 3);
    t.Write(t.format.Add(24), 2);
    t.Requests({{"SL_IID_SEEK", true}});
    CHECK(t.Create(1) == 12U);
    t.Requests({{"SL_IID_SEEK", false}});
    REQUIRE(t.Create(1) == 0U);
    REQUIRE(t.Call(t.player, 0, {0}) == 0U);
    const auto seek = t.Interface(t.player, "SL_IID_SEEK");
    CHECK(t.Call(seek, 0, {0, 1}) == 12U);
    CHECK(t.Call(seek, 1, {1, 0, 0xffffffffU}) == 12U);
}

TEST_CASE("OpenSL ES PCM players accept only the API19 Wilhelm sample rates") {
    // android_audioPlayer_checkSourceSink accepts SL_SAMPLINGRATE_8 .. SL_SAMPLINGRATE_48 only.
    FdPlayerFixture t;
    t.Write(t.locator, 6);
    t.Write(t.locator.Add(4), 1);
    t.Write(t.format, 2);
    t.Write(t.format.Add(4), 2);
    t.Write(t.format.Add(12), 16);
    t.Write(t.format.Add(16), 16);
    t.Write(t.format.Add(20), 3);
    t.Write(t.format.Add(24), 2);
    for (const auto milli_hz : {0U, 1000U, 30000000U, 44100001U, 64000000U, 88200000U, 96000000U, 192000000U}) {
        t.Write(t.format.Add(8), milli_hz);
        CHECK(t.Create(0) == 9U);
        CHECK(t.player == 0U);
    }
    for (const auto milli_hz :
         {8000000U, 11025000U, 12000000U, 16000000U, 22050000U, 24000000U, 32000000U, 44100000U, 48000000U}) {
        t.Write(t.format.Add(8), milli_hz);
        REQUIRE(t.Create(0) == 0U);
        CHECK(t.Call(t.player, 6) == 0U);
    }
}

TEST_CASE("OpenSL ES FD prepare captures at first pause and fails silently with accounting") {
    FdPlayerFixture t;
    REQUIRE(t.Create() == 0U);
    t.Realize();
    t.vfs.Close(t.fd);
    CHECK(t.Call(t.play, 0, {2}) == 0U);
    CHECK(t.captures == 1U);
    t.Pump();
    CHECK(t.Value(t.play, 2) == 0xffffffffU);
    CHECK(t.Value(t.play, 3) == 0U);
    CHECK(t.Call(t.play, 0, {3}) == 0U);
    CHECK(t.captures == 1U);
    CHECK_FALSE(t.f.ledger.Unimplemented().empty());
}

TEST_CASE("OpenSL ES FD destroy cancels an in-flight prepare worker") {
    FdPlayerFixture t;
    auto source = std::make_shared<CancelledAudioSource>();
    auto entered = source->entered.get_future();
    std::weak_ptr weak = source;
    t.capture_override = [&](auto, auto, auto, auto&) { return source; };
    REQUIRE(t.Create() == 0U);
    t.Realize();
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    REQUIRE(entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    source.reset();
    CHECK(t.Call(t.player, 6) == 0U);
    CHECK(weak.expired());
    CHECK(t.music.CachedDecodedBytes() == 0U);
}

TEST_CASE("OpenSL ES FD source clips file-size windows and accounts for rejected MP3") {
    FdPlayerFixture t;
    std::string error;
    auto remainder = ogplay::runtime::CaptureDescriptorAudioSource(&t.vfs, t.fd, 37, UINT64_MAX, error);
    REQUIRE(remainder);
    CHECK(remainder->Size() == t.encoded_size + 29U);
    CHECK_FALSE(ogplay::runtime::CaptureDescriptorAudioSource(&t.vfs, t.fd, UINT64_MAX, 1, error));
    CHECK(error == "offset is beyond the end of the file");
    std::ifstream input(std::filesystem::path{OGPLAY_SOURCE_DIR} / "tests/fixtures/audio/short-mp3.mp3",
                        std::ios::binary);
    REQUIRE(input.good());
    const std::vector<char> chars{std::istreambuf_iterator<char>{input}, {}};
    std::vector<std::byte> bytes;
    for (auto byte : chars)
        bytes.push_back(static_cast<std::byte>(byte));
    t.vfs.PutFile("/unsupported.mp3", bytes, false);
    const auto fd = t.vfs.Open("/unsupported.mp3", {.read = true});
    t.Write(t.locator.Add(4), static_cast<std::uint32_t>(fd));
    t.Write64(t.locator.Add(8), 0);
    t.Write64(t.locator.Add(16), UINT64_MAX);
    REQUIRE(t.Create() == 0U);
    t.Realize();
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (t.f.ledger.Unimplemented().empty() && std::chrono::steady_clock::now() < deadline) {
        t.Pump(0);
        std::this_thread::yield();
    }
    const auto hits = t.f.ledger.Unimplemented();
    REQUIRE(hits.size() == 1U);
    CHECK(hits[0].id == "android.media.audio_codec.mp3");
    const auto pcm = t.Pump();
    CHECK(std::all_of(pcm.begin(), pcm.end(), [](auto sample) { return sample == 0; }));
    CHECK(t.Value(t.play, 2) == 0xffffffffU);
}

TEST_CASE("OpenSL ES FD creation fails explicitly without injected media service") {
    FdPlayerFixture t(false);
    CHECK(t.Create() == 9U);
    CHECK(t.player == 0U);
    CHECK(t.captures == 0U);
}

TEST_CASE("OpenSL ES FD prepare preserves prior loop volume and pending seek") {
    FdPlayerFixture t;
    REQUIRE(t.Create() == 0U);
    t.Realize();
    REQUIRE(t.Call(t.seek, 1, {1, 0, 0xffffffffU}) == 0U);
    REQUIRE(t.Call(t.volume, 3, {1}) == 0U);
    REQUIRE(t.Call(t.seek, 0, {100, 1}) == 0U);
    REQUIRE(t.Call(t.play, 4, {0x60000001U, 77}) == 0U);
    REQUIRE(t.Call(t.play, 5, {1}) == 0U);
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    t.WaitPrepared();
    CHECK(t.Value(t.play, 3) == 100U);
    const auto muted = t.Pump(48000);
    CHECK(std::all_of(muted.begin(), muted.end(), [](auto sample) { return sample == 0; }));
    CHECK(t.Value(t.play, 1) == 3U);
    CHECK(t.callbacks.empty());
    CHECK(t.Call(t.volume, 3, {0}) == 0U);
    const auto pcm = t.Pump();
    CHECK(std::any_of(pcm.begin(), pcm.end(), [](auto sample) { return sample != 0; }));
}

TEST_CASE("OpenSL ES FD shares the existing encoded music voice budget") {
    FdPlayerFixture t;
    std::string error;
    auto source = ogplay::runtime::CaptureDescriptorAudioSource(&t.vfs, t.fd, 37, t.encoded_size, error);
    REQUIRE(source);
    for (std::size_t i = 0; i < ogplay::audio::EncodedMusicMixer::kMaximumVoices; ++i) {
        const auto player = t.music.Create();
        REQUIRE(t.music.SetSource(player, source));
        REQUIRE(t.music.Prepare(player));
        REQUIRE(t.music.Start(player) == ogplay::audio::EncodedMusicMixer::StartStatus::started);
        t.music.Pause(player);
    }
    REQUIRE(t.Create() == 0U);
    t.Realize();
    REQUIRE(t.Call(t.play, 0, {3}) == 0U);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (t.f.ledger.Unimplemented().empty() && std::chrono::steady_clock::now() < deadline) {
        t.Pump(0);
        std::this_thread::yield();
    }
    CHECK_FALSE(t.f.ledger.Unimplemented().empty());
    const auto pcm = t.Pump();
    CHECK(std::all_of(pcm.begin(), pcm.end(), [](auto sample) { return sample == 0; }));
    CHECK(t.music.Stats().peak_reserved_voices == 32U);
}

TEST_CASE("OpenSL PCM device derives source-rate prefetch depth and rejects missing configuration") {
    using ogplay::runtime::OpenSlesPcmDevice;
    const OpenSlesPcmDevice device{1024U, 48000U};
    CHECK(device.PrefetchFrames(48000U) == 2048U);
    CHECK(device.PrefetchFrames(44100U) == 1881U);
    CHECK(device.PrefetchFrames(22050U) == 940U);
    CHECK(OpenSlesPcmDevice{512U, 44100U}.PrefetchFrames(44100U) == 1024U);
    CHECK_THROWS(static_cast<void>(OpenSlesPcmDevice{}.PrefetchFrames(48000U)));
    CHECK_THROWS(static_cast<void>(device.PrefetchFrames(0U)));
}
