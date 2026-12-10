#include "ogplay/runtime/common/guest_address_layout.h"
#include "runtime/boundary/modules/android/android_module.h"

#include <algorithm>
#include <stdexcept>
#include <string_view>

#include "ogplay/base/capability_ledger.h"
#include "ogplay/base/logger.h"

namespace ogplay::runtime {
void AndroidModule::RetireObbResources() {
    std::scoped_lock lock(mutex_);
    obb_hooks_ = {};
    obb_info_.clear();
    storage_managers_.clear();
}

BoundaryResult AndroidModule::AObbScanner_getObbInfo(const A32CallFrame& call) {
    // Both APIs take a bounded, NUL-terminated guest path. An overlong OBB
    // filename is a scan failure, as when the API 19 open() rejects it.
    std::string path;
    try {
        path = AssetPath(call, 0);
    } catch (const std::length_error&) {
        return 0;
    }
    if (!obb_hooks_.scan) throw std::runtime_error("NDK OBB filesystem backend is unavailable");
    const auto metadata = obb_hooks_.scan(path);
    if (!metadata) return 0;
    ObbInfo info;
    info.version = metadata->version;
    info.flags = metadata->flags;
    info.salt = metadata->salt;
    auto name = std::as_bytes(std::span(metadata->package));
    std::vector<std::byte> package(name.begin(), name.end());
    package.push_back(std::byte{});
    std::scoped_lock lock(mutex_);
    if (obb_info_.size() >= 1024 || next_obb_info_.Value() >= guest_layout::kStorageManagerHandleBegin)
        throw std::length_error("AObbInfo handle budget exhausted");
    info.package = ReadOnlyBuffer(package, call.ThreadId());
    const auto handle = next_obb_info_;
    obb_info_.emplace(handle.Value(), std::move(info));
    next_obb_info_ = handle.Add(4);
    return handle.Value();
}

AndroidModule::ObbInfo& AndroidModule::RequireObbInfo(GuestPtr<void> handle) {
    const auto found = obb_info_.find(handle.Address().Value());
    if (found == obb_info_.end()) throw std::invalid_argument("AObbInfo is stale or unregistered");
    return found->second;
}

BoundaryResult AndroidModule::AObbInfo_delete(const A32CallFrame& call) {
    const auto handle = call.Pointer<void>(0);
    if (handle.IsNull()) return 0;
    std::scoped_lock lock(mutex_);
    if (!obb_info_.erase(handle.Address().Value())) throw std::invalid_argument("AObbInfo is stale or unregistered");
    return 0;
}

BoundaryResult AndroidModule::AObbInfo_getPackageName(const A32CallFrame& call) {
    std::scoped_lock lock(mutex_);
    return RequireObbInfo(call.Pointer<void>(0)).package->range.Start().Value();
}

BoundaryResult AndroidModule::AObbInfo_getVersion(const A32CallFrame& call) {
    std::scoped_lock lock(mutex_);
    return RequireObbInfo(call.Pointer<void>(0)).version;
}

BoundaryResult AndroidModule::AObbInfo_getFlags(const A32CallFrame& call) {
    std::scoped_lock lock(mutex_);
    return RequireObbInfo(call.Pointer<void>(0)).flags;
}

BoundaryResult AndroidModule::AStorageManager_new(const A32CallFrame&) {
    std::scoped_lock lock(mutex_);
    // The process has an IMountService and shares its mount state through hooks.
    if (storage_managers_.size() >= 1024 || next_storage_manager_.Value() >= guest_layout::kStorageManagerHandleEnd)
        throw std::length_error("AStorageManager handle budget exhausted");
    const auto handle = next_storage_manager_;
    storage_managers_.emplace(handle.Value(), nullptr);
    next_storage_manager_ = handle.Add(4);
    return handle.Value();
}

BoundaryResult AndroidModule::AStorageManager_delete(const A32CallFrame& call) {
    const auto handle = call.Pointer<void>(0);
    if (handle.IsNull()) return 0;
    std::scoped_lock lock(mutex_);
    if (!storage_managers_.erase(handle.Address().Value()))
        throw std::invalid_argument("AStorageManager is stale or unregistered");
    return 0;
}

void AndroidModule::RequireStorageManager(const A32CallFrame& call) {
    {
        std::scoped_lock lock(mutex_);
        if (!storage_managers_.contains(call.Pointer<void>(0).Address().Value()))
            throw std::invalid_argument("AStorageManager is stale or unregistered");
    }
    static_cast<void>(AssetPath(call, 1));
}

void AndroidModule::RecordStorageStub(std::string_view name, std::uint64_t thread) {
    if (ledger_) ledger_->RecordUnimplemented("boundary.android." + std::string(name), 0);
    if (logger_)
        logger_->Write(base::LogLevel::warn, "runtime.android.obb",
                       std::string(name) + " requires asynchronous guest callback delivery", {.guest_thread = thread},
                       {}, {.mode = base::RateLimitMode::first_and_count});
}

BoundaryResult AndroidModule::AStorageManager_mountObb(const A32CallFrame& call) {
    // OGPLAY_STUB(libandroid): AOSP reports the result asynchronously on a Binder thread. Guest worker-thread callback delivery is not implemented.
    RequireStorageManager(call);
    if (call.Pointer<void>(3).IsNull()) throw std::invalid_argument("AStorageManager_mountObb requires a callback");
    RecordStorageStub("AStorageManager_mountObb", call.ThreadId());
    return 0;
}

BoundaryResult AndroidModule::AStorageManager_unmountObb(const A32CallFrame& call) {
    // OGPLAY_STUB(libandroid): AOSP reports the result asynchronously on a Binder thread. Guest worker-thread callback delivery is not implemented.
    RequireStorageManager(call);
    if (call.Pointer<void>(3).IsNull()) throw std::invalid_argument("AStorageManager_unmountObb requires a callback");
    RecordStorageStub("AStorageManager_unmountObb", call.ThreadId());
    return 0;
}

BoundaryResult AndroidModule::AStorageManager_isObbMounted(const A32CallFrame& call) {
    RequireStorageManager(call);
    return obb_hooks_.is_mounted && obb_hooks_.is_mounted(AssetPath(call, 1));
}

BoundaryResult AndroidModule::AStorageManager_getMountedObbPath(const A32CallFrame& call) {
    RequireStorageManager(call);
    const auto path = obb_hooks_.mounted_path ? obb_hooks_.mounted_path(AssetPath(call, 1)) : std::nullopt;
    std::scoped_lock lock(mutex_);
    auto& buffer = storage_managers_.at(call.Pointer<void>(0).Address().Value());
    buffer.reset();
    if (!path) return 0;
    std::vector<std::byte> bytes;
    const auto name = std::as_bytes(std::span(*path));
    bytes.assign(name.begin(), name.end());
    bytes.push_back(std::byte{});
    // Borrowed const char*: caller never frees it. Retain through the next
    // path query on this manager or delete (API19 String8 temporary is unsafe).
    buffer = ReadOnlyBuffer(bytes, call.ThreadId());
    return buffer->range.Start().Value();
}
}  // namespace ogplay::runtime
