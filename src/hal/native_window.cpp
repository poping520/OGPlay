#include "ogplay/hal/native_window.h"

#include <utility>
#include <algorithm>

namespace ogplay::hal {
namespace {
struct ThreadMaintenance {
    std::function<void()> callback;

    ~ThreadMaintenance() {
        if (callback) callback();
    }
};

thread_local ThreadMaintenance maintenance;
}  // namespace

void NativeWindow::Request() {
    std::scoped_lock lock(mutex_);
    if (!returning_) requested_ = true;
}

bool NativeWindow::Requested() const {
    std::scoped_lock lock(mutex_);
    return requested_ && !preparation_failure_;
}

void NativeWindow::FailPreparation(std::exception_ptr failure) noexcept {
    std::scoped_lock lock(mutex_);
    if (!requested_ || preparation_failure_) return;
    preparation_failure_ = std::move(failure);
    available_ = false;
    target_.handle = nullptr;
    ++target_.generation;
}

void NativeWindow::RethrowPreparationFailure() const {
    std::exception_ptr failure;
    {
        std::scoped_lock lock(mutex_);
        failure = preparation_failure_;
    }
    if (failure) std::rethrow_exception(failure);
}

std::uint64_t NativeWindow::SurfaceGeneration() const {
    std::scoped_lock lock(mutex_);
    return surface_generation_;
}

void NativeWindow::Publish(void* handle, std::uint64_t surface_generation, bool prepare_on_owner, bool flip_texture_y,
                           std::uint32_t pixel_width, std::uint32_t pixel_height, void* display) {
    std::scoped_lock lock(mutex_);
    if (!requested_ || returning_ || !handle || !available_ ||
        (allowed_generation_ && surface_generation != allowed_generation_))
        return;
    if (target_.handle == handle && surface_generation_ == surface_generation) return;
    if (attachments_) return;
    surface_generation_ = surface_generation;
    target_ = {handle, target_.generation + 1, prepare_on_owner, flip_texture_y, pixel_width, pixel_height, display};
}

NativeWindow::Target NativeWindow::Attach(std::function<void()> retire) {
    std::scoped_lock lock(mutex_);
    if (!requested_ || returning_ || !target_.handle || attachments_) return {};
    ++attachments_;
    retire_ = std::move(retire);
    return target_;
}

void NativeWindow::Detach() {
    std::scoped_lock lock(mutex_);
    if (attachments_) --attachments_;
    retire_ = {};
    detached_.notify_all();
}

bool NativeWindow::Current(Target target) const {
    std::scoped_lock lock(mutex_);
    return requested_ && !returning_ && target.handle && target.handle == target_.handle &&
           target.generation == target_.generation;
}

void NativeWindow::BeginInvalidation() {
    std::scoped_lock lock(mutex_);
    if (!available_) return;
    available_ = false;
    target_.handle = nullptr;
    ++target_.generation;
}

bool NativeWindow::Detached() const {
    std::scoped_lock lock(mutex_);
    return attachments_ == 0;
}

void NativeWindow::QueueOwnerWork(std::function<void()> work) {
    std::scoped_lock lock(mutex_);
    owner_work_.push_back(std::move(work));
}

void NativeWindow::ServiceOwnerWork() {
    std::vector<std::function<void()>> work;
    {
        std::scoped_lock lock(mutex_);
        work.swap(owner_work_);
    }
    for (auto& callback : work)
        callback();
}

void NativeWindow::RecordDrawableWait(std::uint64_t ns) {
    std::scoped_lock lock(mutex_);
    ++drawable_timing_.count;
    drawable_timing_.total_ns += ns;
    drawable_timing_.maximum_ns = std::max(drawable_timing_.maximum_ns, ns);
    if (ns > 16'666'667) ++drawable_timing_.over_budget;
}

NativeWindow::DrawableTiming NativeWindow::DrawableWaits() const {
    std::scoped_lock lock(mutex_);
    return drawable_timing_;
}

void NativeWindow::RecordPresent(std::uint64_t start_ns, std::uint64_t end_ns) {
    std::scoped_lock lock(mutex_);
    if (presents_.timestamps.size() < 4096) {
        presents_.timestamps.push_back(end_ns);
        presents_.durations.push_back(end_ns - start_ns);
    } else {
        presents_.timestamps[present_cursor_] = end_ns;
        presents_.durations[present_cursor_] = end_ns - start_ns;
        present_cursor_ = (present_cursor_ + 1) % 4096;
    }
}

NativeWindow::PresentSamples NativeWindow::HostPresents() const {
    std::scoped_lock lock(mutex_);
    auto result = presents_;
    std::rotate(result.timestamps.begin(), result.timestamps.begin() + static_cast<std::ptrdiff_t>(present_cursor_),
                result.timestamps.end());
    std::rotate(result.durations.begin(), result.durations.begin() + static_cast<std::ptrdiff_t>(present_cursor_),
                result.durations.end());
    return result;
}

void NativeWindow::Invalidate() {
    std::unique_lock lock(mutex_);
    available_ = false;
    target_.handle = nullptr;
    ++target_.generation;
    if (auto retire = retire_) {
        lock.unlock();
        retire();
        lock.lock();
    }
    detached_.wait(lock, [&] { return attachments_ == 0; });
}

void NativeWindow::AllowPublication(std::uint64_t generation) {
    std::scoped_lock lock(mutex_);
    allowed_generation_ = generation;
    surface_generation_ = generation;
    available_ = true;
}

void NativeWindow::ReturnToCpu() {
    std::scoped_lock lock(mutex_);
    requested_ = false;
    returning_ = true;
}

bool NativeWindow::Returning() const {
    std::scoped_lock lock(mutex_);
    return returning_ && !attachments_;
}

void NativeWindow::Reclaimed() {
    std::scoped_lock lock(mutex_);
    preparation_failure_ = {};
    returning_ = false;
    target_.handle = nullptr;
    ++target_.generation;
}

void SetThreadWindowMaintenance(std::function<void()> callback) {
    if (maintenance.callback) maintenance.callback();
    maintenance.callback = std::move(callback);
}

void ServiceThreadWindowMaintenance() noexcept {
    if (maintenance.callback) maintenance.callback();
}

bool HasThreadWindowMaintenance() noexcept {
    return static_cast<bool>(maintenance.callback);
}

}  // namespace ogplay::hal
