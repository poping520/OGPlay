#pragma once

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace ogplay::hal {

enum class NativeWindowPlatform { none, window, layer, hwnd, x11, wayland };

// Host-only producer handoff. SDL owns publication; a GL thread owns each
// attachment. Invalidate waits for attachments; UI owners use the nonblocking
// BeginInvalidation/Detached pair. Neither path waits for SDL or a VM.
class NativeWindow final {
public:
    struct Target {
        void* handle{};
        std::uint64_t generation{};
        bool prepare_on_owner{};
        bool flip_texture_y{true};
        std::uint32_t pixel_width{}, pixel_height{};
        void* display{};
    };

    void Request();
    bool Requested() const;
    void FailPreparation(std::exception_ptr failure) noexcept;
    void RethrowPreparationFailure() const;
    std::uint64_t SurfaceGeneration() const;
    void Publish(void* handle, std::uint64_t surface_generation, bool prepare_on_owner = false,
                 bool flip_texture_y = true, std::uint32_t pixel_width = 0, std::uint32_t pixel_height = 0,
                 void* display = nullptr);
    Target Attach();
    void Detach();
    bool Current(Target target) const;
    void Invalidate();
    // Nonblocking invalidation for UI owners, including modal run loops.
    void BeginInvalidation();
    bool Detached() const;
    void QueueOwnerWork(std::function<void()> work);
    void ServiceOwnerWork();

    struct DrawableTiming {
        std::uint64_t count{}, total_ns{}, maximum_ns{}, over_budget{};
    };

    void RecordDrawableWait(std::uint64_t ns);
    DrawableTiming DrawableWaits() const;

    struct PresentSamples {
        std::vector<std::uint64_t> timestamps, durations;
    };

    void RecordPresent(std::uint64_t start_ns, std::uint64_t end_ns);
    PresentSamples HostPresents() const;
    void AllowPublication(std::uint64_t surface_generation);
    void ReturnToCpu();
    bool Returning() const;
    void Reclaimed();

private:
    mutable std::mutex mutex_;
    std::condition_variable detached_;
    Target target_;
    std::uint64_t surface_generation_{};
    unsigned attachments_{};
    bool requested_{}, returning_{}, available_{true};
    std::exception_ptr preparation_failure_;
    std::uint64_t allowed_generation_{};
    std::vector<std::function<void()>> owner_work_;
    DrawableTiming drawable_timing_;
    PresentSamples presents_;
    std::size_t present_cursor_{};
};

// Maintenance executes only on the registered GL thread. Park retires the
// output before an arbitrary guest wait; polling services a pending invalidation.
void SetThreadWindowMaintenance(std::function<void(bool)> callback);
void ServiceThreadWindowMaintenance(bool park = false) noexcept;
bool HasThreadWindowMaintenance() noexcept;

// Android's Java callbacks call these before/after SDL's own surface callbacks.
void AndroidSurfaceWillChange();
void AndroidSurfaceDidChange(bool available);
std::uint64_t AndroidSurfaceGeneration() noexcept;
bool AndroidSurfaceAvailable() noexcept;
void RegisterAndroidNativeWindow(std::weak_ptr<NativeWindow> window);

}  // namespace ogplay::hal
