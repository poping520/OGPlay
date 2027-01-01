#include "ogplay/hal/native_window.h"
#include "runtime/storage/obb/obb_mount_manager.h"
#include "runtime/integration/opensles_callback_queue.h"
#include "ogplay/runtime/common/guest_address_layout.h"
#include "ogplay/runtime/common/guest_resource_limits.h"
#include "ogplay/runtime/common/guest_inotify_limits.h"
#include "ogplay/runtime/integration/java_payload_provider.h"
#include "ogplay/runtime/integration/android_guest_call_session.h"
#include "ogplay/runtime/integration/dexvm_android.h"
#include "ogplay/hal/host_network.h"

#include <algorithm>
#include <system_error>
#include <array>
#include <bit>
#include <map>
#include "ogplay/base/byte_order.h"
#include <condition_variable>
#include <charconv>
#include <cstddef>
#include <deque>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>

#include "ogplay/audio/encoded_music.h"
#include "ogplay/audio/java_sound_pool.h"
#include "ogplay/audio/pcm_mix.h"
#include "ogplay/cpu/guest_backend.h"
#include "ogplay/cpu/execution_budget.h"
#include "ogplay/hal/clock.h"
#include "ogplay/hal/host_environment.h"
#include "ogplay/runtime/bionic/bionic_profile.h"
#include "ogplay/runtime/bionic/bionic_tls.h"
#include "ogplay/runtime/debug/stall_diagnostics.h"
#include "ogplay/runtime/execution/guest_clone_thread_runtime.h"
#include "ogplay/runtime/execution/guest_lifecycle.h"
#include "ogplay/runtime/dexvm/guest_memory.h"
#include "ogplay/runtime/integration/api19_guest_process.h"
#include "ogplay/runtime/jni_guest/jni_guest_abi.h"
#include "ogplay/runtime/jni_guest/jni_guest_bindings.h"
#include "ogplay/runtime/jni_guest/jni_guest_library_lifecycle.h"
#include "ogplay/runtime/jni_guest/jni_guest_static_calls.h"
#include "ogplay/runtime/jni_guest/jni_guest_dispatch.h"
#include "ogplay/runtime/framework/framework_lifecycle.h"
#include "ogplay/runtime/framework/framework_locale.h"
#include "ogplay/runtime/jni/jni_invocation.h"
#include "ogplay/runtime/jni/jni_field_store.h"
#include "ogplay/runtime/jni/jni_java_vm.h"
#include "ogplay/runtime/jni/jni_native_export.h"
#include "ogplay/runtime/jni/jni_native_registry.h"
#include "ogplay/runtime/jni/jni_object.h"
#include "ogplay/runtime/process/virtual_process.h"
#include "ogplay/runtime/syscall/arm_kernel_helpers.h"
#include "ogplay/video/ffmpeg_video_player.h"
#include "runtime/integration/nested_guest_cpu_pool.h"
#include "runtime/integration/api19_linker_view.h"
#include "runtime/boundary/modules/module_catalog.h"
#include "runtime/integration/guest_cpu_environment.h"
#include "runtime/integration/guest_kernel_config.h"
#include "runtime/syscall/guest_path_reader.h"

namespace ogplay::runtime {
namespace {

constexpr std::uint32_t kOpenSlesCallbackAllocationSlot = kDexVmThreadMaximum - 1U;
// One processor per live guest CPU: root, every DexVM native context
// (including the OpenSL callback), clone(2) threads and nested guest calls.
// Inline exclusives scan only up to the processors' high-water mark.
constexpr std::size_t kGuestProcessorMaximum = 512U;

// Linux 3.4 proc_pid_limits: "%-25s %-20s %-20s %-10s\n" header, then one
// line per rlimit with "unlimited" for RLIM_INFINITY.
[[nodiscard]] std::vector<std::byte> ProcLimitsText() {
    std::string text;
    const auto pad = [&text](const std::string_view value, const std::size_t width) {
        text += value;
        if (value.size() < width) text.append(width - value.size(), ' ');
    };
    const auto value_text = [](const std::uint32_t value) {
        return value == kGuestRlimInfinity ? std::string("unlimited") : std::to_string(value);
    };
    pad("Limit", 25);
    text += ' ';
    pad("Soft Limit", 20);
    text += ' ';
    pad("Hard Limit", 20);
    text += ' ';
    pad("Units", 10);
    text += '\n';
    for (const auto& limit : kGuestResourceLimits) {
        pad(limit.name, 25);
        text += ' ';
        pad(value_text(limit.soft), 20);
        text += ' ';
        pad(value_text(limit.hard), 20);
        text += ' ';
        if (!limit.unit.empty()) pad(limit.unit, 10);
        text += '\n';
    }
    const auto bytes = std::as_bytes(std::span{text.data(), text.size()});
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] memory::AddressSpace MakeProcessAddressSpace() {
    memory::AddressSpace space;
    for (const auto& window : guest_layout::kReservedWindows)
        space.ReserveWindow(window);
    return space;
}

[[nodiscard]] std::string IndentDiagnostic(const std::string_view text, const std::string_view indent) {
    std::string result{indent};
    for (const char character : text) {
        result += character;
        if (character == '\n') result += indent;
    }
    return result;
}

struct GuestModuleMapping {
    memory::GuestRange range;
    std::string_view path;
};

std::vector<std::byte> BuildGuestProcMaps(const memory::AddressSpace& space,
                                          std::span<const GuestModuleMapping> modules,
                                          std::span<const GuestFileMapping> files) {
    constexpr std::size_t kMaximumRanges = 8192;
    constexpr std::size_t kMaximumBytes = 1024U * 1024U;
    std::vector<memory::MemoryMappingInfo> mappings;
    try {
        mappings = space.DescribeMappings(kMaximumRanges);
    } catch (const std::length_error&) {
        throw VfsError(27, "guest proc maps range limit exceeded");
    }
    std::string text;
    text.reserve(mappings.size() * 64);
    const auto append_hex = [&](const std::uint64_t value) {
        std::array<char, 16> buffer{};
        const auto end = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, 16).ptr;
        const auto size = static_cast<std::size_t>(end - buffer.data());
        if (size < 8) text.append(8 - size, '0');
        text.append(buffer.data(), size);
    };
    std::size_t line_count = 0;
    const auto append_mapping = [&](std::uint64_t start, std::uint64_t end, memory::PageProtection protection,
                                    std::string_view path, const GuestFileMapping* file = nullptr) {
        if (++line_count > kMaximumRanges || path.size() + 64 > kMaximumBytes - text.size())
            throw VfsError(27, "guest proc maps snapshot limit exceeded");
        append_hex(start);
        text += '-';
        append_hex(end);
        const auto permissions = static_cast<std::uint8_t>(protection);
        text += ' ';
        text += (permissions & 1U) ? 'r' : '-';
        text += (permissions & 2U) ? 'w' : '-';
        text += (permissions & 4U) ? 'x' : '-';
        text += file && file->shared ? 's' : 'p';
        text += ' ';
        append_hex(file ? file->offset + start - file->range.Start().Value() : 0);
        text += ' ';
        if (file) {
            // Linux dev_t encoding, as used by guest stat64.
            const auto hex_device = [&](std::uint64_t value) {
                std::array<char, 16> buffer{};
                const auto last = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, 16).ptr;
                if (last - buffer.data() < 2) text += '0';
                text.append(buffer.data(), last);
            };
            hex_device((file->device >> 8U) & 0xfffU);
            text += ':';
            hex_device((file->device & 0xffU) | ((file->device >> 12U) & 0xfff00U));
            text += ' ';
            text += std::to_string(file->inode);
        } else {
            text += "00:00 0";
        }
        if (!path.empty()) {
            text += ' ';
            for (const auto ch : path) {
                if (ch == '\n')
                    text += "\\012";
                else
                    text += ch;
            }
        }
        text += '\n';
        if (text.size() > kMaximumBytes) throw VfsError(27, "guest proc maps snapshot limit exceeded");
    };
    auto region = modules.begin();
    auto file = files.begin();
    for (const auto& mapping : mappings) {
        std::uint64_t cursor = mapping.range.Start().Value();
        const auto end = mapping.range.EndExclusive();
        while (cursor < end) {
            while (region != modules.end() && region->range.EndExclusive() <= cursor)
                ++region;
            while (file != files.end() && file->range.EndExclusive() <= cursor)
                ++file;
            auto next = end;
            std::string_view path;
            if (region != modules.end()) {
                const auto start = region->range.Start().Value();
                next = std::min(next, cursor < start ? start : region->range.EndExclusive());
                if (cursor >= start) path = region->path;
            }
            const GuestFileMapping* source = nullptr;
            if (file != files.end()) {
                const auto start = file->range.Start().Value();
                next = std::min(next, cursor < start ? start : file->range.EndExclusive());
                if (cursor >= start) {
                    source = &*file;
                    path = file->path;
                }
            }
            append_mapping(cursor, next, mapping.protection, path, source);
            cursor = next;
        }
    }
    const auto bytes = std::as_bytes(std::span{text.data(), text.size()});
    return {bytes.begin(), bytes.end()};
}

void InstallApi19ProcFiles(VirtualFileSystem& filesystem, const GuestMemorySnapshot& facts) {
    const auto meminfo = facts.ProcText();
    std::optional<VfsFileInfo> existing;
    try {
        existing = filesystem.Stat("/proc/meminfo");
    } catch (const VfsError& error) {
        if (error.ErrorNumber() != 2) throw;
    }
    if (existing) {
        if (existing->writable) {
            throw AndroidGuestProcessError("API 19 /proc/meminfo must be read only");
        }
        if (existing->size != meminfo.size())
            throw AndroidGuestProcessError("guest proc memory snapshot conflicts with configured facts");
        const auto fd = filesystem.Open("/proc/meminfo", {.read = true});
        std::vector<std::byte> bytes(meminfo.size());
        std::size_t count{};
        try {
            count = filesystem.Read(fd, bytes);
        } catch (...) {
            filesystem.Close(fd);
            throw;
        }
        filesystem.Close(fd);
        if (count != bytes.size() ||
            !std::equal(bytes.begin(), bytes.end(), std::as_bytes(std::span{meminfo.data(), meminfo.size()}).begin()))
            throw AndroidGuestProcessError("guest proc memory snapshot conflicts with configured facts");
        return;
    }
    filesystem.PutFile("/proc/meminfo", std::as_bytes(std::span{meminfo.data(), meminfo.size()}), false);
}

struct ActiveGuestCall final {
    cpu::Cpu* cpu{};
    std::size_t depth{};
};

thread_local std::unordered_map<const void*, ActiveGuestCall> active_guest_calls;

void WarnUnmappedArmExidx(base::Logger* logger, const std::string_view soname,
                          const loader::Elf32LoadedModule& module) {
    if (logger == nullptr || !module.lifecycle.arm_exidx) return;
    const auto& exidx = *module.lifecycle.arm_exidx;
    const auto start = static_cast<std::uint64_t>(exidx.address.Value());
    const auto end = start + static_cast<std::uint64_t>(exidx.entry_count) * 8U;
    for (const auto& segment : module.image.program_headers) {
        if (segment.type != loader::kElfProgramLoad) continue;
        const auto segment_start = static_cast<std::uint64_t>(segment.virtual_address.Value());
        if (start >= segment_start && end <= segment_start + segment.memory_size) return;
    }
    logger->Write(base::LogLevel::warn, "runtime.native_library", "ARM EXIDX range is outside PT_LOAD memory", {},
                  {{"soname", std::string(soname)},
                   {"exidx_address", base::GuestAddress{exidx.address.Value()}},
                   {"entry_count", static_cast<std::uint64_t>(exidx.entry_count)}},
                  {.mode = base::RateLimitMode::none});
}

[[nodiscard]] std::vector<GuestLifecycleModule>
LifecycleModules(const loader::Elf32LoadedNamespace& loaded, const std::span<const loader::Elf32ModuleInput> inputs) {
    std::vector<GuestLifecycleModule> result;
    result.reserve(loaded.modules.size());
    for (std::size_t index = 0; index < loaded.modules.size(); ++index) {
        result.push_back({index, inputs[index].load_bias, loaded.modules[index].lifecycle});
    }
    return result;
}

class JavaSoundPoolControls final {
public:
    JavaSoundPoolControls(audio::JavaSoundPoolState& state, audio::JavaSoundPoolMixer* mixer)
        : state_(state), mixer_(mixer) {}

    void Destroy() {
        std::scoped_lock lock(mutex_);
        state_.Destroy();
        if (mixer_ != nullptr) mixer_->Destroy();
    }

    void Initialize() {
        std::scoped_lock lock(mutex_);
        state_.Initialize();
    }

    void StopAllSounds() {
        std::scoped_lock lock(mutex_);
        static_cast<void>(state_.StopAllSounds());
        if (mixer_ != nullptr) mixer_->StopAllSounds();
    }

    void StopAll(const audio::JavaSoundPoolKind kind, const std::int32_t except_resource) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(state_.StopAll(kind, except_resource));
        if (mixer_ != nullptr) mixer_->StopAll(kind, except_resource);
    }

    void PauseAll(const audio::JavaSoundPoolKind kind) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(state_.PauseAll(kind));
        if (mixer_ != nullptr) mixer_->PauseAll(kind);
    }

    void ResumeAll(const audio::JavaSoundPoolKind kind) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(state_.ResumeAll(kind));
        if (mixer_ != nullptr) mixer_->ResumeAll(kind);
    }

    [[nodiscard]] bool IsLoaded(const audio::JavaSoundPoolKind kind, const std::int32_t resource) const {
        std::scoped_lock lock(mutex_);
        return state_.IsLoaded(kind, resource);
    }

    void Unload(const audio::JavaSoundPoolKind kind, const std::int32_t resource) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(state_.Unload(kind, resource));
        if (mixer_ != nullptr && !state_.IsLoaded(audio::JavaSoundPoolKind::pool, resource) &&
            !state_.IsLoaded(audio::JavaSoundPoolKind::big, resource)) {
            mixer_->Unload(resource);
        }
    }

    void Load(const audio::JavaSoundPoolKind kind, const std::int32_t resource) {
        std::scoped_lock lock(mutex_);
        static_cast<void>(LoadLocked(kind, resource));
    }

    void Play(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance,
              const float volume, const bool looping = false) {
        std::scoped_lock lock(mutex_);
        if (!state_.IsLoaded(kind, resource)) {
            static_cast<void>(LoadLocked(kind, resource));
        }
        if (!state_.Play(kind, resource, instance, volume, looping)) return;
        if (mixer_ != nullptr && !mixer_->Play(kind, resource, instance, volume, looping)) {
            static_cast<void>(state_.Stop(kind, resource, instance));
        }
    }

    void Pause(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance) {
        std::scoped_lock lock(mutex_);
        if (state_.Pause(kind, resource, instance) && mixer_ != nullptr) {
            mixer_->Pause(kind, resource, instance);
        }
    }

    void Resume(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance) {
        std::scoped_lock lock(mutex_);
        if (state_.Resume(kind, resource, instance) && mixer_ != nullptr) {
            mixer_->Resume(kind, resource, instance);
        }
    }

    void Stop(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance) {
        std::scoped_lock lock(mutex_);
        if (state_.Stop(kind, resource, instance) && mixer_ != nullptr) {
            mixer_->Stop(kind, resource, instance);
        }
    }

    void SetVolume(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance,
                   const float volume) {
        std::scoped_lock lock(mutex_);
        if (state_.SetVolume(kind, resource, instance, volume) && mixer_ != nullptr) {
            mixer_->SetVolume(kind, resource, instance, volume);
        }
    }

    void SetPitch(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance,
                  const float pitch) {
        std::scoped_lock lock(mutex_);
        if (state_.SetPitch(kind, resource, instance, pitch) && mixer_ != nullptr) {
            mixer_->SetPitch(kind, resource, instance, pitch);
        }
    }

    void Reset(const audio::JavaSoundPoolKind kind, const std::int32_t resource, const std::int32_t instance) {
        std::scoped_lock lock(mutex_);
        if (state_.Reset(kind, resource, instance) && mixer_ != nullptr) {
            mixer_->Reset(kind, resource, instance);
        }
    }

private:
    [[nodiscard]] bool LoadLocked(const audio::JavaSoundPoolKind kind, const std::int32_t resource) {
        if (!state_.RequestLoad(kind, resource)) return false;
        if (state_.IsLoaded(kind, resource)) return true;
        if (mixer_ == nullptr || !mixer_->Load(resource)) return false;
        return state_.MarkLoaded(kind, resource);
    }

    audio::JavaSoundPoolState& state_;
    audio::JavaSoundPoolMixer* mixer_{};
    mutable std::mutex mutex_;
};

}  // namespace

void BindAndroidGuestJavaAudioHandlers(JniInvocationEngine& invocations, audio::JavaSoundPoolState& sound_pool,
                                       audio::JavaSoundPoolMixer* mixer) {
    const auto controls = std::make_shared<JavaSoundPoolControls>(sound_pool, mixer);
    invocations.RegisterHandler("audio.destroy_sound_pool", [controls](const JniInvocation&) {
        controls->Destroy();
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.init_sound_pool_array", [controls](const JniInvocation&) {
        controls->Initialize();
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.stop_all_sounds", [controls](const JniInvocation&) {
        controls->StopAllSounds();
        return JniValue{std::monostate{}};
    });
    const auto stop_kind = [&invocations, controls](const char* implementation, const audio::JavaSoundPoolKind kind) {
        invocations.RegisterHandler(implementation, [controls, kind](const JniInvocation& invocation) {
            const auto except_resource = std::get<JniInt>(invocation.arguments[0]);
            controls->StopAll(kind, except_resource);
            return JniValue{std::monostate{}};
        });
    };
    stop_kind("audio.stop_all_pool", audio::JavaSoundPoolKind::pool);
    stop_kind("audio.stop_all_big", audio::JavaSoundPoolKind::big);
    invocations.RegisterHandler("audio.pause_all_big", [controls](const JniInvocation&) {
        controls->PauseAll(audio::JavaSoundPoolKind::big);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.resume_all_big", [controls](const JniInvocation&) {
        controls->ResumeAll(audio::JavaSoundPoolKind::big);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.is_sound_loaded", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        const auto loaded = controls->IsLoaded(audio::JavaSoundPoolKind::pool, resource);
        return JniValue{JniInt{loaded ? 0 : -1}};
    });
    invocations.RegisterHandler("audio.is_sound_loaded_big", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        const auto loaded = controls->IsLoaded(audio::JavaSoundPoolKind::big, resource);
        return JniValue{JniInt{loaded ? 0 : -1}};
    });
    invocations.RegisterHandler("audio.unload_sound", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        controls->Unload(audio::JavaSoundPoolKind::pool, resource);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.unload_sound_big", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        controls->Unload(audio::JavaSoundPoolKind::big, resource);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.play_sound", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        const auto instance = std::get<JniInt>(invocation.arguments[1]);
        const auto volume = std::get<JniFloat>(invocation.arguments[2]);
        controls->Play(audio::JavaSoundPoolKind::pool, resource, instance, volume);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.play_sound_big", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        const auto volume = std::get<JniFloat>(invocation.arguments[1]);
        controls->Play(audio::JavaSoundPoolKind::big, resource, 0, volume);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.play_sound_big_looping", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        const auto volume = std::get<JniFloat>(invocation.arguments[1]);
        const auto looping = std::get<JniBoolean>(invocation.arguments[2]) != 0U;
        controls->Play(audio::JavaSoundPoolKind::big, resource, 0, volume, looping);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.load_sound", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        controls->Load(audio::JavaSoundPoolKind::pool, resource);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.load_sound_big", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        controls->Load(audio::JavaSoundPoolKind::big, resource);
        return JniValue{std::monostate{}};
    });
    const auto bind_voice_pair = [&invocations, controls](const char* pool_implementation,
                                                          const char* big_implementation, const auto operation) {
        invocations.RegisterHandler(pool_implementation, [controls, operation](const JniInvocation& invocation) {
            const auto resource = std::get<JniInt>(invocation.arguments[0]);
            const auto instance = std::get<JniInt>(invocation.arguments[1]);
            (controls.get()->*operation)(audio::JavaSoundPoolKind::pool, resource, instance);
            return JniValue{std::monostate{}};
        });
        invocations.RegisterHandler(big_implementation, [controls, operation](const JniInvocation& invocation) {
            const auto resource = std::get<JniInt>(invocation.arguments[0]);
            (controls.get()->*operation)(audio::JavaSoundPoolKind::big, resource, 0);
            return JniValue{std::monostate{}};
        });
    };
    bind_voice_pair("audio.pause_sound", "audio.pause_sound_big", &JavaSoundPoolControls::Pause);
    bind_voice_pair("audio.resume_sound", "audio.resume_sound_big", &JavaSoundPoolControls::Resume);
    bind_voice_pair("audio.stop_sound", "audio.stop_sound_big", &JavaSoundPoolControls::Stop);
    const auto bind_volume_pair = [&invocations, controls](const char* pool_implementation,
                                                           const char* big_implementation) {
        invocations.RegisterHandler(pool_implementation, [controls](const JniInvocation& invocation) {
            const auto resource = std::get<JniInt>(invocation.arguments[0]);
            const auto instance = std::get<JniInt>(invocation.arguments[1]);
            const auto volume = std::get<JniFloat>(invocation.arguments[2]);
            controls->SetVolume(audio::JavaSoundPoolKind::pool, resource, instance, volume);
            return JniValue{std::monostate{}};
        });
        invocations.RegisterHandler(big_implementation, [controls](const JniInvocation& invocation) {
            const auto resource = std::get<JniInt>(invocation.arguments[0]);
            const auto volume = std::get<JniFloat>(invocation.arguments[1]);
            controls->SetVolume(audio::JavaSoundPoolKind::big, resource, 0, volume);
            return JniValue{std::monostate{}};
        });
    };
    bind_volume_pair("audio.set_volume", "audio.set_volume_big");
    invocations.RegisterHandler("audio.set_pitch", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        const auto instance = std::get<JniInt>(invocation.arguments[1]);
        const auto pitch = std::get<JniFloat>(invocation.arguments[2]);
        controls->SetPitch(audio::JavaSoundPoolKind::pool, resource, instance, pitch);
        return JniValue{std::monostate{}};
    });
    invocations.RegisterHandler("audio.reset_sound", [controls](const JniInvocation& invocation) {
        const auto resource = std::get<JniInt>(invocation.arguments[0]);
        controls->Reset(audio::JavaSoundPoolKind::big, resource, 0);
        return JniValue{std::monostate{}};
    });
}

void BindAndroidGuestJavaDisplayHandlers(JniInvocationEngine& invocations, FrameworkScreenPolicyState& screen_policy) {
    invocations.RegisterHandler("display.change_mode", [&screen_policy](const JniInvocation& invocation) {
        const auto mode = std::get<JniInt>(invocation.arguments[0]);
        screen_policy.SetSleepAllowed(mode == 1);
        return JniValue{std::monostate{}};
    });
}

void AndroidGuestProcessState::RequestExit() noexcept {
    exit_request_count_.fetch_add(1U, std::memory_order_relaxed);
    exit_requested_.store(true, std::memory_order_release);
}

bool AndroidGuestProcessState::ExitRequested() const noexcept {
    return exit_requested_.load(std::memory_order_acquire);
}

std::uint64_t AndroidGuestProcessState::ExitRequestCount() const noexcept {
    return exit_request_count_.load(std::memory_order_relaxed);
}

void BindAndroidGuestJavaProcessHandlers(JniInvocationEngine& invocations, AndroidGuestProcessState& process_state) {
    invocations.RegisterHandler("process.exit", [&process_state](const JniInvocation&) {
        process_state.RequestExit();
        return JniValue{std::monostate{}};
    });
}

void BindAndroidGuestJavaLocaleHandlers(JniInvocationEngine& invocations, const FrameworkLocaleConfig& locale) {
    const auto language = LegacyPhoneLanguageIndex(locale);
    invocations.RegisterHandler("locale.detect_phone_language",
                                [language](const JniInvocation&) { return JniValue{JniInt{language}}; });
}

namespace {

bool ReadBoundaryGuestFile(void* const owner, const std::string_view path, std::vector<std::byte>& output) {
    if (owner == nullptr) return false;
    auto& filesystem = *static_cast<VirtualFileSystem*>(owner);
    try {
        const auto info = filesystem.Stat(path);
        if (info.is_directory || info.size > 4U * 1024U * 1024U) return false;
        const auto descriptor = filesystem.Open(path, {.read = true});
        try {
            output.resize(static_cast<std::size_t>(info.size));
            std::size_t offset{};
            while (offset < output.size()) {
                const auto consumed = filesystem.Read(descriptor, std::span(output).subspan(offset));
                if (consumed == 0U) break;
                offset += consumed;
            }
            output.resize(offset);
            filesystem.Close(descriptor);
            return true;
        } catch (...) {
            filesystem.Close(descriptor);
            throw;
        }
    } catch (...) {
        output.clear();
        return false;
    }
}

struct AndroidGuestProcessStartup final {
    std::uint32_t api{};
    std::string root_module;
    std::span<const loader::Elf32ModuleInput> modules;
    gles::AngleBackend backend;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint64_t maximum_ticks_per_call{};
    std::uint32_t supersample_factor{};
    VirtualFileSystem* filesystem{};
    std::function<void(std::string_view)> progress;
    std::optional<FrameworkDirectAssetImplementations> direct_assets;
    AndroidBoundaryOptions boundary_options;
    audio::JavaSoundPoolMixer::EncodedResourceLoader sound_resource_loader;
    A32GuestCallSliceObserver guest_call_slice_observer;
    AndroidGuestPlatformConfig platform;
    std::size_t application_module_count{};
    GuestProcFacts proc_facts;
    std::shared_ptr<debug::DiagnosticState> diagnostics;
    std::shared_ptr<const GuestProcessEnvironment> initial_environment;
    std::optional<std::thread::id> guest_call_slice_observer_thread;
    std::function<std::uint64_t()> monotonic_nanos{};
    std::function<void(std::chrono::nanoseconds)> native_sleep_observer{};
    GuestMmapLayout mmap_layout{GuestMmapLayout::top_down};
};

[[nodiscard]] AndroidGuestProcessStartup RootlessStartup(const AndroidGuestProcessRequest& request) {
    auto boundary_options = request.boundary_options;
    boundary_options.guest_file_owner = request.filesystem;
    boundary_options.read_guest_file = &ReadBoundaryGuestFile;
    return {request.api,
            "libc.so",
            request.system_modules,
            request.backend,
            request.width,
            request.height,
            request.maximum_ticks_per_call,
            request.supersample_factor,
            request.filesystem,
            request.progress,
            request.direct_assets,
            boundary_options,
            request.sound_resource_loader,
            request.guest_call_slice_observer,
            request.platform,
            0,
            request.proc_facts,
            request.diagnostics,
            request.initial_environment,
            request.guest_call_slice_observer_thread,
            request.monotonic_nanos,
            request.native_sleep_observer,
            request.mmap_layout};
}

[[nodiscard]] AndroidGuestProcessStartup LegacyStartup(const AndroidGuestCallSessionRequest& request) {
    auto boundary_options = request.boundary_options;
    boundary_options.guest_file_owner = request.filesystem;
    boundary_options.read_guest_file = &ReadBoundaryGuestFile;
    return {request.api,
            request.root_module,
            request.modules,
            request.backend,
            request.width,
            request.height,
            request.maximum_ticks_per_call,
            request.supersample_factor,
            request.filesystem,
            request.progress,
            request.direct_assets,
            boundary_options,
            request.sound_resource_loader,
            request.guest_call_slice_observer,
            request.platform,
            1,
            request.proc_facts,
            request.diagnostics,
            {},
            request.guest_call_slice_observer_thread};
}

// The native substrate binds slots before the VM has linked the boot classes.
class ProcessStringBackend final : public JniStringBackend {
public:
    void Bind(JniStringBackend* backend) noexcept { backend_ = backend; }

    std::shared_ptr<void> Lock() const override { return Backend().Lock(); }

    JniObjectIdentity Create(std::span<const JniChar> chars) override { return Backend().Create(chars); }

    bool Contains(JniObjectIdentity string) const override { return backend_ && backend_->Contains(string); }

    JniSize Length(JniObjectIdentity string) const override { return Backend().Length(string); }

    JniSize ModifiedUtf8Length(JniObjectIdentity string) const override { return Backend().ModifiedUtf8Length(string); }

    void ReadRegion(JniObjectIdentity string, JniSize start, JniSize length, const RegionReader& read) const override {
        Backend().ReadRegion(string, start, length, read);
    }

    std::vector<std::uint8_t> ModifiedUtf8Region(JniObjectIdentity string, JniSize start,
                                                 JniSize length) const override {
        return Backend().ModifiedUtf8Region(string, start, length);
    }

    JniStringAccess Acquire(JniObjectIdentity string, JniStringAccessKind kind) override {
        return Backend().Acquire(string, kind);
    }

    bool Release(JniObjectIdentity string, JniStringAccessKind kind) override {
        return Backend().Release(string, kind);
    }

private:
    JniStringBackend& Backend() const {
        if (!backend_) throw JniGuestBindingError("JNI String backend is unavailable before VM startup");
        return *backend_;
    }

    JniStringBackend* backend_{};
};

}  // namespace

class AndroidGuestProcess::Impl final {
public:
    struct DexVmThreadContext final {
        DexVmThreadContext(const std::uint64_t id, const memory::GuestRange info) : thread_id(id), thread_info(info) {}

        std::uint64_t thread_id{};
        std::optional<BionicTlsBlock> tls;
        memory::GuestRange thread_info;
        // Whole pthread-style stack mapping: the lowest page is the PROT_NONE guard.
        std::optional<memory::GuestRange> stack;
        memory::GuestAddress stack_top;
        std::unique_ptr<cpu::GuestCpu> cpu;
        std::recursive_mutex call_mutex;
        bool jni_attached{};
    };

    explicit Impl(const AndroidGuestProcessStartup& request)
        : address_space_(MakeProcessAddressSpace()), cpu_environment_(request.proc_facts.cpu),
          encoded_music_(video::MakeFfmpegAudioDecoder()),
          boundary_(address_space_, request.backend, request.width, request.height, request.supersample_factor,
                    BindProcessCallbacks(request.boundary_options, this)),
          guest_jni_(address_space_), dispatcher_(CreateAndroidArmSyscallDispatcher(ledger_)), jni_dispatcher_(ledger_),
          invocations_(classes_), fields_(classes_), objects_(classes_),
          sound_pool_mixer_(request.sound_resource_loader, video::MakeFfmpegAudioDecoder()), java_vm_(environment_),
          threads_([this] {
              auto result = std::make_unique<cpu::GuestCpu>(memory_bus_, execution_context_);
              ConfigureFastHostCalls(*result);
              return result;
          }),
          nested_guest_cpus_(memory_bus_, execution_context_,
                             [this](cpu::GuestCpu& cpu) { ConfigureFastHostCalls(cpu); }),
          monotonic_nanos_(request.monotonic_nanos), native_sleep_observer_(request.native_sleep_observer),
          mmap_layout_(request.mmap_layout), filesystem_(request.filesystem), logger_(request.boundary_options.logger),
          initial_environment_(request.initial_environment
                                   ? request.initial_environment
                                   : std::make_shared<const GuestProcessEnvironment>(GuestProcessEnvironment::Api19())),
          root_module_(request.root_module), maximum_ticks_(request.maximum_ticks_per_call),
          progress_(request.progress), slice_observer_(request.guest_call_slice_observer),
          slice_observer_thread_(request.guest_call_slice_observer_thread), diagnostics_(request.diagnostics),
          api_(request.api), application_module_count_(request.application_module_count) {
        if (request.api != 19 || request.root_module.empty() || request.modules.empty() || request.width == 0 ||
            request.height == 0 || request.maximum_ticks_per_call == 0 || filesystem_ == nullptr) {
            throw AndroidGuestProcessError("Android guest call session request is incomplete");
        }
        memory_snapshot_ = MakeGuestMemorySnapshot(request.proc_facts);
        InstallApi19ProcFiles(*filesystem_, memory_snapshot_);
        const auto random_reader = [](const std::span<std::byte> bytes) {
            hal::FillSecureRandom(bytes);
            return bytes.size();
        };
        urandom_ = filesystem_->RegisterReadOnlyCharacterDevice("/dev/urandom", 0x109U, random_reader);
        random_ = filesystem_->RegisterReadOnlyCharacterDevice("/dev/random", 0x108U, random_reader);
        zero_ = filesystem_->RegisterCharacterDevice(
            "/dev/zero", 0x105U,
            [](const std::span<std::byte> bytes) {
                std::ranges::fill(bytes, std::byte{0});
                return bytes.size();
            },
            {.discard_writes = true, .zero_page_mapping = true, .seek_returns_zero = true});
        null_ = filesystem_->RegisterCharacterDevice("/dev/null", 0x103U,
                                                     [](std::span<std::byte>) -> std::size_t { return 0; },
                                                     {.discard_writes = true, .seek_returns_zero = true});
        cpu_environment_.Publish(*filesystem_);
        if (const auto& options = request.proc_facts.kernel_config; !options.empty()) {
            auto contents = CompressKernelConfig(options);
            const auto size = contents.size();
            proc_kernel_config_ = filesystem_->RegisterGeneratedReadOnly(
                "/proc/config.gz", size, [contents = std::move(contents)] { return contents; });
        }
        proc_maps_ =
            filesystem_->RegisterGeneratedReadOnly("/proc/self/maps", 1024U * 1024U, [this] { return ProcMaps(); });
        // Linux 3.4 proc_pid_cmdline returns at most one page.
        constexpr std::size_t kCmdlineBytes = kApi19MmapPageSize;
        proc_cmdline_ = filesystem_->RegisterGeneratedReadOnly("/proc/self/cmdline", kCmdlineBytes, [this] {
            auto name = virtual_processes_->ApplicationName();
            if (name.size() >= kCmdlineBytes) name.resize(kCmdlineBytes - 1);
            name += '\0';
            const auto bytes = std::as_bytes(std::span{name.data(), name.size()});
            return std::vector<std::byte>{bytes.begin(), bytes.end()};
        });
        proc_limits_ = filesystem_->RegisterGeneratedReadOnly("/proc/self/limits", kApi19MmapPageSize,
                                                              [] { return ProcLimitsText(); });
        for (const auto& limit : kGuestInotifyLimits) {
            proc_inotify_.push_back(filesystem_->RegisterGeneratedReadOnly(
                "/proc/sys/fs/inotify/" + std::string(limit.name), 32, [value = limit.value] {
                    const auto text = std::to_string(value) + "\n";
                    const auto bytes = std::as_bytes(std::span{text.data(), text.size()});
                    return std::vector<std::byte>(bytes.begin(), bytes.end());
                }));
        }
        const auto proc_pid = "/proc/" + std::to_string(kGuestProcessId);
        if (filesystem_->CanonicalPath(proc_pid) != "/proc/self") filesystem_->AddPathAlias(proc_pid, "/proc/self");
        BindAndroidGuestJavaAudioHandlers(invocations_, sound_pool_,
                                          sound_pool_mixer_.Enabled() ? &sound_pool_mixer_ : nullptr);
        BindAndroidGuestJavaMediaHandlers(invocations_, environment_, strings_, arrays_, movie_state_, media_state_,
                                          request.sound_resource_loader);
        BindAndroidGuestJavaDisplayHandlers(invocations_, screen_policy_);
        BindAndroidGuestJavaProcessHandlers(invocations_, process_state_);
        BindAndroidGuestJavaLocaleHandlers(invocations_, {});
        BindAndroidGuestJavaPlatformHandlers(invocations_, environment_, strings_, arrays_, platform_state_,
                                             request.platform);
        if (request.direct_assets.has_value()) {
            direct_assets_ =
                std::make_unique<FrameworkDirectAssetHle>(invocations_, environment_, strings_, arrays_, *filesystem_);
            direct_assets_->Install(*request.direct_assets);
        }
        const auto& profile = SelectBionicProfile(request.api);
        Progress("mapping-boundaries");
        MapArmKernelHelpers(address_space_);
        boundary_.MapThunks();
        ReserveOpenSlesCallbackMemory();
        loaded_ = loader::LoadElf32ModuleNamespace(
            request.root_module, request.modules, address_space_,
            [&profile, this](const std::string_view root, const std::span<const loader::Elf32LinkModule> guest) {
                auto symbols = BuildBionicLinkNamespace(profile, root, guest, boundary_.Symbols());
                cpu_environment_.BindSysconf(symbols, address_space_);
                return symbols;
            });
        for (const auto& module : loaded_.link_namespace.modules)
            if (!module.load_ranges.empty()) module_paths_.emplace(module.name, "/system/lib/" + module.name);
        Progress("modules-loaded");

        process_memory_ = InitializeApi19GuestProcess(address_space_, memory_bus_, loaded_.link_namespace,
                                                      {kRootThreadId, "ogplay-profile", initial_environment_.get()});
        filesystem_->ObservePipeReadiness(looper_event_);
        lifecycle_.SetExitEvent(looper_event_);
        lifecycle_.SetInitialComm(kGuestApplicationName);
        lifecycle_.Register(kRootThreadId, process_memory_.thread_pointer);
        direct_memory_access_ = {
            [this](const std::uint32_t size) {
                if (size == 0U) return memory::GuestAddress{};
                const auto page = address_space_.PageSize();
                const auto mapped = (static_cast<std::uint64_t>(size) + page - 1U) & ~(page - 1U);
                std::scoped_lock lock(temporary_mutex_);
                const auto reusable = std::ranges::find_if(
                    temporary_free_, [mapped](const memory::GuestRange& range) { return range.Size() >= mapped; });
                if (reusable != temporary_free_.end()) {
                    const auto address = reusable->Start();
                    const auto remaining = reusable->Size() - mapped;
                    temporary_free_.erase(reusable);
                    if (remaining != 0U) {
                        temporary_free_.emplace_back(address.Add(mapped), remaining);
                    }
                    address_space_.Map({address, mapped}, memory::PageProtection::read | memory::PageProtection::write);
                    return address;
                }
                if (temporary_cursor_ + mapped > kTemporaryArenaEnd) throw std::bad_alloc{};
                const auto address = memory::GuestAddress(temporary_cursor_);
                address_space_.Map({address, mapped}, memory::PageProtection::read | memory::PageProtection::write);
                temporary_cursor_ += static_cast<std::uint32_t>(mapped);
                return address;
            },
            [this](const memory::GuestAddress address, const std::uint32_t size) {
                if (size == 0U) return;
                const auto page = address_space_.PageSize();
                const auto mapped = (static_cast<std::uint64_t>(size) + page - 1U) & ~(page - 1U);
                std::scoped_lock lock(temporary_mutex_);
                address_space_.Unmap({address, mapped});
                temporary_free_.emplace_back(address, mapped);
                std::ranges::sort(temporary_free_, {},
                                  [](const memory::GuestRange& range) { return range.Start().Value(); });
                std::vector<memory::GuestRange> merged;
                for (const auto& range : temporary_free_) {
                    if (!merged.empty() && merged.back().EndExclusive() == range.Start().Value()) {
                        const auto start = merged.back().Start();
                        const auto combined = merged.back().Size() + range.Size();
                        merged.pop_back();
                        merged.emplace_back(start, combined);
                    } else {
                        merged.push_back(range);
                    }
                }
                temporary_free_ = std::move(merged);
            },
            [this](const memory::GuestAddress address, const std::uint32_t size) {
                if (size == 0U) return address.IsNull();
                try {
                    const memory::GuestRange range(address, size);
                    address_space_.Validate(range, memory::AccessType::read);
                    address_space_.Validate(range, memory::AccessType::write);
                    return true;
                } catch (const std::exception&) {
                    return false;
                }
            },
            [this](const memory::GuestAddress address, const std::span<std::byte> out) {
                address_space_.Read(address, out);
            },
            [this](const memory::GuestAddress address, const std::span<const std::byte> in) {
                address_space_.Write(address, in);
            },
            [this](memory::GuestAddress address, std::uint32_t size, bool write) {
                return address_space_.ResolveNativeRange({address, size},
                                                         write ? memory::AccessType::write : memory::AccessType::read);
            }};
        guest_memory_.SetAccess(direct_memory_access_);
        net::GuestNetworkConfig network{.mode = request.platform.network_mode,
                                        .pid = static_cast<std::int32_t>(dispatcher_.identity.process_id),
                                        .uid = dispatcher_.identity.user_id,
                                        .gid = dispatcher_.identity.user_id,
                                        .logger = request.boundary_options.logger};
        if (network.mode == net::NetworkMode::online) {
            if (request.platform.host_network == nullptr) host_network_ = hal::CreateSystemHostNetwork();
            network.host =
                request.platform.host_network != nullptr ? request.platform.host_network : host_network_.get();
        }
        network_ = std::make_unique<net::GuestNetworkStack>(*filesystem_, network);
        wall_epoch_millis_ = request.platform.wall_epoch_millis;
        BindSyscalls();
        if (diagnostics_) {
            diagnostics_->SetFutexProvider([this] { return futex_table_.TrySnapshot(); });
        }
        guest_heap_.free = [this](const std::uint64_t thread_id, const memory::GuestAddress pointer) {
            const auto free = FindLibraryExport("libc.so", "free");
            if (!free) throw AndroidGuestProcessError("guest libc.so free export is absent");
            A32GuestCallFrame frame{*free, {}, {}};
            frame.thread_id = thread_id;
            frame.registers[0] = pointer.Value();
            static_cast<void>(Invoke(frame));
        };
        JniGuestBindingContext jni_bindings{environment_,   classes_,  invocations_,     fields_,
                                            strings_,       arrays_,   java_vm_,         objects_,
                                            address_space_, &natives_, &direct_buffers_, &guest_heap_};
        jni_bindings.string_observer = [this](const JniGuestCallFrame& frame, const std::size_t bytes,
                                              const std::size_t units) {
            if (!logger_ || bytes < 1024U) return;
            logger_->Write(base::LogLevel::info, "guest.jni_string", "long modified UTF-8 input accepted",
                           {.guest_thread = frame.thread_id},
                           {{"pointer", base::GuestAddress{frame.registers[1]}},
                            {"encoded_bytes", static_cast<std::uint64_t>(bytes)},
                            {"utf16_units", static_cast<std::uint64_t>(units)},
                            {"lr", base::GuestAddress{frame.link_register}}});
        };
        jni_bindings.logger = logger_;
        BindJniGuestSlots(jni_dispatcher_, jni_bindings);
        jni_dispatcher_.Seal();
        const auto attached = java_vm_.AttachCurrentThread(kRootThreadId, kJniVersion1_6);
        if (attached.status != JniStatus::ok) {
            throw AndroidGuestProcessError("Android guest root JNI thread attachment failed");
        }
        InstallAndroidGuestFrameworkPlatform(classes_);
        Progress("process-memory-ready");

        clone_runtime_ = std::make_unique<GuestCloneThreadRuntime>(
            threads_, dispatcher_, lifecycle_, address_space_, memory_bus_, futex_table_, 2, 100000,
            [this](cpu::Cpu& cpu, const cpu::RunResult& stopped) { return HandleBoundary(cpu, stopped); }, diagnostics_,
            [this] { BeginTeardown(); }, [this] { return !cleanup_requested_.load(std::memory_order_acquire); },
            module_locator_, [this](std::uint64_t tid) noexcept { boundary_.OnEglThreadExit(tid); });
        root_cpu_ = std::make_unique<cpu::GuestCpu>(memory_bus_, execution_context_);
        ConfigureFastHostCalls(*root_cpu_);
        cpu::A32State root_state;
        root_state.SetThreadId(kRootThreadId);
        root_state.SetThreadPointer(process_memory_.thread_pointer);
        root_cpu_->SetState(root_state);

        lifecycle_modules_ = LifecycleModules(loaded_, request.modules);
        for (std::size_t index = 0; index < loaded_.modules.size(); ++index) {
            WarnUnmappedArmExidx(logger_, request.modules[index].name, loaded_.modules[index]);
        }
        for (const auto module_index : loaded_.link_namespace.load_order) {
            if (module_index < loaded_.modules.size()) {
                guest_load_order_.push_back(module_index);
            }
        }
        const auto initialization = BuildGuestInitializationPlan(lifecycle_modules_, guest_load_order_);
        ExecuteGuestLifecycle(initialization, [this](const GuestLifecycleCall& call) {
            static_cast<void>(Invoke({call.address, {}, {}}));
        });
        constructors_started_.insert(guest_load_order_.begin(), guest_load_order_.end());
        running_ = true;
        Progress("guest-initializers-complete");
        StartOpenSlesCallbackThread();
    }

    ~Impl() {
        if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->ShutdownTimers();
        proc_inotify_.clear();
        proc_limits_.reset();
        proc_cmdline_.reset();
        proc_maps_.reset();
        if (diagnostics_) diagnostics_->SetFutexProvider({});
        if (running_) {
            try {
                Stop();
            } catch (const std::exception&) {
            }
        }
        // Command threads may still write to the guest stdout endpoint.
        virtual_processes_.reset();
    }

    VirtualProcessKernel& VirtualProcesses() noexcept { return *virtual_processes_; }

    GuestThreadLifecycle& ThreadState() noexcept { return lifecycle_; }

    void PublishSystemProperties(const std::span<const std::pair<std::string, std::string>> properties) {
        if (process_memory_.property_area.Value() == 0U) return;  // no native process image
        PublishApi19SystemProperties(address_space_, memory_bus_, process_memory_.property_area, properties,
                                     kRootThreadId);
    }

    void RethrowAsyncFailure() {
        if (clone_runtime_) clone_runtime_->RethrowFailure();
        if (std::this_thread::get_id() != open_sles_callback_thread_.get_id()) {
            RethrowOpenSlesCallbackFailure();
        }
    }

    void RecordNativeFault(const A32GuestCallFrame& frame, const std::uint64_t guest_thread,
                           const A32GuestCallFault& fault) noexcept {
        // Only the first catch owns the buffer. Nested/parallel faults never
        // write it; readers only access it after the separate release publish.
        // A parallel loser waits for that publish so that no call is admitted
        // after its own fault has unwound; the owner only copies memory here.
        if (native_fault_claimed_.test_and_set(std::memory_order_relaxed)) {
            while (!native_state_faulted_.load(std::memory_order_acquire))
                std::this_thread::yield();
            return;
        }
        constexpr std::string_view truncated = "\n[truncated]";
        const auto limit = native_fault_record_.size() - truncated.size();
        bool overflow = false;
        const auto append = [&](const std::string_view text) {
            const auto count = std::min(text.size(), limit - native_fault_record_size_);
            std::copy_n(text.data(), count, native_fault_record_.data() + native_fault_record_size_);
            native_fault_record_size_ += count;
            overflow |= count != text.size();
        };
        std::array<char, 20> thread_text{};
        const auto thread_end =
            std::to_chars(thread_text.data(), thread_text.data() + thread_text.size(), guest_thread).ptr;
        append("first native fault:\n  guest_thread=");
        append({thread_text.data(), static_cast<std::size_t>(thread_end - thread_text.data())});
        if (!frame.native_class.empty()) {
            append("\n  class=");
            append(frame.native_class);
        }
        if (!frame.native_method.empty()) {
            append("\n  method=");
            append(frame.native_method);
        }
        if (!frame.native_descriptor.empty()) {
            append("\n  descriptor=");
            append(frame.native_descriptor);
        }
        append("\n  cause:");
        for (std::string_view cause{fault.what()};;) {
            const auto end = cause.find('\n');
            append("\n    ");
            append(cause.substr(0, end));
            if (end == std::string_view::npos) break;
            cause.remove_prefix(end + 1U);
        }
        if (overflow) {
            std::copy(truncated.begin(), truncated.end(), native_fault_record_.data() + native_fault_record_size_);
            native_fault_record_size_ += truncated.size();
        }
        native_state_faulted_.store(true, std::memory_order_release);
        // Logging may allocate or call a throwing sink; neither may replace the
        // CPU fault or prevent publication of its immutable diagnostic record.
        if (logger_) {
            try {
                logger_->Write(base::LogLevel::error, "runtime.native_fault", "first guest native CPU fault",
                               {.guest_thread = guest_thread},
                               {{"fault", std::string(native_fault_record_.data(), native_fault_record_size_)}});
            } catch (...) {
            }
        }
    }

    A32GuestCallResult Invoke(const A32GuestCallFrame& frame) {
        RethrowAsyncFailure();
        if (native_state_faulted_.load(std::memory_order_acquire))
            throw AndroidGuestProcessError(
                "guest native state is unsafe after a CPU fault\n" +
                IndentDiagnostic({native_fault_record_.data(), native_fault_record_size_}, "  "));
        const bool cleanup = std::this_thread::get_id() == owner_thread_ && cleanup_depth_ != 0U;
        auto admitted_frame = frame;
        if (cleanup) {
            CheckCleanupDeadline();
            if (frame.thread_id != kRootThreadId || NativeExitCode())
                throw AndroidGuestProcessError("teardown cleanup requires a live root thread");
            admitted_frame.renewable_native_frame = false;
            if (cleanup_ticks_remaining_ == 0U) throw A32GuestCallError("teardown cleanup tick budget exhausted");
        } else if (frame.renewable_native_frame && teardown_requested_.load(std::memory_order_acquire)) {
            throw A32GuestCallCancelled(frame.thread_id);
        }
        if (!root_cpu_) {
            throw AndroidGuestProcessError("Android guest call session has no root CPU");
        }
        cpu::Cpu* target{};
        auto guest_thread = frame.thread_id;
        memory::GuestAddress stack_top;
        std::shared_ptr<DexVmThreadContext> dexvm_context;
        std::unique_lock<std::recursive_mutex> call_lock;
        const auto active = active_guest_calls.find(this);
        if (active != active_guest_calls.end()) {
            const auto caller = active->second.cpu->GetState();
            guest_thread = caller.ThreadId();
            const auto caller_sp = caller.Register(cpu::CoreRegister::sp) & ~UINT32_C(7);
            if (caller_sp == 0U) {
                throw AndroidGuestProcessError("nested Android guest call has no aligned caller stack");
            }
            stack_top = memory::GuestAddress{caller_sp};
            cpu::A32State nested_state;
            nested_state.SetThreadId(caller.ThreadId());
            nested_state.SetThreadPointer(caller.ThreadPointer());
            target = &nested_guest_cpus_.Acquire(caller.ThreadId(), active->second.depth, nested_state);
        } else if (frame.thread_id == kRootThreadId) {
            call_lock = std::unique_lock<std::recursive_mutex>(guest_call_mutex_);
            target = root_cpu_.get();
            stack_top = process_memory_.stack_top;
        } else {
            {
                const std::scoped_lock lock(dexvm_threads_mutex_);
                const auto found = dexvm_threads_.find(frame.thread_id);
                if (found == dexvm_threads_.end()) {
                    throw AndroidGuestProcessError("Android guest call thread context is not prepared");
                }
                dexvm_context = found->second;
            }
            call_lock = std::unique_lock<std::recursive_mutex>(dexvm_context->call_mutex);
            target = dexvm_context->cpu.get();
            stack_top = dexvm_context->stack_top;
        }
        const auto previous = active == active_guest_calls.end() ? ActiveGuestCall{} : active->second;
        // A fast host call continues inside Cpu::Run and cannot report its
        // progress category, so renewable frames keep watchdog-renewing
        // exports on the slow consumer and take every other call fast.
        // Cleanup charges each slice against its budget and stays slow.
        if (cleanup)
            target->SetHostCallHook({});
        else if (frame.renewable_native_frame)
            ConfigureFastHostCalls(*target, true);
        active_guest_calls[this] = {target, active == active_guest_calls.end() ? 0U : active->second.depth + 1U};
        const auto execution =
            diagnostics_ ? diagnostics_->EnterExecution(target->GetState().ThreadId(), frame.context_token,
                                                        "guest_call", "InvokeA32GuestCall", frame.target.Value())
                         : 0U;

        struct DiagnosticScope final {
            std::shared_ptr<debug::DiagnosticState> state;
            std::uint64_t id{};

            ~DiagnosticScope() {
                if (state && id != 0U) state->LeaveExecution(id);
            }
        } diagnostic_scope{diagnostics_, execution};

        try {
            std::uint64_t charged{};
            const auto charge = [this, cleanup, &charged](const std::uint64_t consumed) {
                if (!cleanup) return;
                CheckCleanupDeadline();
                const auto delta = consumed - charged;
                charged = consumed;
                if (delta > cleanup_ticks_remaining_) {
                    cleanup_ticks_remaining_ = 0U;
                    throw A32GuestCallError("teardown cleanup tick budget exhausted");
                }
                cleanup_ticks_remaining_ -= delta;
            };
            A32GuestCallSliceObserver observer = [this, target, execution, &charge](const std::uint64_t consumed) {
                hal::ServiceThreadWindowMaintenance();
                if (diagnostics_ && execution != 0U) {
                    diagnostics_->UpdateExecution(execution, target->GetState().Register(cpu::CoreRegister::pc));
                }
                charge(consumed);
                if (clone_runtime_) clone_runtime_->RethrowFailure();
                if (ObservesCurrentThread()) slice_observer_(consumed);
            };
            if (admitted_frame.renewable_native_frame) {
                observer = [this, target, execution, &frame](const std::uint64_t consumed) {
                    hal::ServiceThreadWindowMaintenance();
                    if (diagnostics_ && execution != 0U) {
                        diagnostics_->UpdateExecution(execution, target->GetState().Register(cpu::CoreRegister::pc));
                    }
                    if (teardown_requested_.load(std::memory_order_acquire)) {
                        throw A32GuestCallCancelled(frame.thread_id);
                    }
                    if (clone_runtime_) clone_runtime_->RethrowFailure();
                    if (ObservesCurrentThread()) slice_observer_(consumed);
                };
            }
            auto result = InvokeA32GuestCall(
                *target, dispatcher_, lifecycle_, address_space_, admitted_frame, stack_top,
                process_memory_.return_trap, cleanup ? cleanup_ticks_remaining_ : maximum_ticks_,
                [this](cpu::Cpu& cpu, const cpu::RunResult& stopped) { return HandleBoundary(cpu, stopped); }, observer,
                module_locator_);
            charge(result.ticks_consumed);
            if (frame.renewable_native_frame || cleanup) ConfigureFastHostCalls(*target);
            if (previous.cpu != nullptr)
                active_guest_calls[this] = previous;
            else
                active_guest_calls.erase(this);
            return result;
        } catch (...) {
            try {
                throw;
            } catch (const A32GuestCallFault& fault) {
                RecordNativeFault(frame, guest_thread, fault);
            } catch (...) {
            }
            if (frame.renewable_native_frame || cleanup) ConfigureFastHostCalls(*target);
            if (previous.cpu != nullptr)
                active_guest_calls[this] = previous;
            else
                active_guest_calls.erase(this);
            if (NativeExitCode()) process_state_.RequestExit();
            if (clone_runtime_) clone_runtime_->RethrowFailure();
            throw;
        }
    }

    [[nodiscard]] bool AnySignalPending() const noexcept {
        const auto& runtime = dispatcher_.signal_binding->runtime;
        return runtime && runtime->AnyPending();
    }

    [[nodiscard]] bool SignalDeliverable(const std::uint64_t thread_id) const {
        const auto& runtime = dispatcher_.signal_binding->runtime;
        return runtime && !teardown_requested_.load(std::memory_order_acquire) &&
               !native_state_faulted_.load(std::memory_order_acquire) && runtime->Deliverable(thread_id);
    }

    // An empty guest call: pending handlers run before its first instruction.
    void DeliverSignals(const std::uint64_t thread_id, const std::uint64_t context_token) {
        A32GuestCallFrame frame;
        frame.target = process_memory_.return_trap;
        frame.thread_id = thread_id;
        frame.context_token = context_token;
        frame.renewable_native_frame = true;
        std::array<std::uint32_t, 8> callee_saved{};  // r4-r11
        if (const auto active = active_guest_calls.find(this); active != active_guest_calls.end()) {
            // Collectors that stop threads by signal scan guest stacks. Device JNI
            // frames spill the caller's callee-saved registers there.
            const auto caller = active->second.cpu->GetState();
            for (std::size_t index = 0; index < callee_saved.size(); ++index)
                callee_saved[index] = caller.Register(static_cast<cpu::CoreRegister>(index + 4U));
            frame.stack_words = callee_saved;
        }
        static_cast<void>(Invoke(frame));
    }

    void SetSignalObserver(std::function<void()> observer) {
        if (dispatcher_.signal_binding->runtime)
            dispatcher_.signal_binding->runtime->SetSendObserver(
                [event = looper_event_, observer = std::move(observer)] {
                    event->Notify();
                    if (observer) observer();
                });
    }

    void SetLooperDeadline(std::function<std::uint64_t(std::uint64_t)> deadline) {
        std::scoped_lock lock(deadline_mutex_);
        looper_deadline_ = std::move(deadline);
    }

    void PrepareDexVmThread(const std::uint64_t thread_id, const std::uint32_t allocation_slot,
                            const bool attach_jni = true) {
        if (cleanup_requested_.load(std::memory_order_acquire))
            throw AndroidGuestProcessError("new guest thread rejected during teardown");
        constexpr std::uint64_t kBionicPthreadMutexMaximumTid = 0xffffU;
        if (thread_id == 0U || thread_id == kRootThreadId || thread_id > kBionicPthreadMutexMaximumTid ||
            allocation_slot >= kDexVmThreadMaximum) {
            throw AndroidGuestProcessError("DexVM guest thread context request is outside its pool");
        }
        if (allocation_slot == kOpenSlesCallbackAllocationSlot && thread_id != kOpenSlesCallbackThreadId) {
            throw AndroidGuestProcessError("DexVM guest thread requested the reserved OpenSL callback slot");
        }
        const std::scoped_lock contexts_lock(dexvm_threads_mutex_);
        if (dexvm_threads_.contains(thread_id)) return;

        const auto page_size = address_space_.PageSize();
        const auto open_sles_callback = thread_id == kOpenSlesCallbackThreadId;
        const memory::GuestAddress tls_address{
            open_sles_callback ? kOpenSlesCallbackTls
                               : kDexVmTlsBase + allocation_slot * static_cast<std::uint32_t>(2U * page_size)};
        const memory::GuestAddress thread_info_address{open_sles_callback ? kOpenSlesCallbackThreadInfo
                                                                          : tls_address.Value() +
                                                                                static_cast<std::uint32_t>(page_size)};
        auto context =
            std::make_shared<DexVmThreadContext>(thread_id, memory::GuestRange{thread_info_address, page_size});
        bool info_mapped{};
        bool lifecycle_registered{};
        bool jni_attached{};
        std::optional<memory::GuestRange> mapping;
        try {
            const auto rw = memory::PageProtection::read | memory::PageProtection::write;
            mapping = context->thread_info;
            address_space_.Map(context->thread_info, rw);
            info_mapped = true;
            mapping = memory::GuestRange{tls_address, page_size};
            context->tls =
                CreateBionicTlsBlock(address_space_, tls_address, thread_info_address, kApi19GuestPreinitAddress);
            // Like bionic pthread_create, worker stacks are anonymous mmap-area mappings
            // with a bottom guard page; only the OpenSL callback keeps its fixed stack.
            if (open_sles_callback) {
                mapping = memory::GuestRange{memory::GuestAddress{kOpenSlesCallbackStack}, kDexVmStackSize};
                address_space_.Map(*mapping, rw);
                context->stack = mapping;
            } else {
                context->stack = PlaceGuestMmap(mmap_layout_, [&](const memory::GuestRange& bounds,
                                                                  const memory::MapPlacement placement) {
                    mapping = bounds;
                    return memory::GuestRange{address_space_.MapAnywhere(bounds, kDexVmStackSize, rw, {}, placement),
                                              kDexVmStackSize};
                });
            }
            mapping = context->stack;
            address_space_.Protect({context->stack->Start(), page_size}, memory::PageProtection::none);
            mapping.reset();
            const auto stack_address = context->stack->Start();
            context->stack_top = stack_address.Add(kDexVmStackSize - 64U);

            const auto tid32 = static_cast<std::uint32_t>(thread_id);
            memory_bus_.Write32(thread_info_address.Add(12), stack_address.Value(), thread_id);
            memory_bus_.Write32(thread_info_address.Add(16), kDexVmStackSize, thread_id);
            memory_bus_.Write32(thread_info_address.Add(20), static_cast<std::uint32_t>(page_size), thread_id);
            memory_bus_.Write32(thread_info_address.Add(32), tid32, thread_id);
            memory_bus_.Write32(thread_info_address.Add(60), tls_address.Value(), thread_id);
            if (IsGuestThreadLive(thread_id))
                lifecycle_.SetThreadPointer(thread_id, context->tls->thread_pointer);
            else
                lifecycle_.Register(thread_id, context->tls->thread_pointer);
            lifecycle_registered = true;
            if (attach_jni) {
                const auto attached = java_vm_.AttachCurrentThread(thread_id, kJniVersion1_6);
                if (attached.status != JniStatus::ok) {
                    throw AndroidGuestProcessError("DexVM guest thread JNI attachment failed");
                }
                jni_attached = true;
                context->jni_attached = true;
            }
            context->cpu = std::make_unique<cpu::GuestCpu>(memory_bus_, execution_context_);
            ConfigureFastHostCalls(*context->cpu);
            cpu::A32State state;
            state.SetThreadId(thread_id);
            state.SetThreadPointer(context->tls->thread_pointer);
            context->cpu->SetState(state);
            dexvm_threads_.emplace(thread_id, std::move(context));
        } catch (...) {
            if (jni_attached) {
                static_cast<void>(java_vm_.DetachCurrentThread(thread_id));
            }
            if (lifecycle_registered) {
                lifecycle_.RequestExit(thread_id, 0);
                static_cast<void>(lifecycle_.CompleteExit(thread_id));
                static_cast<void>(lifecycle_.Reap(thread_id));
                if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->Retire(thread_id);
            }
            if (context->stack) address_space_.Unmap(*context->stack);
            if (context->tls.has_value()) {
                DestroyBionicTlsBlock(address_space_, *context->tls);
            }
            if (info_mapped) address_space_.Unmap(context->thread_info);
            if (mapping) {
                try {
                    throw;
                } catch (const std::exception& error) {
                    const auto hex = [](std::uint64_t value) {
                        std::array<char, 16> bytes{};
                        const auto end = std::to_chars(bytes.data(), bytes.data() + bytes.size(), value, 16).ptr;
                        return "0x" + std::string(bytes.data(), end);
                    };
                    throw AndroidGuestProcessError(
                        "DexVM guest thread mapping failed: guest_thread=" + std::to_string(thread_id) +
                        " slot=" + std::to_string(allocation_slot) + " range=[" + hex(mapping->Start().Value()) + ", " +
                        hex(mapping->EndExclusive()) + ") cause: " + error.what());
                }
            }
            throw;
        }
    }

    memory::GuestAddress PrepareThreadLooper(std::uint64_t tid) { return boundary_.PrepareThreadLooper(tid); }

    void PollThreadLooper(std::uint64_t tid, const AndroidLooperPollDelay& poll_delay) {
        boundary_.PollThreadLooper(tid, poll_delay);
    }

    void WakeThreadLooper(std::uint64_t tid) { boundary_.WakeThreadLooper(tid); }

    void NotifyLooperPollers() { boundary_.NotifyLooperPollers(); }

    void ReleaseDexVmThread(const std::uint64_t thread_id) noexcept {
        boundary_.RetireThreadLooper(thread_id);
        std::shared_ptr<DexVmThreadContext> context;
        {
            const std::scoped_lock lock(dexvm_threads_mutex_);
            const auto found = dexvm_threads_.find(thread_id);
            if (found == dexvm_threads_.end()) return;
            context = std::move(found->second);
            dexvm_threads_.erase(found);
        }
        try {
            const std::scoped_lock call_lock(context->call_mutex);
            nested_guest_cpus_.ReleaseThread(thread_id);
            if (context->jni_attached) {
                static_cast<void>(java_vm_.DetachCurrentThread(thread_id));
            }
            lifecycle_.RequestExit(thread_id, 0);
            static_cast<void>(lifecycle_.CompleteExit(thread_id));
            static_cast<void>(lifecycle_.Reap(thread_id));
            if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->Retire(thread_id);
            if (context->stack) address_space_.Unmap(*context->stack);
            DestroyBionicTlsBlock(address_space_, *context->tls);
            address_space_.Unmap(context->thread_info);
        } catch (const std::exception&) {
        }
    }

    SupervisorCallProgress HandleBoundary(cpu::Cpu& cpu, const cpu::RunResult& stopped) {
        if ((stopped.reason != cpu::RunStopReason::supervisor_call &&
             stopped.reason != cpu::RunStopReason::host_call_fault) ||
            (stopped.immediate != 2U && stopped.immediate != 3U))
            return boundary_.HandleWithProgress(cpu, stopped);
        // JNI and reentrant boundary calls on a native clone borrow its CPU.
        // Java/root calls already publish the current CPU and nesting depth.
        const auto found = active_guest_calls.find(this);
        const auto previous = found == active_guest_calls.end() ? ActiveGuestCall{} : found->second;

        struct RestoreCall final {
            const Impl* owner;
            ActiveGuestCall previous;

            ~RestoreCall() {
                if (previous.cpu)
                    active_guest_calls[owner] = previous;
                else
                    active_guest_calls.erase(owner);
            }
        } restore{this, previous};

        if (!previous.cpu) active_guest_calls[this] = {&cpu, 0U};
        if (stopped.immediate == 3U && jni_dispatcher_.Handle(cpu, stopped)) {
            return ClassifyJniReentry(true);
        }
        return boundary_.HandleWithProgress(cpu, stopped);
    }

    [[nodiscard]] bool ObservesCurrentThread() const noexcept {
        return slice_observer_ && (!slice_observer_thread_ || *slice_observer_thread_ == std::this_thread::get_id());
    }

    void ConfigureFastHostCalls(cpu::Cpu& cpu, const bool renewable = false) {
        if (!slice_observer_ || slice_observer_thread_) {
            cpu.SetHostCallHook({renewable ? &DispatchRenewableFastHostCall : &DispatchFastHostCall, this});
        } else if (renewable) {
            cpu.SetHostCallHook({});
        }
    }

    static cpu::HostCallResult DispatchFastHostCall(void* userdata, const std::uint32_t svc,
                                                    cpu::A32HostCallContext& call) noexcept {
        return DispatchFastHostCallFor(userdata, svc, call, false);
    }

    static cpu::HostCallResult DispatchRenewableFastHostCall(void* userdata, const std::uint32_t svc,
                                                             cpu::A32HostCallContext& call) noexcept {
        return DispatchFastHostCallFor(userdata, svc, call, true);
    }

    static cpu::HostCallResult DispatchFastHostCallFor(void* userdata, const std::uint32_t svc,
                                                       cpu::A32HostCallContext& call, const bool renewable) noexcept {
        if (userdata == nullptr) return cpu::HostCallResult::unhandled;
        auto& self = *static_cast<Impl*>(userdata);
        if (self.ObservesCurrentThread()) return cpu::HostCallResult::unhandled;
        // JNI can enter Java and then another guest native. The runner must
        // publish the current CPU before that reentry; live JIT registers
        // alone are insufficient for a native clone's thread context.
        if (svc == 3U) return cpu::HostCallResult::unhandled;
        const auto boundary =
            renewable ? self.boundary_.RenewableFastHostCallHook() : self.boundary_.FastHostCallHook();
        return boundary.invoke(boundary.userdata, svc, call);
    }

    static AndroidBoundaryOptions BindProcessCallbacks(AndroidBoundaryOptions options, Impl* owner) {
        options.obb.scan = [owner](std::string_view path) { return obb::Scan(*owner->filesystem_, path); };
        options.obb.is_mounted = [owner](std::string_view path) {
            return owner->obb_mounts_ && owner->obb_mounts_->IsMounted(path);
        };
        options.obb.mounted_path = [owner](std::string_view path) {
            return owner->obb_mounts_ ? owner->obb_mounts_->MountedPath(path) : std::nullopt;
        };
        options.dynamic_link = {
            owner,
            +[](void* userdata, const std::string_view name, const std::uint32_t flags, const std::uint64_t thread_id) {
                return static_cast<Impl*>(userdata)->DynamicOpen(name, flags, thread_id);
            },
            +[](void* userdata, const std::uint32_t handle, const std::string_view name,
                const std::uint64_t thread_id) {
                return static_cast<Impl*>(userdata)->DynamicSymbol(handle, name, thread_id);
            },
            +[](void* userdata, const std::uint32_t handle, const std::uint64_t thread_id) {
                return static_cast<Impl*>(userdata)->DynamicClose(handle, thread_id);
            },
            +[](void* userdata, const std::uint32_t pc, const std::uint64_t thread_id) {
                return static_cast<Impl*>(userdata)->DynamicFindExidx(pc, thread_id);
            },
            +[](void* userdata, memory::GuestAddress address, memory::GuestAddress output, std::uint64_t thread_id) {
                return static_cast<Impl*>(userdata)->DynamicAddress(address, output, thread_id);
            }};
        const auto zlib_io = [](auto operation) -> decltype(operation()) {
            try {
                return operation();
            } catch (const VfsError& error) {
                throw std::system_error(error.ErrorNumber(), std::generic_category(), error.what());
            }
        };
        options.zlib.io_error = [owner](std::uint64_t tid, std::int32_t number) {
            const auto invoke = [owner, tid](std::string_view name, std::array<std::uint32_t, 4> args) {
                const auto target = owner->FindLibraryExport("libc.so", name);
                if (!target) throw AndroidGuestProcessError("zlib libc error export absent");
                A32GuestCallFrame frame{*target, args, {}};
                frame.thread_id = tid;
                return memory::GuestAddress(owner->Invoke(frame).return_value);
            };
            const auto address = invoke("__errno", {});
            owner->address_space_.Write32(address, static_cast<std::uint32_t>(number));
            const auto text = invoke("strerror", {static_cast<std::uint32_t>(number), 0, 0, 0});
            const auto size = owner->address_space_.CStringLength(text, 4096);
            std::string message(size, '\0');
            owner->address_space_.Read(text, std::as_writable_bytes(std::span(message)));
            return message;
        };
        options.zlib.open = [owner, zlib_io](std::string_view path, std::uint32_t flags, std::uint32_t mode) {
            return zlib_io([&] {
                const auto decoded = DecodeArmLinuxOpenFlags(flags);
                if (!decoded.unimplemented_id.empty()) {
                    owner->ledger_.RecordUnimplemented(std::string(decoded.unimplemented_id), 0);
                    throw VfsError(22, "unsupported open description mode");
                }
                const auto fd = owner->filesystem_->Open(path, decoded.options);
                static_cast<void>(mode);  // gz opens retain the default VFS creation policy.
                owner->filesystem_->SetCloseOnExec(fd, decoded.close_on_exec);
                return fd;
            });
        };
        options.zlib.read = [owner, zlib_io](std::int32_t fd, std::span<std::byte> out) {
            return zlib_io([&] { return owner->filesystem_->Read(fd, out); });
        };
        options.zlib.write = [owner, zlib_io](std::int32_t fd, std::span<const std::byte> in) {
            return zlib_io([&] { return owner->filesystem_->Write(fd, in); });
        };
        options.zlib.seek = [owner, zlib_io](std::int32_t fd, std::int64_t offset, int whence) {
            return zlib_io([&] {
                if (whence < 0 || whence > 2) throw VfsError(22, "Invalid argument");
                return static_cast<std::int64_t>(
                    owner->filesystem_->Seek(fd, offset, static_cast<VfsSeekWhence>(whence)));
            });
        };
        options.zlib.close = [owner, zlib_io](std::int32_t fd) { zlib_io([&] { owner->filesystem_->Close(fd); }); };
        options.zlib.invoke = [owner](std::uint64_t tid, memory::GuestAddress callback,
                                      std::span<const std::uint32_t> args) {
            A32GuestCallFrame frame{callback, {}, {}};
            std::copy_n(args.begin(), std::min<std::size_t>(args.size(), 4), frame.registers.begin());
            if (args.size() > 4) frame.stack_words = args.subspan(4);
            frame.thread_id = tid;
            return owner->Invoke(frame).return_value;
        };
        options.zlib.invoke_libc = [owner](std::uint64_t tid, std::string_view symbol,
                                           std::span<const std::uint32_t> args) {
            const auto function = owner->FindLibraryExport("libc.so", symbol);
            if (!function) throw AndroidGuestProcessError("zlib guest allocator export absent");
            A32GuestCallFrame frame{*function, {}, {}};
            std::copy_n(args.begin(), std::min<std::size_t>(args.size(), 4), frame.registers.begin());
            frame.thread_id = tid;
            return owner->Invoke(frame).return_value;
        };
        options.ledger = &owner->ledger_;
        options.monotonic_nanos = [owner] { return (*owner->dispatcher_.uptime_nanos_binding)(); };
        options.loopers.readiness = owner->looper_event_;
        options.loopers.signal_deliverable = [owner](std::uint64_t tid) {
            return owner->AnySignalPending() && owner->SignalDeliverable(tid);
        };
        options.loopers.execution_deadline = [owner](std::uint64_t tid) {
            std::scoped_lock lock(owner->deadline_mutex_);
            return owner->looper_deadline_ ? owner->looper_deadline_(tid) : 0;
        };
        options.loopers.create_pipe = [owner]() -> std::optional<std::array<std::int32_t, 2>> {
            try {
                const auto pipe = owner->filesystem_->CreatePipe();
                return std::array{pipe.read_descriptor, pipe.write_descriptor};
            } catch (const VfsError& error) {
                if (error.ErrorNumber() == 24) return std::nullopt;  // EMFILE
                throw;
            }
        };
        options.loopers.close_fd = [owner](std::int32_t fd) { owner->filesystem_->Close(fd); };
        options.loopers.signal_pipe = [owner](std::int32_t fd, bool signal) {
            std::array<std::byte, 1> byte{};
            if (signal)
                static_cast<void>(owner->filesystem_->Write(fd, byte));
            else
                static_cast<void>(owner->filesystem_->Read(fd, byte));
        };
        options.loopers.poll_events = [owner](std::int32_t fd) { return owner->filesystem_->PipePollEvents(fd); };
        options.loopers.thread_running = [owner](std::uint64_t tid) {
            try {
                return owner->lifecycle_.State(tid).status == GuestThreadStatus::running;
            } catch (const GuestThreadLifecycleError&) {
                return false;
            }
        };
        options.loopers.invoke_callback = [owner](std::uint64_t tid, memory::GuestAddress callback, std::int32_t fd,
                                                  std::uint32_t events, memory::GuestAddress data) {
            A32GuestCallFrame frame{callback, {static_cast<std::uint32_t>(fd), events, data.Value(), 0}, {}};
            frame.thread_id = tid;
            return std::bit_cast<std::int32_t>(owner->Invoke(frame).return_value);
        };
        options.open_sles_media.music = &owner->encoded_music_;
        options.open_sles_media.capture_fd = [owner](std::int32_t fd, std::uint64_t offset, std::uint64_t length,
                                                     std::string& error) {
            return CaptureDescriptorAudioSource(owner->filesystem_, fd, offset, length, error);
        };
        options.open_sles_callbacks = {owner, +[](void* userdata, const OpenSlesGuestCallback& callback) {
                                           static_cast<Impl*>(userdata)->EnqueueOpenSlesCallback(callback);
                                       }};
        return options;
    }

    [[nodiscard]] static std::string DynamicLibraryName(const std::string_view path) {
        const auto separator = path.find_last_of("/\\");
        const auto name = separator == std::string_view::npos ? path : path.substr(separator + 1U);
        if (name.empty() || name == "." || name == "..") {
            throw loader::LinkError("dlopen requires a library name");
        }
        return std::string(name);
    }

    // Legacy engine runtimes address the host GL through their own wrapper
    // library name (libhgl.so) and dlsym every GL entry point through that
    // handle. The wrapper ships no ELF here, so it opens the sealed HLE
    // GLES2 boundary instead and keeps such engines on the GL surface.
    [[nodiscard]] static std::string CanonicalDynamicLibrary(std::string name) {
        if (name == "libhgl.so") return "libGLESv2.so";
        return name;
    }

    std::uint32_t DynamicOpen(const std::string_view path, const std::uint32_t flags, const std::uint64_t thread_id) {
        std::scoped_lock load_lock(native_load_mutex_);
        constexpr std::uint32_t kSupportedFlags = 0x3U;
        if ((flags & ~kSupportedFlags) != 0U) {
            throw loader::LinkError("dlopen flags are not supported");
        }
        // dlopen(nullptr) is the process-wide handle in bionic, not an open
        // of the root module.
        if (path.empty()) return kRtldDefault;
        auto library = CanonicalDynamicLibrary(DynamicLibraryName(path));
        // Source callbacks and guest constructors can recursively enter dlopen.
        // The operation gate is recursive; the metadata lock never spans them.
        bool needs_load{};
        {
            std::scoped_lock lock(dynamic_link_mutex_);
            needs_load = !HasLoadedModuleLocked(library);
        }
        // A virtual SO counts as already loaded, and API 19 matches loaded
        // libraries by basename: neither the requested directory nor an APK file
        // of the same name takes part.
        if (needs_load && IsAndroidBoundaryLibrary(SelectBionicProfile(api_).api, library)) {
            static_cast<void>(LoadApplicationModules(library, {}, thread_id));
        } else if (needs_load && native_library_load_) {
            const auto loaded = native_library_load_(path, thread_id);
            std::scoped_lock lock(dynamic_link_mutex_);
            const auto& root = loaded_.link_namespace.modules.at(loaded.root_module_index);
            library = root.dynamic.soname.value_or(root.name);
        }
        std::vector<std::string> initialized;
        std::optional<std::size_t> root_index;
        {
            std::scoped_lock lock(dynamic_link_mutex_);
            for (std::size_t index = 0; index < loaded_.link_namespace.modules.size(); ++index) {
                const auto& item = loaded_.link_namespace.modules[index];
                if (item.name == library || item.dynamic.soname == library) {
                    root_index = index;
                    break;
                }
            }
        }
        if (root_index) InitializeDynamicModule(*root_index, thread_id, initialized);
        std::scoped_lock lock(dynamic_link_mutex_);
        const auto module =
            std::ranges::find_if(loaded_.link_namespace.modules, [&](const loader::Elf32LinkModule& item) {
                return item.name == library || item.dynamic.soname == library;
            });
        const bool real_elf = module != loaded_.link_namespace.modules.end() && !module->load_ranges.empty();
        if (real_elf) library = module->dynamic.soname.value_or(module->name);
        const auto open = std::ranges::find_if(dynamic_link_handles_, [&](const DynamicLinkHandle& state) {
            return state.open && state.library == library;
        });
        if (open != dynamic_link_handles_.end()) {
            if (open->references == std::numeric_limits<std::uint32_t>::max()) {
                throw loader::LinkError("dlopen reference count overflow");
            }
            detail::SetApi19LinkerReferences(address_space_, *open->view, open->references + 1U);
            ++open->references;
            return open->handle.Value();
        }

        DynamicLinkHandle state;
        state.library = library;
        state.references = 1U;
        state.open = true;
        const auto exports = boundary_.Symbols().Exports(library);
        state.boundary = !real_elf && !exports.empty();
        std::vector<detail::Api19LinkerSymbol> symbols;
        std::optional<detail::Api19LinkerImageTables> image_tables;
        memory::GuestAddress base, bias;
        std::uint32_t image_size{};
        if (!state.boundary) {
            state.scope = loader::ExtendElf32LinkNamespace(loaded_.link_namespace, library, {}).scope;
            const auto& root = loaded_.link_namespace.modules[state.scope->root_module];
            if (root.load_ranges.empty()) throw loader::LinkError("dlopen ELF is not mapped: " + library);
            bias = root.load_bias;
            base = std::ranges::min(root.load_ranges, {}, [](const auto& range) { return range.Start(); }).Start();
            std::uint64_t end{};
            for (const auto& range : root.load_ranges)
                end = std::max(end, range.EndExclusive());
            image_size = static_cast<std::uint32_t>(end - base.Value());
            const loader::Elf32LinkScope own{state.scope->root_module, {}, {state.scope->root_module}};
            const auto is_unversioned_export = [&](const std::size_t index) {
                if (!root.symbols.symbols[index].IsExported()) return false;
                if (!root.versions) return true;
                const auto& version = root.versions->symbols[index];
                return version.kind == loader::Elf32SymbolVersionKind::global ||
                       (version.kind == loader::Elf32SymbolVersionKind::definition && !version.hidden);
            };
            const auto symtab = bias.Add(root.symbols.symbol_table.Value());
            bool use_image = root.symbols.sysv_hash.has_value();
            if (use_image) {
                for (std::size_t index = 1; index < root.symbols.symbols.size(); ++index) {
                    if (!is_unversioned_export(index)) continue;
                    const auto target =
                        loader::LookupElf32Symbol(loaded_.link_namespace, own, root.symbols.symbols[index].name);
                    // Intercepts rebind namespace metadata to host addresses.
                    // Compare against the original mapped dynsym, not that host metadata.
                    const auto entry = symtab.Add(static_cast<std::uint32_t>(index * 16U));
                    const auto value = address_space_.Read32(entry.Add(4U));
                    if (target.address.Value() != bias.Value() + value) {
                        use_image = false;
                        break;
                    }
                }
            }
            if (use_image) {
                const auto& hash = *root.symbols.sysv_hash;
                const auto bucket = bias.Add(hash.address.Value()).Add(8U);
                image_tables = detail::Api19LinkerImageTables{
                    bias.Add(root.dynamic.string_table.Value()), symtab, hash.bucket_count, hash.chain_count, bucket,
                    bucket.Add(hash.bucket_count * 4U)};
            } else {
                std::set<std::string> names;
                for (std::size_t index = 1; index < root.symbols.symbols.size(); ++index) {
                    const auto& symbol = root.symbols.symbols[index];
                    if (!is_unversioned_export(index) || !names.insert(symbol.name).second) continue;
                    // Project the authoritative namespace address, including
                    // Bionic host-intercept replacements.
                    const auto target = loader::LookupElf32Symbol(loaded_.link_namespace, own, symbol.name);
                    const auto& selected = root.symbols.symbols[target.symbol_index];
                    symbols.push_back({symbol.name, target.address, selected.size, selected.binding, selected.type});
                }
            }
        } else {
            for (const auto& symbol : exports) {
                symbols.push_back({symbol.symbol, symbol.address, symbol.size, 1,
                                   static_cast<std::uint8_t>(symbol.kind == BoundarySymbolKind::function ? 2U : 1U)});
            }
        }
        dynamic_link_handles_.reserve(dynamic_link_handles_.size() + 1U);
        constexpr std::uint64_t kViewArenaEnd = guest_layout::kLinkerViews.EndExclusive();
        if (next_dynamic_link_view_.Value() >= kViewArenaEnd)
            throw loader::LinkError("API19 linker view arena exhausted");
        const memory::GuestRange arena{next_dynamic_link_view_, kViewArenaEnd - next_dynamic_link_view_.Value()};
        state.view = image_tables ? detail::CreateApi19LinkerImageView(address_space_, arena, library, base, bias,
                                                                       image_size, *image_tables)
                                  : detail::CreateApi19LinkerView(address_space_, arena, library, base, bias,
                                                                  image_size, symbols);
        state.handle = state.view->Handle();
        next_dynamic_link_view_ = memory::GuestAddress{static_cast<std::uint32_t>(state.view->backing.EndExclusive())};
        dynamic_link_handles_.push_back(std::move(state));
        const auto handle = dynamic_link_handles_.back().handle;
        if (logger_ && diagnostics_) {
            logger_->Write(base::LogLevel::info, "guest.dlopen", "linker metadata view opened",
                           {.guest_thread = thread_id},
                           {{"library", library}, {"handle", base::GuestAddress{handle.Value()}}},
                           {.mode = base::RateLimitMode::none});
        }
        return handle.Value();
    }

    std::uint32_t DynamicSymbol(const std::uint32_t handle, const std::string_view name,
                                const std::uint64_t thread_id) {
        static_cast<void>(thread_id);
        if (name.empty()) throw loader::LinkError("dlsym requires a symbol name");
        std::scoped_lock lock(dynamic_link_mutex_);
        if (handle == kRtldDefault) {
            // Bionic resolves the default pseudo-handle by walking every
            // loaded library, so sealed HLE modules are searched before the
            // ELF namespace fallback runs.
            const auto hle = boundary_.Symbols().LookupAny(name);
            if (hle.has_value()) return hle->Value();
            return loader::LookupElf32GlobalSymbol(loaded_.link_namespace, name).address.Value();
        }
        const auto state = std::ranges::find_if(dynamic_link_handles_, [handle](const DynamicLinkHandle& item) {
            return item.open && item.handle.Value() == handle;
        });
        if (state == dynamic_link_handles_.end()) {
            throw loader::LinkError("dlsym handle is invalid or closed");
        }
        if (state->boundary) {
            const auto address = boundary_.Symbols().Lookup(state->library, name);
            if (address.has_value()) return address->Value();
            // KitKat keeps dlsym(handle) single-library, but engines of that
            // era query GLES2 entry points through the GLES1/host wrapper
            // handles whose real-device counterparts re-export the whole GL
            // surface, so a sealed module miss resolves process-wide before
            // the explicit failure.
            const auto anywhere = boundary_.Symbols().LookupAny(name);
            if (anywhere.has_value()) return anywhere->Value();
            throw loader::LinkError("dlsym could not find " + std::string(name) + " in " + state->library +
                                    " or the sealed boundary");
        }
        return loader::LookupElf32Symbol(loaded_.link_namespace, *state->scope, name).address.Value();
    }

    std::int32_t DynamicClose(const std::uint32_t handle, const std::uint64_t thread_id) {
        static_cast<void>(thread_id);
        // The process-wide handle is not a reference-counted library.
        if (handle == kRtldDefault) return 0;
        std::scoped_lock lock(dynamic_link_mutex_);
        const auto state = std::ranges::find_if(dynamic_link_handles_, [handle](const DynamicLinkHandle& item) {
            return item.open && item.handle.Value() == handle;
        });
        if (state == dynamic_link_handles_.end()) {
            throw loader::LinkError("dlclose handle is invalid or closed");
        }
        if (state->references == 1U) {
            // Retire the backing and never reuse its address for a later open.
            // Loaded ELF/thunks and lifecycle ownership remain process-wide.
            address_space_.Unmap(state->view->backing);
            state->references = 0;
            state->open = false;
        } else {
            detail::SetApi19LinkerReferences(address_space_, *state->view, state->references - 1U);
            --state->references;
        }
        return 0;
    }

    std::vector<std::byte> ProcMaps() const {
        std::scoped_lock lock(dynamic_link_mutex_);
        std::vector<GuestModuleMapping> modules;
        for (const auto& module : loaded_.link_namespace.modules) {
            const auto path = module_paths_.find(module.name);
            if (path == module_paths_.end()) continue;
            for (const auto& range : module.load_ranges)
                modules.push_back({range, path->second});
        }
        std::ranges::sort(modules, {}, [](const auto& module) { return module.range.Start(); });
        const auto files = dispatcher_.memory_mappings.describe();
        return BuildGuestProcMaps(address_space_, modules, files);
    }

    memory::GuestAddress InternLinkerName(const std::string& name) {
        if (const auto found = linker_names_.find(name); found != linker_names_.end()) return found->second;
        constexpr std::uint64_t kArenaEnd = guest_layout::kLinkerViews.EndExclusive();
        const auto page = address_space_.PageSize();
        const auto size = (name.size() + page) / page * page;
        if (next_dynamic_link_view_.Value() + size > kArenaEnd)
            throw loader::LinkError("API19 linker view arena exhausted");
        const auto address =
            address_space_.MapAnywhere({next_dynamic_link_view_, kArenaEnd - next_dynamic_link_view_.Value()}, size,
                                       memory::PageProtection::read | memory::PageProtection::write);
        try {
            address_space_.Write(address, std::as_bytes(std::span{name.c_str(), name.size() + 1}));
            address_space_.Protect({address, size}, memory::PageProtection::read);
        } catch (...) {
            address_space_.Unmap({address, size});
            throw;
        }
        next_dynamic_link_view_ = address.Add(size);
        linker_names_.emplace(name, address);
        return address;
    }

    std::uint32_t DynamicAddress(memory::GuestAddress address, memory::GuestAddress output, std::uint64_t tid) {
        if (output.IsNull()) return 0;
        std::scoped_lock lock(dynamic_link_mutex_);
        for (const auto& module : loaded_.link_namespace.modules) {
            if (!std::ranges::any_of(module.load_ranges,
                                     [address](const auto& range) { return range.Contains(address); }))
                continue;
            const auto base =
                std::ranges::min(module.load_ranges, {}, [](const auto& range) { return range.Start(); }).Start();
            const auto destination = address_space_.PreflightWrite({output, 16}, tid);
            std::array<std::byte, 16> data{};
            base::WriteLittleEndian(std::span{data}, 0, InternLinkerName(module_paths_.at(module.name)).Value());
            base::WriteLittleEndian(std::span{data}, 4, base.Value());
            for (const auto& symbol : module.symbols.symbols) {
                if (symbol.section_index == 0 || symbol.name.empty()) continue;
                const std::uint64_t start = loader::Elf32SymbolRuntimeAddress(module, symbol).Value();
                if (address.Value() < start || address.Value() - start >= symbol.size) continue;
                base::WriteLittleEndian(std::span{data}, 8, InternLinkerName(symbol.name).Value());
                base::WriteLittleEndian(std::span{data}, 12, static_cast<std::uint32_t>(start));
                break;
            }
            address_space_.WritePrevalidated(destination, data);
            return 1;
        }
        return 0;
    }

    BionicDynamicLinkHooks::ArmExidx DynamicFindExidx(const std::uint32_t pc, const std::uint64_t thread_id) const {
        static_cast<void>(thread_id);
        std::scoped_lock lock(dynamic_link_mutex_);
        const auto address = memory::GuestAddress{pc};
        for (std::size_t index = 0; index < loaded_.link_namespace.modules.size(); ++index) {
            const auto& module = loaded_.link_namespace.modules[index];
            if (!std::ranges::any_of(module.load_ranges,
                                     [address](const auto& range) { return range.Contains(address); })) {
                continue;
            }
            const auto lifecycle = std::ranges::find(lifecycle_modules_, index, &GuestLifecycleModule::module_index);
            if (lifecycle == lifecycle_modules_.end() || !lifecycle->lifecycle.arm_exidx.has_value()) {
                return {};
            }
            const auto& exidx = *lifecycle->lifecycle.arm_exidx;
            const auto relocated = static_cast<std::uint64_t>(lifecycle->load_bias.Value()) + exidx.address.Value();
            if (relocated > UINT32_MAX) {
                throw loader::LinkError("ARM exidx address wraps");
            }
            return {static_cast<std::uint32_t>(relocated), exidx.entry_count};
        }
        return {};
    }

    void EnqueueOpenSlesCallback(const OpenSlesGuestCallback& callback) {
        if (callback.function == 0U || callback.argument_count == 0U ||
            callback.argument_count > callback.arguments.size()) {
            throw AndroidGuestProcessError("invalid OpenSL guest callback event");
        }
        {
            const std::scoped_lock lock(open_sles_callback_mutex_);
            if (open_sles_callback_stopping_ || open_sles_callback_failure_) return;
            if (!open_sles_callbacks_.Push(callback, logger_)) return;
        }
        open_sles_callback_ready_.notify_one();
    }

    void StartOpenSlesCallbackThread() {
        if (open_sles_callback_memory_reserved_) {
            address_space_.Unmap({memory::GuestAddress{kOpenSlesCallbackTls}, address_space_.PageSize()});
            address_space_.Unmap({memory::GuestAddress{kOpenSlesCallbackThreadInfo}, address_space_.PageSize()});
            address_space_.Unmap({memory::GuestAddress{kOpenSlesCallbackStack}, kDexVmStackSize});
            open_sles_callback_memory_reserved_ = false;
        }
        PrepareDexVmThread(kOpenSlesCallbackThreadId, kOpenSlesCallbackAllocationSlot, false);
        try {
            open_sles_callback_thread_ = std::jthread([this] {
                for (;;) {
                    OpenSlesGuestCallback callback;
                    {
                        std::unique_lock lock(open_sles_callback_mutex_);
                        open_sles_callback_ready_.wait(
                            lock, [this] { return open_sles_callback_stopping_ || !open_sles_callbacks_.empty(); });
                        if (open_sles_callback_stopping_) return;
                        callback = open_sles_callbacks_.front();
                        open_sles_callbacks_.pop_front();
                    }
                    if (callback.generation != 0U &&
                        !boundary_.OpenSlesCallbackCurrent(callback.object_key, callback.generation)) {
                        continue;
                    }
                    try {
                        A32GuestCallFrame frame;
                        frame.target = memory::GuestAddress{callback.function};
                        frame.thread_id = kOpenSlesCallbackThreadId;
                        const auto register_count =
                            std::min<std::size_t>(callback.argument_count, frame.registers.size());
                        std::copy_n(callback.arguments.begin(), register_count, frame.registers.begin());
                        std::array<std::uint32_t, 2> stack{};
                        const auto stack_count = callback.argument_count > 4U ? callback.argument_count - 4U : 0U;
                        if (stack_count != 0U) {
                            std::copy_n(callback.arguments.begin() + 4U, stack_count, stack.begin());
                            frame.stack_words = std::span(stack).first(stack_count);
                        }
                        static_cast<void>(Invoke(frame));
                    } catch (...) {
                        const std::scoped_lock lock(open_sles_callback_mutex_);
                        if (!open_sles_callback_failure_) {
                            open_sles_callback_failure_ = std::current_exception();
                        }
                        open_sles_callbacks_.clear();
                    }
                }
            });
        } catch (...) {
            ReleaseDexVmThread(kOpenSlesCallbackThreadId);
            throw;
        }
    }

    void StopOpenSlesCallbackThread() noexcept {
        {
            const std::scoped_lock lock(open_sles_callback_mutex_);
            open_sles_callback_stopping_ = true;
            open_sles_callbacks_.clear();
        }
        open_sles_callback_ready_.notify_all();
        static_cast<void>(futex_table_.InterruptAll());
        static_cast<void>(environment_.InterruptMonitorWaiters());
        if (open_sles_callback_thread_.joinable()) {
            open_sles_callback_thread_.join();
        }
        ReleaseDexVmThread(kOpenSlesCallbackThreadId);
    }

    void ReserveOpenSlesCallbackMemory() {
        const auto rw = memory::PageProtection::read | memory::PageProtection::write;
        address_space_.Map({memory::GuestAddress{kOpenSlesCallbackTls}, address_space_.PageSize()}, rw);
        try {
            address_space_.Map({memory::GuestAddress{kOpenSlesCallbackThreadInfo}, address_space_.PageSize()}, rw);
            try {
                address_space_.Map({memory::GuestAddress{kOpenSlesCallbackStack}, kDexVmStackSize}, rw);
            } catch (...) {
                address_space_.Unmap({memory::GuestAddress{kOpenSlesCallbackThreadInfo}, address_space_.PageSize()});
                throw;
            }
        } catch (...) {
            address_space_.Unmap({memory::GuestAddress{kOpenSlesCallbackTls}, address_space_.PageSize()});
            throw;
        }
        open_sles_callback_memory_reserved_ = true;
    }

    void RethrowOpenSlesCallbackFailure() {
        std::exception_ptr failure;
        {
            const std::scoped_lock lock(open_sles_callback_mutex_);
            failure = open_sles_callback_failure_;
        }
        if (failure) std::rethrow_exception(failure);
    }

    void QuiesceNativeWorkers() {
        if (std::this_thread::get_id() != owner_thread_)
            throw AndroidGuestProcessError("native worker drain requires process owner");
        if (native_workers_quiesced_) {
            if (native_workers_failure_) std::rethrow_exception(native_workers_failure_);
            return;
        }
        BeginTeardown();
        StopOpenSlesCallbackThread();
        auto children = lifecycle_.States();
        // Java-only threads share lifecycle state but never belong to clone.
        // Native CPU contexts are lazy and may already have been retired.
        std::erase_if(children, [this](const GuestThreadRuntimeState& state) {
            return !clone_runtime_->OwnsThread(state.thread_id);
        });
        for (const auto& child : children) {
            if (child.status == GuestThreadStatus::running) {
                lifecycle_.RequestExit(child.thread_id, 0);
            }
        }
        static_cast<void>(InterruptBlockingWaits());

        for (const auto& child : children) {
            try {
                const auto joined = clone_runtime_->Join(child.thread_id);
                if (joined.run.reason != GuestThreadRunStop::guest_exit) {
                    throw AndroidGuestProcessError("Android guest child did not exit cleanly");
                }
            } catch (...) {
                if (!native_workers_failure_) {
                    native_workers_failure_ = std::current_exception();
                }
            }
            try {
                if (environment_.IsThreadAttached(child.thread_id) &&
                    java_vm_.DetachCurrentThread(child.thread_id) != JniStatus::ok)
                    throw AndroidGuestProcessError("native worker JNI detachment failed");
            } catch (...) {
                if (!native_workers_failure_) native_workers_failure_ = std::current_exception();
            }
        }
        native_workers_quiesced_ = true;
        if (native_workers_failure_) {
            teardown_cleanup_failed_ = true;
            std::rethrow_exception(native_workers_failure_);
        }
    }

    void Stop(const GuestFinalizationPolicy policy = GuestFinalizationPolicy::permitted) {
        if (!running_) return;
        BeginTeardown();
        boundary_.ShutdownLoopers();
        if (execution_budget_) execution_budget_->BeginDrain();
        static_cast<void>(boundary_.PcmPlayback().InterruptBlockingWaits());
        StopOpenSlesCallbackThread();
        std::exception_ptr first_child_failure;
        try {
            QuiesceNativeWorkers();
        } catch (...) {
            first_child_failure = std::current_exception();
        }
        std::vector<std::uint64_t> dexvm_thread_ids;
        {
            const std::scoped_lock lock(dexvm_threads_mutex_);
            dexvm_thread_ids.reserve(dexvm_threads_.size());
            for (const auto& [thread_id, _] : dexvm_threads_) {
                dexvm_thread_ids.push_back(thread_id);
            }
        }
        for (const auto thread_id : dexvm_thread_ids) {
            ReleaseDexVmThread(thread_id);
        }
        // A process exit has already run libc's exit protocol. A failed
        // cleanup leaves guest object invariants unknown: retain the first
        // error and reclaim the process, rather than pretending to dlclose it.
        auto failure = first_child_failure;
        if (policy == GuestFinalizationPolicy::permitted && !failure && !NativeExitCode() &&
            !teardown_cleanup_failed_ && !native_state_faulted_.load(std::memory_order_acquire)) {
            try {
                auto fini_order = guest_load_order_;
                std::reverse(fini_order.begin(), fini_order.end());
                const auto finalization = BuildGuestFinalizationPlan(lifecycle_modules_, fini_order);
                RunTeardownCleanup([&] {
                    ExecuteGuestLifecycle(finalization, [this](const GuestLifecycleCall& call) {
                        static_cast<void>(Invoke({call.address, {}, {}}));
                    });
                });
            } catch (const A32GuestCallExit&) {
                // A fini itself may request process exit; do not re-enter it.
            } catch (...) {
                failure = std::current_exception();
            }
        }
        const auto detached = java_vm_.DetachCurrentThread(kRootThreadId);
        static_cast<void>(environment_.ShutdownMonitors());
        running_ = false;
        boundary_.RetireObbResources();
        obb_mounts_.reset();
        if (logger_) {
            const auto allocations = arrays_.AllocationStatistics();
            const auto backing = array_payload_.Statistics();
            logger_->Write(base::LogLevel::info, "runtime.java_payload", "primitive allocation summary", {},
                           {{"live_bytes", allocations.live_bytes},
                            {"pin_count", allocations.pin_count},
                            {"pinned_arrays", allocations.pinned_arrays},
                            {"pinned_bytes", allocations.pinned_bytes},
                            {"peak_live_bytes", allocations.peak_live_bytes},
                            {"committed_bytes", backing.committed_bytes},
                            {"slab_free_bytes", backing.slab_free_bytes},
                            {"allocation_failures", allocations.allocation_failures},
                            {"provider_failures", backing.allocation_failures},
                            {"emergency_reserved_bytes", backing.emergency_reserved_bytes},
                            {"emergency_uses", backing.emergency_uses},
                            {"emergency_live_bytes", backing.emergency_live_bytes},
                            {"emergency_peak_bytes", backing.emergency_peak_bytes}});
            for (const auto& size_class : array_payload_.SizeClassStatistics())
                if (size_class.allocation_count)
                    logger_->Write(base::LogLevel::info, "runtime.java_payload", "primitive size class utilization", {},
                                   {{"slot_bytes", size_class.slot_bytes},
                                    {"slabs", size_class.slabs},
                                    {"total_slots", size_class.total_slots},
                                    {"live_slots", size_class.live_slots},
                                    {"allocations", size_class.allocation_count}},
                                   {.mode = base::RateLimitMode::none});
            for (std::size_t kind = 0; kind < allocations.allocations.size(); ++kind)
                for (std::size_t bucket = 0; bucket < allocations.allocations[kind].size(); ++bucket)
                    if (const auto count = allocations.allocations[kind][bucket])
                        logger_->Write(base::LogLevel::info, "runtime.java_payload", "primitive allocation histogram",
                                       {},
                                       {{"kind", static_cast<std::uint64_t>(kind)},
                                        {"length_bucket", static_cast<std::uint64_t>(bucket)},
                                        {"count", count}},
                                       {.mode = base::RateLimitMode::none});
        }
        if (detached != JniStatus::ok && !failure) {
            failure =
                std::make_exception_ptr(AndroidGuestProcessError("Android guest root JNI thread detachment failed"));
        }
        if (failure) std::rethrow_exception(failure);
    }

    void LogGuestIo(const GuestIoRecord& record) {
        if (logger_ == nullptr) return;
        auto level = record.stream == GuestIoStream::stderr_stream ? base::LogLevel::error : base::LogLevel::info;
        std::size_t begin{};
        std::string tag;
        if (record.stream == GuestIoStream::android_log && !record.payload.empty()) {
            const auto priority = std::to_integer<std::uint8_t>(record.payload.front());
            level = priority >= 7U   ? base::LogLevel::fatal
                    : priority >= 6U ? base::LogLevel::error
                    : priority >= 5U ? base::LogLevel::warn
                    : priority >= 4U ? base::LogLevel::info
                                     : base::LogLevel::debug;
            begin = 1U;
            while (begin < record.payload.size() && record.payload[begin] != std::byte{}) {
                tag.push_back(static_cast<char>(std::to_integer<unsigned char>(record.payload[begin++])));
            }
            if (begin < record.payload.size()) ++begin;
        }
        std::string message;
        message.reserve(record.payload.size() - begin);
        for (std::size_t index = begin; index < record.payload.size(); ++index) {
            const auto byte = std::to_integer<unsigned char>(record.payload[index]);
            if (byte == 0U) continue;
            message.push_back(byte == '\r' ? '\n' : static_cast<char>(byte));
        }
        while (!message.empty() && (message.back() == '\n' || message.back() == '\0')) {
            message.pop_back();
        }
        if (message.empty()) message = "<empty guest write>";
        const auto category = record.stream == GuestIoStream::stderr_stream   ? "guest.stderr"
                              : record.stream == GuestIoStream::stdout_stream ? "guest.stdout"
                                                                              : "guest.kernel_log";
        logger_->Write(level, category, tag.empty() ? "[guest] " + message : "[guest] " + tag + ": " + message,
                       {.guest_thread = record.thread_id},
                       {{"guest_io_endpoint", record.endpoint},
                        {"guest_io_bytes", static_cast<std::uint64_t>(record.payload.size())}});
    }

    void BindSyscalls() {
        BindAndroidTimeSyscalls(
            dispatcher_, clock_, address_space_,
            [this](std::uint64_t thread, std::chrono::nanoseconds duration) {
                if (thread != kRootThreadId || std::this_thread::get_id() != owner_thread_ || cleanup_depth_ == 0U)
                    return;
                const auto now = hal::Clock::SteadyTimestampNs();
                if (now >= *cleanup_deadline_ns_ ||
                    static_cast<std::uint64_t>(duration.count()) > *cleanup_deadline_ns_ - now)
                    throw A32GuestCallError("teardown cleanup wall-time budget exhausted by nanosleep");
            },
            monotonic_nanos_,
            [this](std::uint64_t, std::chrono::nanoseconds slept) {
                if (native_sleep_observer_) native_sleep_observer_(slept);
            },
            wall_epoch_millis_);
        *dispatcher_.cpu_count_binding = cpu_environment_.Config().cores;
        *dispatcher_.memory_facts_binding = memory_snapshot_;
        BindAndroidMemorySyscalls(dispatcher_, address_space_, mmap_layout_);
        const auto cleanup_wait_limit = [this](std::uint64_t thread) -> std::optional<std::chrono::nanoseconds> {
            if (thread != kRootThreadId || std::this_thread::get_id() != owner_thread_ || cleanup_depth_ == 0U)
                return std::nullopt;
            const auto now = hal::Clock::SteadyTimestampNs();
            const auto deadline = *cleanup_deadline_ns_;
            return std::chrono::nanoseconds(now < deadline ? deadline - now : 0U);
        };
        const auto account_wait = [this](std::uint64_t, std::chrono::nanoseconds waited) {
            if (native_sleep_observer_) native_sleep_observer_(waited);
        };
        BindAndroidThreadSyscalls(dispatcher_, futex_table_, memory_bus_, cleanup_wait_limit, account_wait);
        dispatcher_.signal_binding->logger = logger_;
        BindAndroidSignalSyscalls(dispatcher_, address_space_, &lifecycle_, GuestCpuEnvironment::ClassifyUserUndefined);
        SetSignalObserver({});
        signal_timer_scope_.emplace(dispatcher_.signal_binding->runtime);
        BindAndroidProcessSyscalls(dispatcher_, address_space_, [this](const GuestVmaAnnotation& annotation) {
            std::scoped_lock lock(vma_mutex_);
            vma_annotations_.push_back(annotation);
        });
        BindAndroidFileSyscalls(dispatcher_, *filesystem_, address_space_,
                                [this](const GuestIoRecord& record) { LogGuestIo(record); },
                                {.wait_limit = cleanup_wait_limit, .account_timeout = account_wait});
        BindAndroidFileMetadataSyscalls(dispatcher_, *filesystem_, address_space_);
        BindAndroidSocketSyscalls(dispatcher_, *network_, address_space_);
        BindAndroidThreadLifecycleSyscalls(dispatcher_, lifecycle_);
        BindAndroidArmPrivateSyscalls(dispatcher_, address_space_,
                                      [this](const std::uint64_t thread_id, const memory::GuestAddress pointer) {
                                          lifecycle_.SetThreadPointer(thread_id, pointer);
                                          return true;
                                      });
        virtual_processes_ = std::make_unique<VirtualProcessKernel>(VirtualProcessKernelConfig{
            .vfs = filesystem_,
            .ledger = &ledger_,
            .application_pid = static_cast<std::int32_t>(dispatcher_.identity.process_id),
            .application_parent_pid = kGuestParentProcessId,
            .application_uid = dispatcher_.identity.user_id,
            .application_name = std::string(kGuestApplicationName),
            .application_memory =
                [this] {
                    VirtualProcessMemory memory;
                    if (const auto statistics = address_space_.TrySnapshot()) {
                        const auto page = address_space_.PageSize();
                        for (std::size_t protection = 0; protection < statistics->pages_by_protection.size();
                             ++protection) {
                            const auto bytes = statistics->pages_by_protection[protection] * page;
                            memory.virtual_size_bytes += bytes;
                            if ((protection & 2U) != 0U) memory.resident_size_bytes += bytes;
                        }
                    }
                    return memory;
                },
            .reserved_id =
                [this](const std::int32_t id) {
                    try {
                        static_cast<void>(lifecycle_.State(static_cast<std::uint64_t>(id)));
                        return true;
                    } catch (const std::exception&) {
                        return false;
                    }
                },
            .application_child_exited = {},
        });
        RegisterBuiltinCommands(*virtual_processes_);
        BindAndroidProcessSpawnSyscalls(dispatcher_, address_space_, *virtual_processes_);
        const auto device_paths = std::make_shared<std::map<std::int32_t, std::string>>();
        dispatcher_.SetObserver([this, device_paths](const A32SyscallFrame& frame, const std::int32_t result) {
            if ((frame.number == 3 || frame.number == 4 || frame.number == 6 || frame.number == 146) && result >= 0) {
                boundary_.NotifyFileWrite();
            }
            // Diagnostic-only metadata; never expose random bytes or let
            // a failed diagnostic read replace the original syscall result.
            if (!diagnostics_ || !logger_) return;
            try {
                std::string path;
                auto fd = static_cast<std::int32_t>(frame.arguments[0]);
                if (frame.number == 5 || frame.number == 322) {
                    path = syscall_detail::ReadGuestPath(address_space_, frame.arguments[frame.number == 5 ? 0 : 1]);
                    if (!path.starts_with("/dev/")) return;
                    fd = result;
                    if (result >= 0) (*device_paths)[fd] = path;
                } else if (frame.number == 3 || frame.number == 6) {
                    const auto found = device_paths->find(fd);
                    if (found == device_paths->end()) return;
                    path = found->second;
                    if (frame.number == 6 && result == 0) device_paths->erase(found);
                } else {
                    return;
                }
                logger_->Write(base::LogLevel::info, "guest.device_io", "native device syscall result",
                               {.guest_thread = frame.thread_id},
                               {{"path", path},
                                {"syscall", static_cast<std::uint64_t>(frame.number)},
                                {"fd", static_cast<std::int64_t>(fd)},
                                {"flags", static_cast<std::uint64_t>(frame.number == 5     ? frame.arguments[1]
                                                                     : frame.number == 322 ? frame.arguments[2]
                                                                                           : 0)},
                                {"requested", static_cast<std::uint64_t>(frame.number == 3 ? frame.arguments[2] : 0)},
                                {"result", static_cast<std::int64_t>(result)}},
                               {.mode = base::RateLimitMode::none});
            } catch (const std::exception&) {
                // The syscall outcome remains authoritative.
            }
        });
        if (diagnostics_) {
            dispatcher_.SetDiagnosticObserver([this](const A32SyscallFrame& frame, const A32SyscallOutcome& outcome) {
                std::optional<std::int32_t> fd;
                switch (frame.number) {
                case 3:
                case 4:
                case 6:
                case 19:
                case 140:
                case 180:
                case 181: fd = static_cast<std::int32_t>(frame.arguments[0]); break;
                case 5:
                case 322:
                    if (outcome.return_value >= 0) fd = outcome.return_value;
                    break;
                default: break;
                }
                diagnostics_->RecordSyscall(frame.thread_id, frame.number, outcome.return_value, outcome.progress, fd,
                                            fd ? filesystem_->TryDescriptorNode(*fd) : std::nullopt);
                if (logger_ && frame.number == 192 && frame.arguments[3] == 0x32) {
                    const auto pending = environment_.IsThreadAttached(frame.thread_id)
                                             ? base::FieldValue{environment_.ExceptionCheck(frame.thread_id)}
                                             : base::FieldValue{std::string{"unattached"}};
                    logger_->Write(base::LogLevel::info, "guest.mmap_fixed", "anonymous fixed mapping result",
                                   {.guest_thread = frame.thread_id},
                                   {{"address", base::GuestAddress{frame.arguments[0]}},
                                    {"length", static_cast<std::uint64_t>(frame.arguments[1])},
                                    {"protection", static_cast<std::uint64_t>(frame.arguments[2])},
                                    {"flags", static_cast<std::uint64_t>(frame.arguments[3])},
                                    {"result", static_cast<std::int64_t>(outcome.return_value)},
                                    {"pending_exception", pending}},
                                   {.mode = base::RateLimitMode::none});
                }
            });
        }
    }

    void Progress(const std::string_view stage) const {
        if (progress_) progress_(stage);
    }

    dexvm::GuestMemoryAccess GuestMemoryAccess() const { return direct_memory_access_; }

    void MapApplicationArchiveDirectory(const std::string_view path) {
        std::int32_t fd = -1;
        try {
            fd = filesystem_->Open(path, {.read = true});
            const auto size = filesystem_->DescriptorInfo(fd).size;
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(size, 65535U + 22U));
            std::vector<std::byte> tail(count);
            const auto start = size - count;
            std::size_t read = 0;
            while (read < count) {
                const auto got = filesystem_->ReadAt(fd, start + read, std::span{tail}.subspan(read));
                if (!got) throw VfsError(5, "short APK EOCD read");
                read += got;
            }
            const auto u16 = [&](std::size_t at) {
                return std::to_integer<std::uint32_t>(tail[at]) | (std::to_integer<std::uint32_t>(tail[at + 1]) << 8U);
            };
            const auto u32 = [&](std::size_t at) { return u16(at) | (u16(at + 2) << 16U); };
            bool mapped = false;
            if (count >= 22) {
                for (auto pos = count - 22;; --pos) {
                    if (u32(pos) == 0x06054b50U && pos + 22U + u16(pos + 20) == count && u16(pos + 4) == 0 &&
                        u16(pos + 6) == 0 && u16(pos + 8) == u16(pos + 10)) {
                        const auto offset = std::uint64_t{u32(pos + 16)};
                        const auto length = std::uint64_t{u32(pos + 12)};
                        if (length == 0 || offset + length != start + pos)
                            throw VfsError(22, "invalid APK central directory");
                        const auto page = offset & ~std::uint64_t{kApi19MmapPageSize - 1};
                        if (size - page > UINT32_MAX) throw VfsError(27, "APK directory mapping too large");
                        const auto result = dispatcher_.memory_mappings.map(
                            {memory::GuestAddress{}, static_cast<std::uint32_t>(size - page), 1U, 1U, fd,
                             static_cast<std::uint32_t>(page / kApi19MmapPageSize)});
                        if (result < 0) throw VfsError(static_cast<int>(-result), "APK directory mmap failed");
                        mapped = true;
                        break;
                    }
                    if (pos == 0) break;
                }
            }
            if (!mapped) throw VfsError(22, "APK EOCD not found");
        } catch (const std::exception& error) {
            ledger_.RecordUnimplemented("asset.archive_directory_mapping", 0);
            if (logger_)
                logger_->Write(base::LogLevel::warn, "runtime.asset", "APK central directory mapping skipped", {},
                               {{"path", std::string(path)}, {"reason", std::string(error.what())}});
        }
        if (fd >= 0) filesystem_->Close(fd);
    }

    const GuestMemoryMappings& MemoryMappings() const noexcept { return dispatcher_.memory_mappings; }

    void ProtectGuestReadOnly(memory::GuestAddress address, std::uint32_t size) {
        const auto page = address_space_.PageSize();
        const auto mapped = (static_cast<std::uint64_t>(size) + page - 1U) & ~(page - 1U);
        address_space_.Protect({address, mapped}, memory::PageProtection::read);
    }

    void SetBitmapHooks(AndroidBitmapHooks hooks) { boundary_.SetBitmapHooks(hooks); }

    void SetDeviceLocaleProvider(std::function<DeviceLocale()> provider) {
        boundary_.SetDeviceLocaleProvider(std::move(provider));
    }

    void SetSurfaceHooks(AndroidSurfaceHooks hooks) { boundary_.SetSurfaceHooks(hooks); }

    void SetMotionEventLookup(AndroidMotionEventLookup lookup) { boundary_.SetMotionEventLookup(std::move(lookup)); }

    memory::GuestAddress AcquireSurfaceWindow(const AndroidSurfaceWindow& surface) {
        return boundary_.AcquireSurfaceWindow(surface);
    }

    void UpdateSurfaceWindow(const AndroidSurfaceWindow& surface) { boundary_.UpdateSurfaceWindow(surface); }

    void RetireSurfaceWindow(memory::GuestAddress identity) { boundary_.RetireSurfaceWindow(identity); }

    void SetSensorDirectory(std::shared_ptr<const AndroidSensorDirectory> directory,
                            std::shared_ptr<AndroidSensorSource> source) {
        boundary_.SetSensorDirectory(std::move(directory), std::move(source));
    }

    AndroidSensorQueues& SensorQueues() { return boundary_.SensorQueues(); }

    void SetAssetManagerHooks(AndroidAssetManagerHooks hooks) { boundary_.SetAssetManagerHooks(hooks); }

    void SetObbMountManager(std::shared_ptr<obb::ObbMountManager> manager) { obb_mounts_ = std::move(manager); }

    memory::GuestAddress RegisterAssetManager(std::shared_ptr<AndroidAssetManagerSource> source) {
        return boundary_.RegisterAssetManager(std::move(source));
    }

    std::shared_ptr<const AndroidAssetSource> ResolveAsset(memory::GuestAddress token) {
        return boundary_.ResolveAsset(token);
    }

    void UnregisterAssetManager(memory::GuestAddress manager) { boundary_.UnregisterAssetManager(manager); }

    memory::GuestAddress FindModuleExport(const std::size_t index, const std::string_view name) const {
        std::scoped_lock lock(dynamic_link_mutex_);
        if (index >= loaded_.link_namespace.modules.size())
            throw AndroidGuestProcessError("invalid native module index");
        const auto scope =
            loader::ExtendElf32LinkNamespace(loaded_.link_namespace, loaded_.link_namespace.modules[index].name, {})
                .scope;
        return loader::LookupElf32Symbol(loaded_.link_namespace, scope, name).address;
    }

    std::optional<memory::GuestAddress> FindLibraryExport(const std::string_view library,
                                                          const std::string_view symbol) const {
        std::scoped_lock lock(dynamic_link_mutex_);
        const auto& modules = loaded_.link_namespace.modules;
        const auto module = std::ranges::find_if(
            modules, [library](const auto& entry) { return entry.name == library || entry.dynamic.soname == library; });
        if (module == modules.end()) return std::nullopt;
        const auto scope = loader::ExtendElf32LinkNamespace(loaded_.link_namespace, module->name, {}).scope;
        try {
            const auto address = loader::LookupElf32Symbol(loaded_.link_namespace, scope, symbol).address;
            return address.Value() ? std::optional(address) : std::nullopt;
        } catch (const loader::LinkError&) {
            return std::nullopt;
        }
    }

    memory::GuestAddress GuestEnvironment() const noexcept { return guest_jni_.Environment(); }

    memory::GuestAddress GuestJavaVm() const noexcept { return guest_jni_.JavaVm(); }

    JniEnvironment& Environment() noexcept { return environment_; }

    JniClassRegistry& Classes() noexcept { return classes_; }

    JniInvocationEngine& Invocations() noexcept { return invocations_; }

    JniFieldStore& Fields() noexcept { return fields_; }

    JniNativeRegistry& Natives() noexcept { return natives_; }

    JniGuestObjectRegistry& Objects() noexcept { return objects_; }

    JniStringBackend& Strings() noexcept { return strings_; }

    void SetStringBackend(JniStringBackend* backend) noexcept { strings_.Bind(backend); }

    JniPrimitiveArrayStore& Arrays() noexcept { return arrays_; }

    dexvm::GuestMemoryRuntime& GuestMemory() noexcept { return guest_memory_; }

    JniDirectBufferHooks& DirectBuffers() noexcept { return direct_buffers_; }

    audio::JavaSoundPoolState& SoundPoolState() noexcept { return sound_pool_; }

    audio::JavaSoundPoolMixer& SoundPoolMixer() noexcept { return sound_pool_mixer_; }

    audio::EncodedMusicMixer& EncodedMusic() noexcept { return encoded_music_; }

    std::uint64_t OpenSlesCallbackDropCount() const noexcept { return open_sles_callbacks_.Dropped(); }
    audio::OpenSlesPcmMixer& PcmPlayback() noexcept { return boundary_.PcmPlayback(); }

    void SetAuxiliaryAudioMix(std::function<void(std::span<std::int64_t>, std::uint32_t)> mix) {
        std::scoped_lock lock(auxiliary_audio_mutex_);
        auxiliary_audio_mix_ = std::move(mix);
    }

    VirtualFileSystem* Filesystem() noexcept { return filesystem_; }

    net::GuestNetworkStack* Network() noexcept { return network_.get(); }

    const GuestCpuConfig& CpuConfig() const noexcept { return cpu_environment_.Config(); }

    const GuestMemorySnapshot& MemorySnapshot() const noexcept { return memory_snapshot_; }

    std::vector<GuestProcessEnvironmentEntry> ProcessEnvironmentEntries() const {
        constexpr std::size_t kMaximumEntryBytes = 4096U;
        constexpr std::size_t kMaximumTotalBytes = 64U * 1024U;
        const auto symbol = loader::LookupElf32Symbol(loaded_.link_namespace, "environ");
        const auto vector_address = memory::GuestAddress{address_space_.Read32(symbol.address)};
        if (vector_address.IsNull()) {
            throw AndroidGuestProcessError("guest process environ pointer is null");
        }
        std::vector<GuestProcessEnvironmentEntry> result;
        std::size_t total_bytes{};
        for (std::size_t index = 0; index <= GuestProcessEnvironment::kMaximumEntries; ++index) {
            const auto item =
                memory::GuestAddress{address_space_.Read32(vector_address.Add(index * sizeof(std::uint32_t)))};
            if (item.IsNull()) return result;
            if (index == GuestProcessEnvironment::kMaximumEntries) {
                throw AndroidGuestProcessError("guest process environ is not terminated");
            }
            const auto length = address_space_.CStringLength(item, kMaximumEntryBytes);
            total_bytes += length + 1U;
            if (total_bytes > kMaximumTotalBytes) {
                throw AndroidGuestProcessError("guest process environ exceeds its read boundary");
            }
            std::vector<std::byte> bytes(length);
            address_space_.Read(item, bytes);
            std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            const auto separator = text.find('=');
            if (separator == std::string::npos) continue;
            result.push_back({text.substr(0, separator), text.substr(separator + 1U)});
        }
        throw AndroidGuestProcessError("guest process environ is not terminated");
    }

    std::optional<std::string> ProcessEnvironmentValue(const std::string_view name) const {
        if (name.empty() || name.find('=') != std::string_view::npos) {
            return std::nullopt;
        }
        for (const auto& entry : ProcessEnvironmentEntries()) {
            if (entry.name == name) return entry.value;
        }
        return std::nullopt;
    }

    std::uint32_t InvokeJniOnLoad(const A32GuestCallFrame& call) {
        const auto pending = [&]() -> std::optional<JniObjectIdentity> {
            if (environment_.IsThreadAttached(call.thread_id)) {
                if (const auto metadata = environment_.PendingExceptionMetadata(call.thread_id))
                    return metadata->throwable;
            }
            return std::nullopt;
        };
        const auto before = pending();
        const auto result = Invoke(call).return_value;
        const auto after = pending();
        ValidateJniGuestLibraryOnLoadResult(result, after != before ? after : std::nullopt);
        return result;
    }

    void InitializeJniLibrary() {
        if (!running_) {
            throw AndroidGuestProcessError("guest JNI library cannot initialize in a stopped session");
        }
        if (jni_library_initialized_) {
            throw AndroidGuestProcessError("guest JNI library is already initialized");
        }
        const auto on_load = BuildJniGuestLibraryOnLoad(loaded_.link_namespace, root_module_, guest_jni_.JavaVm());
        if (on_load.has_value()) {
            Progress("guest-jni-onload");
            InvokeJniOnLoad(on_load->call);
        }
        jni_library_initialized_ = true;
        Progress("guest-jni-library-ready");
    }

    void OpenManagedSurface() { boundary_.OpenManagedSurface(); }

    void BindManagedSurfaceOnCallingThread() { boundary_.BindManagedSurfaceOnCallingThread(); }

    void ReleaseManagedSurfaceFromCallingThread() { boundary_.ReleaseManagedSurfaceFromCallingThread(); }

    bool ManagedSurfaceIsOpen() const noexcept { return boundary_.ManagedSurfaceIsOpen(); }

    std::string ManagedEglString(const std::uint32_t parameter) { return boundary_.ManagedEglString(parameter); }

    void OnEglThreadExit(std::uint64_t thread_id) noexcept { boundary_.OnEglThreadExit(thread_id); }
    void LatchManagedEglError(const std::uint64_t thread_id, const std::uint32_t error) {
        boundary_.LatchManagedEglError(thread_id, error);
    }

    std::uint32_t InvokeManagedGles(const gles::GlesApi api, const std::string_view name,
                                    const std::span<const std::uint32_t> arguments, const std::uint64_t thread_id) {
        return boundary_.InvokeManagedGles(api, name, arguments, thread_id);
    }

    std::uint32_t InvokeManagedGles(const gles::GlesApi api, const gles::GlesThunkId function,
                                    const std::span<const std::uint32_t> arguments, const std::uint64_t thread_id) {
        return boundary_.InvokeManagedGles(api, function, arguments, thread_id);
    }

    std::uint32_t InvokeManagedEgl(const std::string_view name, const std::span<const std::uint32_t> arguments,
                                   const std::uint64_t thread_id) {
        return boundary_.InvokeManagedEgl(name, arguments, thread_id);
    }

    gles::ExternalTextureContext UseExternalTexture(const gles::ExternalTextureCall& call) {
        return boundary_.UseExternalTexture(call);
    }

    void PresentManagedSurface() { boundary_.PresentManagedSurface(); }

    void CloseManagedSurface() { boundary_.CloseManagedSurface(); }

    memory::GuestAddress AllocateNativeActivityStorage(std::uint32_t size) {
        const auto page = address_space_.PageSize();
        const auto mapped = (static_cast<std::uint64_t>(size) + page - 1U) & ~(page - 1U);
        std::scoped_lock lock(temporary_mutex_);
        if (temporary_cursor_ + mapped > kTemporaryArenaEnd) throw std::bad_alloc{};
        const auto address = memory::GuestAddress{temporary_cursor_};
        address_space_.Map({address, mapped}, memory::PageProtection::read | memory::PageProtection::write);
        // ANativeActivity's address is also its exported identity. Retired
        // addresses must never dispatch commands to a later instance.
        temporary_cursor_ += static_cast<std::uint32_t>(mapped);
        return address;
    }

    void ReleaseNativeActivityStorage(memory::GuestAddress address, std::uint32_t size) {
        const auto page = address_space_.PageSize();
        const auto mapped = (static_cast<std::uint64_t>(size) + page - 1U) & ~(page - 1U);
        address_space_.Unmap({address, mapped});
    }

    void RegisterNativeActivity(NativeActivityBoundaryResources resources) {
        boundary_.RegisterNativeActivity(std::move(resources));
    }

    void UnregisterNativeActivity(memory::GuestAddress activity) { boundary_.UnregisterNativeActivity(activity); }

    memory::GuestAddress SetNativeActivityWindow(memory::GuestAddress activity, bool active,
                                                 std::optional<AndroidSurfaceWindow> surface) {
        return boundary_.SetNativeActivityWindow(activity, active, surface);
    }

    void SetNativeActivityInput(memory::GuestAddress activity, bool active) {
        boundary_.SetNativeActivityInput(activity, active);
    }

    void PushQueueInput(memory::GuestAddress queue, const AndroidBoundaryInput& input,
                        std::function<void(bool)> finish) {
        if (!running_) throw std::logic_error("process is not running");
        boundary_.PushQueueInput(queue, input, std::move(finish));
    }

    void PushInput(const AndroidBoundaryInput& input) {
        if (!running_) {
            throw AndroidGuestProcessError("Android guest call session is stopped");
        }
        boundary_.PushInput(input);
    }

    std::optional<AndroidBoundaryFrame> TakeLatestFrame() { return boundary_.TakeLatestFrame(); }

    void PublishSoftwareFrame(std::vector<std::uint8_t> rgba8) { boundary_.PublishSoftwareFrame(std::move(rgba8)); }

    void PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels) {
        boundary_.PublishSharedFrame(std::move(pixels));
    }

    void PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers) {
        boundary_.PublishLayeredFrame(std::move(layers));
    }

    void PublishBlankFrame(std::uint8_t alpha) { boundary_.PublishBlankFrame(alpha); }

    void SetFrameReadbackFilter(FrameReadbackFilter covered) { boundary_.SetFrameReadbackFilter(std::move(covered)); }

    void RecycleFrame(AndroidBoundaryFrame&& frame) { boundary_.RecycleFrame(std::move(frame)); }

    std::size_t RenderStereoAudio(const std::span<std::int16_t> output, const std::uint32_t sample_rate) {
        RethrowOpenSlesCallbackFailure();
        std::vector<std::int64_t> accumulator(output.size());
        sound_pool_mixer_.MixIntoAccumulator(accumulator, sample_rate);
        encoded_music_.MixIntoAccumulator(accumulator, sample_rate);
        static_cast<void>(boundary_.MixOpenSlesIntoAccumulator(accumulator, sample_rate));
        std::function<void(std::span<std::int64_t>, std::uint32_t)> extra;
        {
            std::scoped_lock lock(auxiliary_audio_mutex_);
            extra = auxiliary_audio_mix_;
        }
        if (extra) extra(accumulator, sample_rate);
        audio::SaturateStereoPcm16(accumulator, output);
        return output.size() / 2U;
    }

    std::size_t InterruptBlockingWaits() {
        return futex_table_.InterruptAll() + environment_.InterruptMonitorWaiters();
    }

    void BeginTeardown() noexcept {
        cleanup_requested_.store(true, std::memory_order_release);
        if (teardown_requested_.exchange(true, std::memory_order_acq_rel)) return;
        if (dispatcher_.signal_binding->runtime) dispatcher_.signal_binding->runtime->ShutdownTimers();
        if (execution_budget_) execution_budget_->BeginDrain();
        boundary_.ShutdownLoopers();
        boundary_.RetireGuestGraphics();
        static_cast<void>(boundary_.PcmPlayback().InterruptBlockingWaits());
        static_cast<void>(InterruptBlockingWaits());
        if (network_) network_->Stop();
    }

    void RunTeardownCleanup(const std::function<void()>& cleanup) { RunCleanup(cleanup, true); }

    void RunGracefulCleanup(const std::function<void()>& cleanup) { RunCleanup(cleanup, false); }

    std::uint64_t CleanupDeadlineNs() const noexcept { return cleanup_deadline_ns_.value_or(0); }

    void RunCleanup(const std::function<void()>& cleanup, const bool retired) {
        if (std::this_thread::get_id() != owner_thread_ ||
            (retired != teardown_requested_.load(std::memory_order_acquire)) || !running_ || NativeExitCode() ||
            !cleanup)
            throw AndroidGuestProcessError("teardown cleanup admission rejected");
        if (native_state_faulted_.load(std::memory_order_acquire))
            throw AndroidGuestProcessError("guest cleanup unavailable after a CPU fault");
        // Cooperative Activity callbacks still run in a live process and may
        // create Java/native workers. Only irreversible teardown closes admission.
        if (retired) cleanup_requested_.store(true, std::memory_order_release);
        if (!cleanup_deadline_ns_) cleanup_deadline_ns_ = hal::Clock::SteadyTimestampNs() + kCleanupWallBudgetNs;
        ++cleanup_depth_;
        try {
            CheckCleanupDeadline();
            cleanup();
            CheckCleanupDeadline();
        } catch (const A32GuestCallExit&) {
            --cleanup_depth_;
            throw;
        } catch (...) {
            --cleanup_depth_;
            if (!NativeExitCode()) teardown_cleanup_failed_ = true;
            throw;
        }
        --cleanup_depth_;
    }

    void CheckCleanupDeadline() const {
        if (cleanup_deadline_ns_ && hal::Clock::SteadyTimestampNs() >= *cleanup_deadline_ns_)
            throw A32GuestCallError("teardown cleanup wall-time budget exhausted");
    }

    std::optional<std::int32_t> NativeExitCode() const {
        const auto root = lifecycle_.State(kRootThreadId);
        if (root.status != GuestThreadStatus::running &&
            (root.exit_request.origin == GuestThreadExitOrigin::syscall_exit ||
             root.exit_request.origin == GuestThreadExitOrigin::syscall_exit_group))
            return root.exit_code;
        return std::nullopt;
    }

    std::optional<std::uint32_t> NativeTerminationSignal() const {
        const auto root = lifecycle_.State(kRootThreadId);
        if (root.status != GuestThreadStatus::running &&
            root.exit_request.origin == GuestThreadExitOrigin::signal_termination)
            return root.exit_request.signal_number;
        return std::nullopt;
    }

    bool Running() const noexcept { return running_; }

    bool ExitRequested() const noexcept { return process_state_.ExitRequested(); }

    std::size_t ApplicationModuleCount() const noexcept { return application_module_count_; }

    std::size_t LoadedGuestModuleCount() const noexcept { return loaded_.modules.size(); }

    std::size_t AttachedJniThreadCount() const { return java_vm_.AttachedThreadCount(); }

    bool HasLoadedModule(const std::string_view name) const {
        std::scoped_lock lock(dynamic_link_mutex_);
        return HasLoadedModuleLocked(name);
    }

    void
    SetNativeLibraryLoadHandler(std::function<AndroidGuestApplicationLoad(std::string_view, std::uint64_t)> handler) {
        std::scoped_lock load_lock(native_load_mutex_);
        if (!handler || native_library_load_)
            throw std::logic_error("native library source handler must be installed exactly once");
        native_library_load_ = std::move(handler);
    }

    void InitializeDynamicModule(const std::size_t index, const std::uint64_t thread_id,
                                 std::vector<std::string>& initialized) {
        if (const auto failed = constructor_failures_.find(index); failed != constructor_failures_.end())
            std::rethrow_exception(failed->second);
        if (!constructors_started_.insert(index).second) return;
        try {
            std::vector<std::size_t> dependencies;
            std::string name;
            std::optional<GuestLifecycleModule> lifecycle_module;
            {
                std::scoped_lock lock(dynamic_link_mutex_);
                const auto& module = loaded_.link_namespace.modules.at(index);
                name = module.name;
                for (const auto& needed : module.dynamic.needed) {
                    const auto dependency =
                        loader::ExtendElf32LinkNamespace(loaded_.link_namespace, needed, {}).scope.root_module;
                    dependencies.push_back(dependency);
                }
                for (const auto& item : lifecycle_modules_)
                    if (item.module_index == index) {
                        lifecycle_module = item;
                        break;
                    }
            }
            for (const auto dependency : dependencies)
                InitializeDynamicModule(dependency, thread_id, initialized);
            if (lifecycle_module) {
                // Copy the lifecycle record before invoking guest: recursive loads
                // can grow and reallocate the process lifecycle vectors.
                const std::array modules{*lifecycle_module};
                const std::array order{index};
                const auto plan = BuildGuestInitializationPlan(modules, order);
                ExecuteGuestLifecycle(plan, [this, thread_id](const GuestLifecycleCall& call) {
                    A32GuestCallFrame frame{call.address, {}, {}};
                    frame.thread_id = thread_id;
                    static_cast<void>(Invoke(frame));
                });
                std::scoped_lock lock(dynamic_link_mutex_);
                guest_load_order_.push_back(index);
                initialized.push_back(name);
            }
        } catch (...) {
            // Guest constructors can have escaped pointers/threads/side effects.
            // Preserve the original fault and never retry them as fresh loads.
            constructor_failures_[index] = std::current_exception();
            throw;
        }
    }

    AndroidGuestApplicationLoad
    LoadApplicationModules(const std::string_view root_module,
                           const std::span<const AndroidGuestApplicationModuleSource> sources,
                           const std::uint64_t thread_id) {
        // Outside an active guest call, admit the root CPU before taking the
        // linker operation gate, matching Invoke -> dlopen lock order.
        std::unique_lock<std::recursive_mutex> root_call_lock;
        if (thread_id == kRootThreadId && !active_guest_calls.contains(this))
            root_call_lock = std::unique_lock<std::recursive_mutex>(guest_call_mutex_);
        std::scoped_lock load_lock(native_load_mutex_);
        if (cleanup_requested_.load(std::memory_order_acquire))
            throw AndroidGuestProcessError("new guest module rejected during teardown");
        if (!running_ || root_module.empty()) {
            throw AndroidGuestProcessError("dynamic application load request is incomplete");
        }

        loader::Elf32LoadedModuleExtension extension;
        std::vector<std::string> initialization_names;
        std::size_t root_module_index{};
        {
            std::scoped_lock lock(dynamic_link_mutex_);
            std::vector<AndroidGuestApplicationModuleSource> missing_sources;
            missing_sources.reserve(sources.size());
            for (const auto& source : sources) {
                if (!HasLoadedModuleLocked(source.name)) {
                    missing_sources.push_back(source);
                }
            }
            auto inputs = AssignDynamicLoadBiases(missing_sources);
            const auto old_namespace_size = loaded_.link_namespace.modules.size();
            const auto& profile = SelectBionicProfile(api_);
            extension = loader::ExtendElf32ModuleNamespace(
                loaded_.link_namespace, root_module, inputs, address_space_,
                [&profile, this](const loader::Elf32LinkNamespace& link_namespace, const std::string_view root,
                                 const std::span<const loader::Elf32LinkModule> modules) {
                    return ExtendBionicLinkNamespace(profile, link_namespace, root, modules, boundary_.Symbols());
                });
            root_module_index = extension.link_extension.scope.root_module;
            for (std::size_t index = 0; index < inputs.size(); ++index) {
                const auto namespace_index = old_namespace_size + index;
                const auto& source = missing_sources[index];
                WarnUnmappedArmExidx(logger_, source.name, extension.modules[index]);
                module_paths_.emplace(source.name,
                                      source.guest_path.empty() ? "/data/app-lib/" + source.name : source.guest_path);
                lifecycle_modules_.push_back(
                    {namespace_index, inputs[index].load_bias, extension.modules[index].lifecycle});
            }
            for (std::size_t index = old_namespace_size; index < extension.link_extension.link_namespace.modules.size();
                 ++index) {
                const auto& module = extension.link_extension.link_namespace.modules[index];
                if (IsAndroidBoundaryLibrary(profile.api, module.name)) {
                    module_paths_.emplace(module.name, "/system/lib/" + module.name);
                }
            }
            loaded_.link_namespace = extension.link_extension.link_namespace;
            dynamic_modules_.insert(dynamic_modules_.end(), std::make_move_iterator(extension.modules.begin()),
                                    std::make_move_iterator(extension.modules.end()));
            application_module_count_ += inputs.size();
        }

        InitializeDynamicModule(root_module_index, thread_id, initialization_names);
        std::scoped_lock lock(dynamic_link_mutex_);
        const auto& module = loaded_.link_namespace.modules.at(root_module_index);
        std::optional<memory::GuestRange> range;
        if (!module.load_ranges.empty()) {
            const auto start = std::ranges::min(module.load_ranges, {}, &memory::GuestRange::Start).Start();
            const auto end = std::ranges::max(module.load_ranges, {}, &memory::GuestRange::EndExclusive).EndExclusive();
            range.emplace(start, end - start.Value());
        }
        return {root_module_index, std::move(initialization_names), module.load_bias, range};
    }

    std::optional<std::uint32_t> InitializeExplicitJniLibrary(const std::string_view root_module,
                                                              const std::uint64_t thread_id) {
        std::optional<JniGuestLibraryOnLoad> on_load;
        {
            std::scoped_lock lock(dynamic_link_mutex_);
            on_load = BuildJniGuestLibraryOnLoad(loaded_.link_namespace, root_module, guest_jni_.JavaVm());
        }
        if (!on_load.has_value()) return std::nullopt;
        on_load->call.thread_id = thread_id;
        return InvokeJniOnLoad(on_load->call);
    }

    std::optional<AndroidGuestMovieRequest> LatestMovieRequest() const { return movie_state_.Latest(); }

    std::shared_ptr<debug::DiagnosticState> Diagnostics() const { return diagnostics_; }

    std::optional<base::GpuStats> TryStats() const { return boundary_.TryStats(); }

    bool IsNativeThreadWaiting(std::uint64_t thread) const {
        const auto snapshot = futex_table_.TrySnapshot();
        for (const auto& address : snapshot.addresses)
            for (const auto& waiter : address.waiters)
                if (waiter.thread_id == thread) return true;
        return false;
    }

    bool IsGuestThreadLive(const std::uint64_t thread) const {
        try {
            return lifecycle_.State(thread).status != GuestThreadStatus::exited;
        } catch (const GuestThreadLifecycleError&) {
            return false;
        }
    }

    std::optional<memory::MemoryStatistics> TryMemorySnapshot() const { return address_space_.TrySnapshot(); }

    std::optional<std::vector<cpu::CpuCacheSnapshot>> TryCpuSnapshot() const {
        return execution_context_->TrySnapshot();
    }

    base::GpuStats Stats() const { return boundary_.Stats(); }

    std::vector<base::GpuRenderTarget> RenderTargets() const { return boundary_.RenderTargets(); }

    std::vector<base::CapabilityWarningHit> CapabilityWarnings() const { return ledger_.Warnings(); }

    std::vector<base::UnimplementedHit> Unimplemented() const { return ledger_.Unimplemented(); }

    std::optional<std::vector<base::UnimplementedHit>> TryUnimplemented(std::size_t limit) const {
        return ledger_.TryUnimplemented(limit);
    }

    base::GpuCapabilities Capabilities() const { return boundary_.Capabilities(); }

    std::vector<base::GpuTraceEntry> Trace(const std::string_view filter, const std::size_t limit) const {
        return boundary_.Trace(filter, limit);
    }

    std::optional<std::vector<base::GpuTraceEntry>> TryGlesTrace(const std::size_t limit) const {
        return boundary_.TryTrace(limit);
    }

private:
    [[nodiscard]] bool HasLoadedModuleLocked(const std::string_view name) const {
        return std::ranges::any_of(loaded_.link_namespace.modules, [name](const loader::Elf32LinkModule& module) {
            return module.name == name || (module.dynamic.soname.has_value() && *module.dynamic.soname == name);
        });
    }

    [[nodiscard]] std::vector<loader::Elf32ModuleInput>
    AssignDynamicLoadBiases(const std::span<const AndroidGuestApplicationModuleSource> sources) {
        constexpr std::uint64_t kFirstDynamicBias = 0x30000000U;
        constexpr std::uint64_t kLoadAlignment = 0x10000U;
        const auto align_up = [](const std::uint64_t value) {
            return (value + kLoadAlignment - 1U) & ~(kLoadAlignment - 1U);
        };
        // Even one range per guest page must fit; the default metadata limit
        // must not make dynamic loading fail for fragmented address spaces.
        const auto mappings = address_space_.DescribeMappings(memory::kGuestPageCount);
        auto occupied = address_space_.ReservedWindows();
        occupied.reserve(occupied.size() + mappings.size() + sources.size() * 2U);
        for (const auto& mapping : mappings) {
            occupied.push_back(mapping.range);
        }
        std::vector<loader::Elf32ModuleInput> result;
        result.reserve(sources.size());
        std::set<std::string, std::less<>> names;
        std::uint64_t cursor = kFirstDynamicBias;
        for (const auto& source : sources) {
            if (source.name.empty() || source.image.empty() || !names.insert(source.name).second) {
                throw AndroidGuestProcessError("dynamic application module source is invalid or duplicate: " +
                                               source.name);
            }
            const auto image = loader::ParseElf32Arm(source.image);
            if (image.type != loader::Elf32ImageType::shared_object) {
                throw AndroidGuestProcessError("dynamic application module is not ET_DYN: " + source.name);
            }
            bool assigned{};
            while (!assigned) {
                if (cursor >= kBionicHleThunkBegin || cursor > std::numeric_limits<std::uint32_t>::max()) {
                    throw AndroidGuestProcessError("dynamic application module address space is exhausted");
                }
                const auto bias = memory::GuestAddress{static_cast<std::uint32_t>(cursor)};
                const auto plan = loader::BuildElf32LoadPlan(image, bias, address_space_.PageSize());
                std::uint64_t next_cursor = cursor;
                bool collision{};
                for (const auto& region : plan.regions) {
                    next_cursor = std::max(next_cursor, region.range.EndExclusive());
                    for (const auto& used : occupied) {
                        if (!region.range.Overlaps(used)) continue;
                        collision = true;
                        next_cursor = std::max(next_cursor, used.EndExclusive());
                    }
                }
                if (collision) {
                    cursor = align_up(next_cursor + kLoadAlignment);
                    continue;
                }
                result.push_back({source.name, source.image, bias});
                for (const auto& region : plan.regions) {
                    occupied.push_back(region.range);
                }
                cursor = align_up(next_cursor + kLoadAlignment);
                assigned = true;
            }
        }
        return result;
    }

    memory::AddressSpace address_space_;
    // Declared after address_space_: provider revocation precedes memory teardown,
    // including constructor failure. Callback captures only the address space.
    std::unique_ptr<VfsGeneratedFileRegistration> proc_kernel_config_;
    std::unique_ptr<VfsGeneratedFileRegistration> proc_maps_;
    std::unique_ptr<VfsGeneratedFileRegistration> proc_cmdline_;
    std::unique_ptr<VfsGeneratedFileRegistration> proc_limits_;
    std::vector<std::unique_ptr<VfsGeneratedFileRegistration>> proc_inotify_;
    std::unique_ptr<VfsCharacterDeviceRegistration> urandom_, random_, zero_, null_;
    GuestCpuEnvironment cpu_environment_;
    GuestMemorySnapshot memory_snapshot_;
    memory::CheckedMemoryBus memory_bus_{address_space_};
    // Shared media service must outlive OpenSL players and their prepare tasks.
    audio::EncodedMusicMixer encoded_music_;
    std::shared_ptr<base::WaitEvent> looper_event_ = std::make_shared<base::WaitEvent>();
    std::mutex deadline_mutex_;
    std::function<std::uint64_t(std::uint64_t)> looper_deadline_;
    AndroidBoundaryHle boundary_;
    GuestJniAbi guest_jni_;
    base::CapabilityLedger ledger_;
    // Outlives the dispatcher handlers that reference it; ~Impl() stops its
    // command threads once guest threads have stopped.
    std::unique_ptr<VirtualProcessKernel> virtual_processes_;
    A32SyscallDispatcher dispatcher_;
    const GuestModuleLocator module_locator_ = [this](memory::GuestAddress address) {
        std::scoped_lock lock(dynamic_link_mutex_);
        return loader::DescribeElf32ModuleAddress(loaded_.link_namespace, address);
    };
    JniGuestCallDispatcher jni_dispatcher_;
    JniEnvironment environment_;
    JniClassRegistry classes_;
    JniInvocationEngine invocations_;
    JniFieldStore fields_;
    JniGuestObjectRegistry objects_;
    audio::JavaSoundPoolState sound_pool_;
    audio::JavaSoundPoolMixer sound_pool_mixer_;
    std::mutex auxiliary_audio_mutex_;
    std::function<void(std::span<std::int64_t>, std::uint32_t)> auxiliary_audio_mix_;
    FrameworkScreenPolicyState screen_policy_;
    AndroidGuestProcessState process_state_;
    AndroidGuestPlatformState platform_state_;
    GuestJavaPayloadProvider array_payload_{address_space_, ledger_};
    ProcessStringBackend strings_;
    AndroidGuestMovieState movie_state_;
    AndroidGuestLegacyMediaState media_state_;
    JniPrimitiveArrayStore arrays_{array_payload_};
    JniNativeRegistry natives_;
    dexvm::GuestMemoryAccess direct_memory_access_;
    std::mutex temporary_mutex_;
    std::vector<memory::GuestRange> temporary_free_;
    std::uint32_t temporary_cursor_{kTemporaryArenaBegin};
    dexvm::GuestMemoryRuntime guest_memory_;
    JniDirectBufferHooks direct_buffers_;
    JniGuestHeapHooks guest_heap_;
    JniJavaVm java_vm_;
    hal::RealtimeClock clock_;
    cpu::FutexTable futex_table_;
    GuestThreadLifecycle lifecycle_;
    std::vector<GuestVmaAnnotation> vma_annotations_;
    std::mutex vma_mutex_;
    std::shared_ptr<cpu::ExecutionBudget> execution_budget_ = cpu_environment_.MakeExecutionBudget();
    std::shared_ptr<cpu::GuestExecutionContext> execution_context_ =
        std::make_shared<cpu::GuestExecutionContext>(kGuestProcessorMaximum, execution_budget_);
    cpu::GuestThreadGroup threads_;
    detail::NestedGuestCpuPool nested_guest_cpus_;
    std::function<std::uint64_t()> monotonic_nanos_;
    std::function<void(std::chrono::nanoseconds)> native_sleep_observer_;
    const GuestMmapLayout mmap_layout_;
    VirtualFileSystem* filesystem_{};
    std::shared_ptr<obb::ObbMountManager> obb_mounts_;
    // The guest socket stack and, online, its host egress. Sockets are VFS
    // descriptors, so the stack must not outlive *filesystem_.
    std::unique_ptr<hal::HostNetwork> host_network_;
    std::unique_ptr<net::GuestNetworkStack> network_;
    std::int64_t wall_epoch_millis_{kAndroidWallEpochMillis};
    base::Logger* logger_{};
    std::shared_ptr<const GuestProcessEnvironment> initial_environment_;
    std::unique_ptr<FrameworkDirectAssetHle> direct_assets_;
    std::unique_ptr<GuestCloneThreadRuntime> clone_runtime_;
    std::unique_ptr<cpu::GuestCpu> root_cpu_;
    // Serializes use of the root guest executor. Same-thread JNI reentry gets
    // an isolated CPU whose stack begins below the suspended caller SP, so a
    // nested JNI_OnLoad cannot overwrite the outer register/stack frame.
    std::recursive_mutex guest_call_mutex_;
    std::mutex open_sles_callback_mutex_;
    std::condition_variable open_sles_callback_ready_;
    OpenSlesCallbackQueue open_sles_callbacks_;
    std::exception_ptr open_sles_callback_failure_;
    std::jthread open_sles_callback_thread_;
    bool open_sles_callback_stopping_{};
    bool open_sles_callback_memory_reserved_{};
    std::mutex dexvm_threads_mutex_;
    std::unordered_map<std::uint64_t, std::shared_ptr<DexVmThreadContext>> dexvm_threads_;
    loader::Elf32LoadedNamespace loaded_;

    struct DynamicLinkHandle final {
        memory::GuestAddress handle;
        std::string library;
        std::optional<loader::Elf32LinkScope> scope;
        std::optional<detail::Api19LinkerView> view;
        std::uint32_t references{};
        bool boundary{};
        bool open{};
    };

    static constexpr std::uint32_t kRtldDefault = 0xffffffffU;
    std::vector<DynamicLinkHandle> dynamic_link_handles_;
    std::map<std::string, std::string, std::less<>> module_paths_;
    std::map<std::string, memory::GuestAddress, std::less<>> linker_names_;
    memory::GuestAddress next_dynamic_link_view_{guest_layout::kLinkerViews.Start().Value()};
    std::vector<loader::Elf32LoadedModule> dynamic_modules_;
    std::string root_module_;
    Api19GuestProcessMemory process_memory_;
    std::vector<GuestLifecycleModule> lifecycle_modules_;
    std::vector<std::size_t> guest_load_order_;
    std::uint64_t maximum_ticks_{};
    std::atomic<bool> teardown_requested_{false};
    std::atomic<bool> cleanup_requested_{false};
    std::atomic<bool> native_state_faulted_{false};
    std::atomic_flag native_fault_claimed_ = ATOMIC_FLAG_INIT;
    std::array<char, 8192> native_fault_record_{};
    std::size_t native_fault_record_size_{};
    const std::thread::id owner_thread_{std::this_thread::get_id()};
    std::size_t cleanup_depth_{};
    std::uint64_t cleanup_ticks_remaining_{maximum_ticks_};
    static constexpr std::uint64_t kCleanupWallBudgetNs = UINT64_C(2000000000);
    std::optional<std::uint64_t> cleanup_deadline_ns_;
    bool teardown_cleanup_failed_{};
    bool native_workers_quiesced_{};
    std::exception_ptr native_workers_failure_;
    std::function<void(std::string_view)> progress_;
    A32GuestCallSliceObserver slice_observer_;
    std::optional<std::thread::id> slice_observer_thread_;
    std::shared_ptr<debug::DiagnosticState> diagnostics_;
    std::uint32_t api_{19};
    std::size_t application_module_count_{};
    bool jni_library_initialized_{};
    bool running_{};
    mutable std::mutex dynamic_link_mutex_;
    std::recursive_mutex native_load_mutex_;
    std::function<AndroidGuestApplicationLoad(std::string_view, std::uint64_t)> native_library_load_;
    std::set<std::size_t> constructors_started_;
    std::map<std::size_t, std::exception_ptr> constructor_failures_;
    // Retires first, including partial construction: callbacks borrow Clock/lifecycle.
    std::optional<GuestSignalTimerScope> signal_timer_scope_;

public:
    [[nodiscard]] std::optional<memory::GuestAddress>
    ResolveNative(NativeMethodBinding& method, const std::optional<JniObjectIdentity> identity, bool& registered) {
        // Snapshot before resolution. A concurrent write must leave this result stale.
        const auto generation = natives_.Generation();
        std::size_t modules;
        {
            std::scoped_lock lock(dynamic_link_mutex_);
            modules = loaded_.link_namespace.modules.size();
            if (!method.target_.IsNull() && method.generation_ == generation && method.modules_ == modules &&
                method.identity_ == identity) {
                registered = method.registered_;
                return method.target_;
            }
        }

        std::optional<memory::GuestAddress> target;
        if (identity) {
            // Class hooks may enter the VM. Never call them under the linker lock.
            static_cast<void>(Classes().ClassName(*identity));
            registered = true;
            target = natives_.Resolve(*identity, method.name, method.descriptor);
            registered = target.has_value();
        }
        std::scoped_lock lock(dynamic_link_mutex_);
        if (!target) target = FindNativeExport(method.class_name, method.name, method.descriptor);
        if (target) {
            method.target_ = *target;
            method.registered_ = registered;
            method.identity_ = identity;
            method.modules_ = modules;
            method.generation_ = generation;
        }
        return target;
    }

private:
    [[nodiscard]] std::optional<memory::GuestAddress> FindNativeExport(const std::string_view class_name,
                                                                       const std::string_view method_name,
                                                                       const std::string_view descriptor) const {
        const auto names = BuildJniNativeExportNames(class_name, method_name, descriptor);
        const auto& modules = loaded_.link_namespace.modules;
        for (const auto* candidate : {&names.long_name, &names.short_name}) {
            for (const auto& module : modules) {
                for (std::size_t index = 0; index < module.symbols.symbols.size(); ++index) {
                    const auto& symbol = module.symbols.symbols[index];
                    if (symbol.name != *candidate || !symbol.IsExported()) {
                        continue;
                    }
                    const auto target = loader::Elf32SymbolRuntimeAddress(module, symbol);
                    return target;
                }
            }
        }
        return std::nullopt;
    }
};

std::unique_ptr<AndroidGuestProcess> AndroidGuestProcess::Start(const AndroidGuestProcessRequest& request) {
    try {
        return std::unique_ptr<AndroidGuestProcess>(
            new AndroidGuestProcess(std::make_unique<Impl>(RootlessStartup(request))));
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const A32GuestHostCallError&) {
        throw;
    } catch (const AndroidGuestProcessError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestProcessError("Android guest process startup failed: " + std::string(error.what()));
    }
}

std::unique_ptr<AndroidGuestProcess> AndroidGuestProcess::StartLegacy(const AndroidGuestCallSessionRequest& request) {
    return std::unique_ptr<AndroidGuestProcess>(
        new AndroidGuestProcess(std::make_unique<Impl>(LegacyStartup(request))));
}

AndroidGuestProcess::AndroidGuestProcess(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

AndroidGuestProcess::~AndroidGuestProcess() = default;

A32GuestCallResult AndroidGuestProcess::Invoke(const A32GuestCallFrame& frame) {
    try {
        return impl_->Invoke(frame);
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const A32GuestHostCallError&) {
        throw;
    } catch (const AndroidGuestProcessError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestProcessError("Android guest invocation failed: " + std::string(error.what()));
    }
}

std::optional<A32GuestCallResult> AndroidGuestProcess::TryInvokeNative(NativeMethodBinding& method,
                                                                       const std::optional<JniObjectIdentity> identity,
                                                                       A32GuestCallFrame frame) {
    bool registered = false;
    try {
        const auto target = impl_->ResolveNative(method, identity, registered);
        if (!target) return std::nullopt;
        frame.target = *target;
        if (registered) return impl_->Invoke(frame);
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const A32GuestHostCallError&) {
        throw;
    } catch (const std::exception& error) {
        if (!registered) throw;
        throw AndroidGuestProcessError("registered JNI native invocation failed:\n"
                                       "  class=" +
                                       impl_->Classes().ClassName(*identity) + "\n  method=" + method.name +
                                       "\n  descriptor=" + method.descriptor +
                                       "\n  guest_thread=" + std::to_string(frame.thread_id) + "\n  cause:\n" +
                                       IndentDiagnostic(error.what(), "    "));
    }
    return Invoke(frame);
}

void AndroidGuestProcess::PrepareDexVmThread(const std::uint64_t thread_id, const std::uint32_t allocation_slot) {
    impl_->PrepareDexVmThread(thread_id, allocation_slot);
}

void AndroidGuestProcess::QuiesceNativeWorkers() {
    impl_->QuiesceNativeWorkers();
}

void AndroidGuestProcess::RunTeardownCleanup(const std::function<void()>& cleanup) {
    impl_->RunTeardownCleanup(cleanup);
}

void AndroidGuestProcess::RunGracefulCleanup(const std::function<void()>& cleanup) {
    impl_->RunGracefulCleanup(cleanup);
}

std::uint64_t AndroidGuestProcess::CleanupDeadlineNs() const noexcept {
    return impl_->CleanupDeadlineNs();
}

std::optional<std::int32_t> AndroidGuestProcess::NativeExitCode() const {
    return impl_->NativeExitCode();
}

std::optional<std::uint32_t> AndroidGuestProcess::NativeTerminationSignal() const {
    return impl_->NativeTerminationSignal();
}

void AndroidGuestProcess::RethrowAsyncFailure() {
    impl_->RethrowAsyncFailure();
}

memory::GuestAddress AndroidGuestProcess::PrepareThreadLooper(std::uint64_t tid) {
    return impl_->PrepareThreadLooper(tid);
}

void AndroidGuestProcess::ReleaseDexVmThread(const std::uint64_t thread_id) noexcept {
    impl_->ReleaseDexVmThread(thread_id);
}

dexvm::GuestMemoryAccess AndroidGuestProcess::GuestMemoryAccess() const {
    return impl_->GuestMemoryAccess();
}

const GuestMemoryMappings& AndroidGuestProcess::MemoryMappings() const noexcept {
    return impl_->MemoryMappings();
}

void AndroidGuestProcess::MapApplicationArchiveDirectory(const std::string_view path) {
    impl_->MapApplicationArchiveDirectory(path);
}

void AndroidGuestProcess::ProtectGuestReadOnly(memory::GuestAddress address, std::uint32_t size) {
    impl_->ProtectGuestReadOnly(address, size);
}

memory::GuestAddress AndroidGuestProcess::FindModuleExport(const std::size_t index, const std::string_view name) const {
    return impl_->FindModuleExport(index, name);
}

std::optional<memory::GuestAddress> AndroidGuestProcess::FindLibraryExport(std::string_view library,
                                                                           std::string_view symbol) const {
    return impl_->FindLibraryExport(library, symbol);
}

std::optional<GuestNativeHeapStats> AndroidGuestProcess::QueryNativeHeap(std::uint64_t thread_id,
                                                                         std::uint64_t context_token) {
    const auto mallinfo = FindLibraryExport("libc.so", "mallinfo");
    if (!mallinfo) return std::nullopt;

    // ARM AAPCS passes the result address in r0 for Bionic's ten-word struct mallinfo.
    std::vector<std::byte> result;
    (void)GuestMemory().WithTemporaryGuestMemory(
        std::array<std::byte, 40>{}, true,
        [&](memory::GuestAddress buffer) {
            A32GuestCallFrame frame;
            frame.target = *mallinfo;
            frame.registers[0] = buffer.Value();
            frame.thread_id = thread_id;
            frame.context_token = context_token;
            return Invoke(frame).return_value;
        },
        &result);
    const auto word = [&](std::size_t offset) {
        std::uint32_t value{};
        for (std::size_t i = 0; i < 4; ++i)
            value |= std::to_integer<std::uint32_t>(result[offset + i]) << (8U * i);
        return value;
    };
    return GuestNativeHeapStats{word(20), word(28), word(32)};  // usmblks, uordblks, fordblks
}

memory::GuestAddress AndroidGuestProcess::GuestEnvironment() const noexcept {
    return impl_->GuestEnvironment();
}

memory::GuestAddress AndroidGuestProcess::GuestJavaVm() const noexcept {
    return impl_->GuestJavaVm();
}

JniEnvironment& AndroidGuestProcess::Environment() noexcept {
    return impl_->Environment();
}

JniClassRegistry& AndroidGuestProcess::Classes() noexcept {
    return impl_->Classes();
}

JniInvocationEngine& AndroidGuestProcess::Invocations() noexcept {
    return impl_->Invocations();
}

JniFieldStore& AndroidGuestProcess::Fields() noexcept {
    return impl_->Fields();
}

JniNativeRegistry& AndroidGuestProcess::Natives() noexcept {
    return impl_->Natives();
}

JniGuestObjectRegistry& AndroidGuestProcess::Objects() noexcept {
    return impl_->Objects();
}

void AndroidGuestProcess::SetStringBackend(JniStringBackend* backend) noexcept {
    impl_->SetStringBackend(backend);
}

JniStringBackend& AndroidGuestProcess::Strings() noexcept {
    return impl_->Strings();
}

JniPrimitiveArrayStore& AndroidGuestProcess::Arrays() noexcept {
    return impl_->Arrays();
}

dexvm::GuestMemoryRuntime& AndroidGuestProcess::GuestMemory() noexcept {
    return impl_->GuestMemory();
}

audio::JavaSoundPoolState& AndroidGuestProcess::SoundPoolState() noexcept {
    return impl_->SoundPoolState();
}

audio::JavaSoundPoolMixer& AndroidGuestProcess::SoundPoolMixer() noexcept {
    return impl_->SoundPoolMixer();
}

audio::EncodedMusicMixer& AndroidGuestProcess::EncodedMusic() noexcept {
    return impl_->EncodedMusic();
}

std::uint64_t AndroidGuestProcess::OpenSlesCallbackDropCount() const noexcept {
    return impl_->OpenSlesCallbackDropCount();
}

audio::OpenSlesPcmMixer& AndroidGuestProcess::PcmPlayback() noexcept {
    return impl_->PcmPlayback();
}

void AndroidGuestProcess::SetAuxiliaryAudioMix(std::function<void(std::span<std::int64_t>, std::uint32_t)> mix) {
    impl_->SetAuxiliaryAudioMix(std::move(mix));
}

VirtualFileSystem* AndroidGuestProcess::Filesystem() noexcept {
    return impl_->Filesystem();
}

net::GuestNetworkStack* AndroidGuestProcess::Network() noexcept {
    return impl_->Network();
}

GuestThreadLifecycle& AndroidGuestProcess::ThreadState() noexcept {
    return impl_->ThreadState();
}

VirtualProcessKernel& AndroidGuestProcess::VirtualProcesses() noexcept {
    return impl_->VirtualProcesses();
}

void AndroidGuestProcess::PublishSystemProperties(
    const std::span<const std::pair<std::string, std::string>> properties) {
    impl_->PublishSystemProperties(properties);
}

const GuestCpuConfig& AndroidGuestProcess::CpuConfig() const noexcept {
    return impl_->CpuConfig();
}

const GuestMemorySnapshot& AndroidGuestProcess::MemorySnapshot() const noexcept {
    return impl_->MemorySnapshot();
}

void AndroidGuestProcess::WriteStandardStream(const bool error, const std::span<const std::byte> bytes,
                                              const std::uint64_t thread) {
    impl_->LogGuestIo({error ? GuestIoStream::stderr_stream : GuestIoStream::stdout_stream,
                       error ? "stderr" : "stdout",
                       {bytes.begin(), bytes.end()},
                       thread});
}

std::optional<std::string> AndroidGuestProcess::ProcessEnvironmentValue(const std::string_view name) const {
    return impl_->ProcessEnvironmentValue(name);
}

std::vector<GuestProcessEnvironmentEntry> AndroidGuestProcess::ProcessEnvironmentEntries() const {
    return impl_->ProcessEnvironmentEntries();
}

void AndroidGuestProcess::InitializeJniLibrary() {
    try {
        impl_->InitializeJniLibrary();
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const AndroidGuestProcessError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestProcessError("guest JNI library initialization failed: " + std::string(error.what()));
    }
}

void AndroidGuestProcess::OpenManagedSurface() {
    impl_->OpenManagedSurface();
}

void AndroidGuestProcess::BindManagedSurfaceOnCallingThread() {
    impl_->BindManagedSurfaceOnCallingThread();
}

void AndroidGuestProcess::ReleaseManagedSurfaceFromCallingThread() {
    impl_->ReleaseManagedSurfaceFromCallingThread();
}

bool AndroidGuestProcess::ManagedSurfaceIsOpen() const noexcept {
    return impl_->ManagedSurfaceIsOpen();
}

std::string AndroidGuestProcess::ManagedEglString(const std::uint32_t parameter) {
    return impl_->ManagedEglString(parameter);
}

void AndroidGuestProcess::OnEglThreadExit(std::uint64_t thread_id) noexcept {
    impl_->OnEglThreadExit(thread_id);
}

void AndroidGuestProcess::LatchManagedEglError(const std::uint64_t thread_id, const std::uint32_t error) {
    impl_->LatchManagedEglError(thread_id, error);
}

gles::ExternalTextureContext AndroidGuestProcess::UseExternalTexture(const gles::ExternalTextureCall& call) {
    return impl_->UseExternalTexture(call);
}

std::uint32_t AndroidGuestProcess::InvokeManagedGles(const gles::GlesApi api, const std::string_view name,
                                                     const std::span<const std::uint32_t> arguments,
                                                     const std::uint64_t thread_id) {
    return impl_->InvokeManagedGles(api, name, arguments, thread_id);
}

std::uint32_t AndroidGuestProcess::InvokeManagedGles(const gles::GlesApi api, const gles::GlesThunkId function,
                                                     const std::span<const std::uint32_t> arguments,
                                                     const std::uint64_t thread_id) {
    return impl_->InvokeManagedGles(api, function, arguments, thread_id);
}

std::uint32_t AndroidGuestProcess::InvokeManagedEgl(const std::string_view name,
                                                    const std::span<const std::uint32_t> arguments,
                                                    const std::uint64_t thread_id) {
    return impl_->InvokeManagedEgl(name, arguments, thread_id);
}

void AndroidGuestProcess::PresentManagedSurface() {
    impl_->PresentManagedSurface();
}

void AndroidGuestProcess::CloseManagedSurface() {
    impl_->CloseManagedSurface();
}

void AndroidGuestProcess::PushInput(const AndroidBoundaryInput& input) {
    impl_->PushInput(input);
}

void AndroidGuestProcess::PushQueueInput(memory::GuestAddress queue, const AndroidBoundaryInput& input,
                                         std::function<void(bool)> finish) {
    impl_->PushQueueInput(queue, input, std::move(finish));
}

std::optional<AndroidBoundaryFrame> AndroidGuestProcess::TakeLatestFrame() {
    return impl_->TakeLatestFrame();
}

void AndroidGuestProcess::PublishSoftwareFrame(std::vector<std::uint8_t> rgba8) {
    impl_->PublishSoftwareFrame(std::move(rgba8));
}

void AndroidGuestProcess::PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels) {
    impl_->PublishSharedFrame(std::move(pixels));
}

void AndroidGuestProcess::PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers) {
    impl_->PublishLayeredFrame(std::move(layers));
}

void AndroidGuestProcess::PublishBlankFrame(std::uint8_t alpha) {
    impl_->PublishBlankFrame(alpha);
}

void AndroidGuestProcess::SetFrameReadbackFilter(FrameReadbackFilter covered) {
    impl_->SetFrameReadbackFilter(std::move(covered));
}

void AndroidGuestProcess::RecycleFrame(AndroidBoundaryFrame&& frame) {
    impl_->RecycleFrame(std::move(frame));
}

std::size_t AndroidGuestProcess::RenderStereoAudio(const std::span<std::int16_t> output,
                                                   const std::uint32_t sample_rate) {
    return impl_->RenderStereoAudio(output, sample_rate);
}

std::size_t AndroidGuestProcess::InterruptBlockingWaits() {
    return impl_->InterruptBlockingWaits();
}

void AndroidGuestProcess::BeginTeardown() noexcept {
    impl_->BeginTeardown();
}

void AndroidGuestProcess::Stop(const GuestFinalizationPolicy policy) {
    impl_->Stop(policy);
}

bool AndroidGuestProcess::Running() const noexcept {
    return impl_->Running();
}

bool AndroidGuestProcess::ExitRequested() const noexcept {
    return impl_->ExitRequested();
}

std::size_t AndroidGuestProcess::ApplicationModuleCount() const noexcept {
    return impl_->ApplicationModuleCount();
}

std::size_t AndroidGuestProcess::LoadedGuestModuleCount() const noexcept {
    return impl_->LoadedGuestModuleCount();
}

std::size_t AndroidGuestProcess::AttachedJniThreadCount() const {
    return impl_->AttachedJniThreadCount();
}

bool AndroidGuestProcess::HasLoadedModule(const std::string_view name) const {
    return impl_->HasLoadedModule(name);
}

void AndroidGuestProcess::SetNativeLibraryLoadHandler(
    std::function<AndroidGuestApplicationLoad(std::string_view, std::uint64_t)> handler) {
    impl_->SetNativeLibraryLoadHandler(std::move(handler));
}

AndroidGuestApplicationLoad
AndroidGuestProcess::LoadApplicationModules(const std::string_view root_module,
                                            const std::span<const AndroidGuestApplicationModuleSource> modules,
                                            const std::uint64_t thread_id) {
    try {
        return impl_->LoadApplicationModules(root_module, modules, thread_id);
    } catch (const loader::LinkError&) {
        throw;
    } catch (const loader::ElfError&) {
        throw;
    } catch (const memory::MemoryFault&) {
        throw;
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const AndroidGuestProcessError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestProcessError("dynamic application ELF load failed: " + std::string(error.what()));
    }
}

std::optional<std::uint32_t> AndroidGuestProcess::InitializeExplicitJniLibrary(const std::string_view root_module,
                                                                               const std::uint64_t thread_id) {
    try {
        return impl_->InitializeExplicitJniLibrary(root_module, thread_id);
    } catch (const JniGuestOnLoadError&) {
        throw;
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const AndroidGuestProcessError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestProcessError("explicit JNI library initialization failed: " + std::string(error.what()));
    }
}

std::optional<AndroidGuestMovieRequest> AndroidGuestProcess::LatestMovieRequest() const {
    return impl_->LatestMovieRequest();
}

std::shared_ptr<debug::DiagnosticState> AndroidGuestProcess::Diagnostics() const {
    return impl_->Diagnostics();
}

base::GpuStats AndroidGuestProcess::Stats() const {
    return impl_->Stats();
}

std::vector<base::GpuRenderTarget> AndroidGuestProcess::RenderTargets() const {
    return impl_->RenderTargets();
}

std::vector<base::UnimplementedHit> AndroidGuestProcess::Unimplemented() const {
    return impl_->Unimplemented();
}

std::optional<std::vector<base::UnimplementedHit>> AndroidGuestProcess::TryUnimplemented(std::size_t limit) const {
    return impl_->TryUnimplemented(limit);
}

std::vector<base::CapabilityWarningHit> AndroidGuestProcess::CapabilityWarnings() const {
    return impl_->CapabilityWarnings();
}

base::GpuCapabilities AndroidGuestProcess::Capabilities() const {
    return impl_->Capabilities();
}

std::vector<base::GpuTraceEntry> AndroidGuestProcess::Trace(const std::string_view filter,
                                                            const std::size_t limit) const {
    return impl_->Trace(filter, limit);
}

std::optional<std::vector<base::GpuTraceEntry>> AndroidGuestProcess::TryGlesTrace(const std::size_t limit) const {
    return impl_->TryGlesTrace(limit);
}

std::unique_ptr<AndroidGuestCallSession> AndroidGuestCallSession::Start(const AndroidGuestCallSessionRequest& request) {
    if (request.api != 19 || request.root_module.empty() || request.modules.empty() || request.width == 0 ||
        request.height == 0 || request.maximum_ticks_per_call == 0 || request.filesystem == nullptr) {
        throw AndroidGuestCallSessionError("Android guest call session request is incomplete");
    }
    try {
        return std::unique_ptr<AndroidGuestCallSession>(
            new AndroidGuestCallSession(AndroidGuestProcess::StartLegacy(request)));
    } catch (const std::exception& error) {
        throw AndroidGuestCallSessionError("Android guest call session startup failed: " + std::string(error.what()));
    }
}

std::unique_ptr<AndroidGuestCallSession>
AndroidGuestCallSession::AdoptProcess(std::unique_ptr<AndroidGuestProcess> process) {
    if (!process) {
        throw AndroidGuestCallSessionError("cannot adopt an empty Android guest process");
    }
    return std::unique_ptr<AndroidGuestCallSession>(new AndroidGuestCallSession(std::move(process)));
}

AndroidGuestCallSession::AndroidGuestCallSession(std::unique_ptr<AndroidGuestProcess> process) noexcept
    : process_(std::move(process)) {}

AndroidGuestCallSession::~AndroidGuestCallSession() = default;

A32GuestCallResult AndroidGuestCallSession::Invoke(const A32GuestCallFrame& frame) {
    try {
        return process_->Invoke(frame);
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const A32GuestHostCallError&) {
        throw;
    } catch (const AndroidGuestCallSessionError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestCallSessionError(error.what());
    }
}

std::optional<A32GuestCallResult>
AndroidGuestCallSession::TryInvokeNative(NativeMethodBinding& method, const std::optional<JniObjectIdentity> identity,
                                         A32GuestCallFrame frame) {
    try {
        return process_->TryInvokeNative(method, identity, frame);
    } catch (const JniNativeExportError&) {
        throw;
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const A32GuestHostCallError&) {
        throw;
    } catch (const AndroidGuestCallSessionError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestCallSessionError(error.what());
    }
}

void AndroidGuestCallSession::PrepareDexVmThread(const std::uint64_t thread_id, const std::uint32_t allocation_slot) {
    process_->PrepareDexVmThread(thread_id, allocation_slot);
}

void AndroidGuestCallSession::QuiesceNativeWorkers() {
    process_->QuiesceNativeWorkers();
}

void AndroidGuestCallSession::RunTeardownCleanup(const std::function<void()>& cleanup) {
    process_->RunTeardownCleanup(cleanup);
}

void AndroidGuestCallSession::RunGracefulCleanup(const std::function<void()>& cleanup) {
    process_->RunGracefulCleanup(cleanup);
}

std::uint64_t AndroidGuestCallSession::CleanupDeadlineNs() const noexcept {
    return process_->CleanupDeadlineNs();
}

std::optional<std::int32_t> AndroidGuestCallSession::NativeExitCode() const {
    return process_->NativeExitCode();
}

void AndroidGuestCallSession::RethrowAsyncFailure() {
    process_->RethrowAsyncFailure();
}

memory::GuestAddress AndroidGuestCallSession::PrepareThreadLooper(std::uint64_t tid) {
    return process_->PrepareThreadLooper(tid);
}

void AndroidGuestCallSession::ReleaseDexVmThread(const std::uint64_t thread_id) noexcept {
    process_->ReleaseDexVmThread(thread_id);
}

memory::GuestAddress AndroidGuestCallSession::GuestEnvironment() const noexcept {
    return process_->GuestEnvironment();
}

memory::GuestAddress AndroidGuestCallSession::GuestJavaVm() const noexcept {
    return process_->GuestJavaVm();
}

JniEnvironment& AndroidGuestCallSession::Environment() noexcept {
    return process_->Environment();
}

JniClassRegistry& AndroidGuestCallSession::Classes() noexcept {
    return process_->Classes();
}

JniInvocationEngine& AndroidGuestCallSession::Invocations() noexcept {
    return process_->Invocations();
}

JniFieldStore& AndroidGuestCallSession::Fields() noexcept {
    return process_->Fields();
}

JniNativeRegistry& AndroidGuestCallSession::Natives() noexcept {
    return process_->Natives();
}

JniGuestObjectRegistry& AndroidGuestCallSession::Objects() noexcept {
    return process_->Objects();
}

JniStringBackend& AndroidGuestCallSession::Strings() noexcept {
    return process_->Strings();
}

JniPrimitiveArrayStore& AndroidGuestCallSession::Arrays() noexcept {
    return process_->Arrays();
}

dexvm::GuestMemoryRuntime& AndroidGuestCallSession::GuestMemory() noexcept {
    return process_->GuestMemory();
}

audio::JavaSoundPoolState& AndroidGuestCallSession::SoundPoolState() noexcept {
    return process_->SoundPoolState();
}

audio::JavaSoundPoolMixer& AndroidGuestCallSession::SoundPoolMixer() noexcept {
    return process_->SoundPoolMixer();
}

audio::EncodedMusicMixer& AndroidGuestCallSession::EncodedMusic() noexcept {
    return process_->EncodedMusic();
}

std::uint64_t AndroidGuestCallSession::OpenSlesCallbackDropCount() const noexcept {
    return process_->OpenSlesCallbackDropCount();
}

audio::OpenSlesPcmMixer& AndroidGuestCallSession::PcmPlayback() noexcept {
    return process_->PcmPlayback();
}

void AndroidGuestCallSession::SetAuxiliaryAudioMix(std::function<void(std::span<std::int64_t>, std::uint32_t)> mix) {
    process_->SetAuxiliaryAudioMix(std::move(mix));
}

net::GuestNetworkStack* AndroidGuestCallSession::Network() noexcept {
    return process_->Network();
}

VirtualFileSystem* AndroidGuestCallSession::Filesystem() noexcept {
    return process_->Filesystem();
}

const GuestCpuConfig& AndroidGuestCallSession::CpuConfig() const noexcept {
    return process_->CpuConfig();
}

const GuestMemorySnapshot& AndroidGuestCallSession::MemorySnapshot() const noexcept {
    return process_->MemorySnapshot();
}

AndroidGuestProcess& AndroidGuestCallSession::Process() noexcept {
    return *process_;
}

void AndroidGuestCallSession::InitializeJniLibrary() {
    try {
        process_->InitializeJniLibrary();
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const AndroidGuestCallSessionError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestCallSessionError(error.what());
    }
}

void AndroidGuestCallSession::OpenManagedSurface() {
    process_->OpenManagedSurface();
}

void AndroidGuestCallSession::BindManagedSurfaceOnCallingThread() {
    process_->BindManagedSurfaceOnCallingThread();
}

void AndroidGuestCallSession::ReleaseManagedSurfaceFromCallingThread() {
    process_->ReleaseManagedSurfaceFromCallingThread();
}

bool AndroidGuestCallSession::ManagedSurfaceIsOpen() const noexcept {
    return process_->ManagedSurfaceIsOpen();
}

std::string AndroidGuestCallSession::ManagedEglString(std::uint32_t parameter) {
    return process_->ManagedEglString(parameter);
}

void AndroidGuestCallSession::LatchManagedEglError(const std::uint64_t thread_id, const std::uint32_t error) {
    process_->LatchManagedEglError(thread_id, error);
}

std::uint32_t AndroidGuestCallSession::InvokeManagedGles(const gles::GlesApi api, const std::string_view name,
                                                         const std::span<const std::uint32_t> arguments,
                                                         const std::uint64_t thread_id) {
    return process_->InvokeManagedGles(api, name, arguments, thread_id);
}

std::uint32_t AndroidGuestCallSession::InvokeManagedGles(const gles::GlesApi api, const gles::GlesThunkId function,
                                                         const std::span<const std::uint32_t> arguments,
                                                         const std::uint64_t thread_id) {
    return process_->InvokeManagedGles(api, function, arguments, thread_id);
}

std::uint32_t AndroidGuestCallSession::InvokeManagedEgl(const std::string_view name,
                                                        const std::span<const std::uint32_t> arguments,
                                                        const std::uint64_t thread_id) {
    return process_->InvokeManagedEgl(name, arguments, thread_id);
}

void AndroidGuestCallSession::PresentManagedSurface() {
    process_->PresentManagedSurface();
}

void AndroidGuestCallSession::CloseManagedSurface() {
    process_->CloseManagedSurface();
}

void AndroidGuestCallSession::PushInput(const AndroidBoundaryInput& input) {
    try {
        process_->PushInput(input);
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const AndroidGuestCallSessionError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestCallSessionError(error.what());
    }
}

std::optional<AndroidBoundaryFrame> AndroidGuestCallSession::TakeLatestFrame() {
    return process_->TakeLatestFrame();
}

void AndroidGuestCallSession::PublishSoftwareFrame(std::vector<std::uint8_t> rgba8) {
    process_->PublishSoftwareFrame(std::move(rgba8));
}

void AndroidGuestCallSession::PublishSharedFrame(std::shared_ptr<const video::VideoFrame> pixels) {
    process_->PublishSharedFrame(std::move(pixels));
}

void AndroidGuestCallSession::PublishLayeredFrame(std::shared_ptr<const base::LayeredFrame> layers) {
    process_->PublishLayeredFrame(std::move(layers));
}

void AndroidGuestCallSession::PublishBlankFrame(std::uint8_t alpha) {
    process_->PublishBlankFrame(alpha);
}

void AndroidGuestCallSession::SetFrameReadbackFilter(FrameReadbackFilter covered) {
    process_->SetFrameReadbackFilter(std::move(covered));
}

void AndroidGuestCallSession::RecycleFrame(AndroidBoundaryFrame&& frame) {
    process_->RecycleFrame(std::move(frame));
}

std::size_t AndroidGuestCallSession::RenderStereoAudio(std::span<std::int16_t> output, std::uint32_t sample_rate) {
    return process_->RenderStereoAudio(output, sample_rate);
}

std::size_t AndroidGuestCallSession::InterruptBlockingWaits() {
    return process_->InterruptBlockingWaits();
}

void AndroidGuestCallSession::BeginTeardown() noexcept {
    process_->BeginTeardown();
}

void AndroidGuestCallSession::Stop(const GuestFinalizationPolicy policy) {
    try {
        process_->Stop(policy);
    } catch (const A32GuestCallCancelled&) {
        throw;
    } catch (const A32GuestCallExit&) {
        throw;
    } catch (const AndroidGuestCallSessionError&) {
        throw;
    } catch (const std::exception& error) {
        throw AndroidGuestCallSessionError(error.what());
    }
}

bool AndroidGuestCallSession::Running() const noexcept {
    return process_->Running();
}

bool AndroidGuestCallSession::ExitRequested() const noexcept {
    return process_->ExitRequested();
}

std::optional<AndroidGuestMovieRequest> AndroidGuestCallSession::LatestMovieRequest() const {
    return process_->LatestMovieRequest();
}

std::shared_ptr<debug::DiagnosticState> AndroidGuestCallSession::Diagnostics() const {
    return process_->Diagnostics();
}

base::GpuStats AndroidGuestCallSession::Stats() const {
    return process_->Stats();
}

std::vector<base::GpuRenderTarget> AndroidGuestCallSession::RenderTargets() const {
    return process_->RenderTargets();
}

base::GpuCapabilities AndroidGuestCallSession::Capabilities() const {
    return process_->Capabilities();
}

std::vector<base::GpuTraceEntry> AndroidGuestCallSession::Trace(std::string_view filter, std::size_t limit) const {
    return process_->Trace(filter, limit);
}

}  // namespace ogplay::runtime

namespace ogplay::runtime {
std::optional<base::GpuStats> AndroidGuestProcess::TryStats() const {
    return impl_->TryStats();
}

bool AndroidGuestProcess::IsNativeThreadWaiting(std::uint64_t thread) const {
    return impl_->IsNativeThreadWaiting(thread);
}

bool AndroidGuestProcess::IsGuestThreadLive(const std::uint64_t thread) const {
    return impl_->IsGuestThreadLive(thread);
}

std::optional<memory::MemoryStatistics> AndroidGuestProcess::TryMemorySnapshot() const {
    return impl_->TryMemorySnapshot();
}

std::optional<std::vector<cpu::CpuCacheSnapshot>> AndroidGuestProcess::TryCpuSnapshot() const {
    return impl_->TryCpuSnapshot();
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
memory::GuestAddress AndroidGuestProcess::AllocateNativeActivityStorage(std::uint32_t size) {
    return impl_->AllocateNativeActivityStorage(size);
}

void AndroidGuestProcess::ReleaseNativeActivityStorage(memory::GuestAddress address, std::uint32_t size) {
    impl_->ReleaseNativeActivityStorage(address, size);
}

void AndroidGuestProcess::RegisterNativeActivity(NativeActivityBoundaryResources resources) {
    impl_->RegisterNativeActivity(std::move(resources));
}

void AndroidGuestProcess::UnregisterNativeActivity(memory::GuestAddress activity) {
    impl_->UnregisterNativeActivity(activity);
}

memory::GuestAddress AndroidGuestProcess::SetNativeActivityWindow(memory::GuestAddress activity, bool active,
                                                                  std::optional<AndroidSurfaceWindow> surface) {
    return impl_->SetNativeActivityWindow(activity, active, surface);
}

void AndroidGuestProcess::SetNativeActivityInput(memory::GuestAddress activity, bool active) {
    impl_->SetNativeActivityInput(activity, active);
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
void AndroidGuestProcess::SetBitmapHooks(AndroidBitmapHooks hooks) {
    impl_->SetBitmapHooks(hooks);
}

void AndroidGuestProcess::SetSurfaceHooks(AndroidSurfaceHooks hooks) {
    impl_->SetSurfaceHooks(hooks);
}

void AndroidGuestProcess::SetMotionEventLookup(AndroidMotionEventLookup lookup) {
    impl_->SetMotionEventLookup(std::move(lookup));
}

memory::GuestAddress AndroidGuestProcess::AcquireSurfaceWindow(const AndroidSurfaceWindow& surface) {
    return impl_->AcquireSurfaceWindow(surface);
}

void AndroidGuestProcess::UpdateSurfaceWindow(const AndroidSurfaceWindow& surface) {
    impl_->UpdateSurfaceWindow(surface);
}

void AndroidGuestProcess::RetireSurfaceWindow(memory::GuestAddress identity) {
    impl_->RetireSurfaceWindow(identity);
}

void AndroidGuestProcess::SetDeviceLocaleProvider(std::function<DeviceLocale()> provider) {
    impl_->SetDeviceLocaleProvider(std::move(provider));
}

void AndroidGuestProcess::SetSensorDirectory(std::shared_ptr<const AndroidSensorDirectory> directory,
                                             std::shared_ptr<AndroidSensorSource> source) {
    impl_->SetSensorDirectory(std::move(directory), std::move(source));
}

AndroidSensorQueues& AndroidGuestProcess::SensorQueues() {
    return impl_->SensorQueues();
}

void AndroidGuestProcess::SetObbMountManager(std::shared_ptr<obb::ObbMountManager> manager) {
    impl_->SetObbMountManager(std::move(manager));
}

void AndroidGuestProcess::SetAssetManagerHooks(AndroidAssetManagerHooks hooks) {
    impl_->SetAssetManagerHooks(hooks);
}

memory::GuestAddress AndroidGuestProcess::RegisterAssetManager(std::shared_ptr<AndroidAssetManagerSource> source) {
    return impl_->RegisterAssetManager(std::move(source));
}

std::shared_ptr<const AndroidAssetSource> AndroidGuestProcess::ResolveAsset(memory::GuestAddress token) {
    return impl_->ResolveAsset(token);
}

void AndroidGuestProcess::UnregisterAssetManager(memory::GuestAddress manager) {
    impl_->UnregisterAssetManager(manager);
}
}  // namespace ogplay::runtime

namespace ogplay::runtime {
void AndroidGuestProcess::PollThreadLooper(std::uint64_t tid, const AndroidLooperPollDelay& poll_delay) {
    impl_->PollThreadLooper(tid, poll_delay);
}

void AndroidGuestProcess::WakeThreadLooper(std::uint64_t tid) {
    impl_->WakeThreadLooper(tid);
}

void AndroidGuestCallSession::PollThreadLooper(std::uint64_t tid, const AndroidLooperPollDelay& poll_delay) {
    process_->PollThreadLooper(tid, poll_delay);
}

void AndroidGuestCallSession::WakeThreadLooper(std::uint64_t tid) {
    process_->WakeThreadLooper(tid);
}

void AndroidGuestProcess::NotifyLooperPollers() {
    impl_->NotifyLooperPollers();
}

void AndroidGuestCallSession::NotifyLooperPollers() {
    process_->NotifyLooperPollers();
}

bool AndroidGuestProcess::AnySignalPending() const noexcept {
    return impl_->AnySignalPending();
}

bool AndroidGuestProcess::SignalDeliverable(const std::uint64_t thread_id) const {
    return impl_->SignalDeliverable(thread_id);
}

void AndroidGuestProcess::DeliverSignals(const std::uint64_t thread_id, const std::uint64_t context_token) {
    impl_->DeliverSignals(thread_id, context_token);
}

void AndroidGuestProcess::SetLooperDeadline(std::function<std::uint64_t(std::uint64_t)> deadline) {
    impl_->SetLooperDeadline(std::move(deadline));
}

void AndroidGuestProcess::SetSignalObserver(std::function<void()> observer) {
    impl_->SetSignalObserver(std::move(observer));
}

}  // namespace ogplay::runtime

namespace ogplay::runtime {
JniDirectBufferHooks& AndroidGuestProcess::DirectBuffers() noexcept {
    return impl_->DirectBuffers();
}

JniDirectBufferHooks& AndroidGuestCallSession::DirectBuffers() noexcept {
    return process_->DirectBuffers();
}
}  // namespace ogplay::runtime
