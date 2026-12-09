#include "vfs_internal.h"

#include <algorithm>
#include <limits>

#include "ogplay/runtime/common/guest_inotify_limits.h"

namespace ogplay::runtime {
namespace {
constexpr std::uint32_t kAllEvents = 0x00000fff;
constexpr std::uint32_t kIgnored = 0x8000;
constexpr std::uint32_t kIsDir = 0x40000000;
constexpr std::uint32_t kOneshot = 0x80000000;
constexpr std::uint32_t kExclUnlink = 0x04000000;
constexpr std::uint32_t kMaskAdd = 0x20000000;

struct Event final {
    std::int32_t wd;
    std::uint32_t mask, cookie;
    std::string name;
    bool operator==(const Event&) const = default;

    std::size_t NameSize() const { return name.empty() ? 0 : (name.size() + 16U) & ~std::size_t{15}; }

    std::size_t Size() const { return 16 + NameSize(); }
};
class InotifyInstance;

struct Watch final {
    std::uint64_t inode;
    std::uint32_t mask;
};
}  // namespace

class VfsInotifyHub final {
public:
    std::mutex mutex;
    std::atomic_bool watched{};
    std::atomic_bool pending{};
    std::size_t instances{}, watch_count{};
    std::uint32_t cookie{};
    // Weak references: a watch never keeps an open description alive.
    std::map<std::uint64_t, std::map<std::pair<InotifyInstance*, std::int32_t>, std::weak_ptr<InotifyInstance>>> nodes;
    void Emit(std::uint64_t inode, std::uint32_t mask, std::string_view name, std::uint32_t event_cookie,
              bool unlinked);
    void Delete(std::uint64_t inode, bool directory);
};

namespace {
class InotifyInstance final : public VfsDescriptorObject {
public:
    InotifyInstance(std::shared_ptr<VfsInotifyHub> hub, std::shared_ptr<PipeReadiness> readiness)
        : hub_(std::move(hub)), readiness_(std::move(readiness)) {}

    ~InotifyInstance() override { OnLastClose(); }

    std::size_t Read(std::span<std::byte> destination, const VfsIoContext& context) override {
        for (;;) {
            std::uint64_t generation;
            {
                std::scoped_lock lock(readiness_->mutex);
                generation = readiness_->generation;
            }
            {
                std::scoped_lock lock(hub_->mutex);
                if (!events_.empty()) {
                    std::size_t written{};
                    while (!events_.empty()) {
                        const auto& event = events_.front();
                        const auto size = event.Size();
                        if (size > destination.size() - written) {
                            if (written == 0) throw VfsError(kEinval, "inotify buffer cannot hold next event");
                            break;
                        }
                        auto output = destination.subspan(written, size);
                        std::fill(output.begin(), output.end(), std::byte{});
                        const auto put = [&](std::size_t offset, std::uint32_t value) {
                            for (unsigned i = 0; i < 4; ++i)
                                output[offset + i] = std::byte((value >> (8U * i)) & 255U);
                        };
                        put(0, static_cast<std::uint32_t>(event.wd));
                        put(4, event.mask);
                        put(8, event.cookie);
                        put(12, static_cast<std::uint32_t>(event.NameSize()));
                        std::transform(event.name.begin(), event.name.end(), output.begin() + 16,
                                       [](char c) { return static_cast<std::byte>(c); });
                        if (event.mask == 0x4000) overflow_ = false;
                        written += size;
                        bytes_ -= size;
                        events_.pop_front();
                    }
                    return written;
                }
                if (context.non_blocking) throw VfsError(kEagain, "inotify queue is empty");
            }
            if (context.Interrupted()) throw VfsError(kEintr, "inotify read interrupted");
            std::unique_lock lock(readiness_->mutex);
            readiness_->changed.wait_for(lock, std::chrono::milliseconds(10),
                                         [&] { return generation != readiness_->generation; });
        }
    }

    std::size_t Write(std::span<const std::byte>, const VfsIoContext&) override {
        throw VfsError(kEinval, "inotify is not writable");
    }

    std::uint32_t PollEvents() const override {
        std::scoped_lock lock(hub_->mutex);
        return events_.empty() ? 0 : 1;
    }

    std::optional<std::size_t> Available() const override {
        std::scoped_lock lock(hub_->mutex);
        return bytes_;
    }

    std::optional<std::uint32_t> StatMode() const override { return 0600; }

    std::string_view ProcLinkName() const override { return "inotify"; }

    void OnLastClose() noexcept override {
        std::scoped_lock lock(hub_->mutex);
        if (closed_) return;
        closed_ = true;
        while (!watches_.empty())
            Remove(watches_.begin()->first, false);
        --hub_->instances;
    }

    // All helpers below require the leaf hub lock.
    void Enqueue(Event event) {
        if (!events_.empty() && events_.back() == event) return;
        if (events_.size() >= kGuestInotifyLimits[2].value) {
            if (overflow_) return;
            overflow_ = true;
            event = {-1, 0x4000, 0, {}};
        }
        bytes_ += event.Size();
        events_.push_back(std::move(event));
        hub_->pending.store(true, std::memory_order_release);
    }

    void Remove(std::int32_t wd, bool ignored = true) {
        const auto found = watches_.find(wd);
        auto node = hub_->nodes.find(found->second.inode);
        node->second.erase({this, wd});
        if (node->second.empty()) hub_->nodes.erase(node);
        watches_.erase(found);
        --hub_->watch_count;
        hub_->watched.store(hub_->watch_count != 0, std::memory_order_release);
        if (ignored) Enqueue({wd, kIgnored, 0, {}});
    }

    std::map<std::int32_t, Watch> watches_;
    std::int64_t next_wd_{1};
    std::shared_ptr<VfsInotifyHub> hub_;

private:
    std::shared_ptr<PipeReadiness> readiness_;
    std::deque<Event> events_;
    std::size_t bytes_{};
    bool overflow_{}, closed_{};
};
}  // namespace

std::shared_ptr<VfsInotifyHub> MakeInotifyHub() {
    return std::make_shared<VfsInotifyHub>();
}

InotifyNotification::~InotifyNotification() {
    if (hub->pending.exchange(false, std::memory_order_acq_rel)) readiness->Notify();
}

void VfsInotifyHub::Emit(std::uint64_t inode, std::uint32_t mask, std::string_view name, std::uint32_t event_cookie,
                         bool unlinked) {
    std::scoped_lock lock(mutex);
    const auto found = nodes.find(inode);
    if (found == nodes.end()) return;
    // Removing a one-shot can invalidate both the inner and outer map iterators.
    const auto targets = found->second;
    for (const auto& [key, weak] : targets) {
        auto instance = weak.lock();
        if (!instance) continue;
        const auto wd = key.second;
        const auto watch = instance->watches_.at(wd);
        if (!(watch.mask & mask & kAllEvents)) continue;
        if (unlinked && (watch.mask & kExclUnlink)) continue;
        instance->Enqueue({wd, mask, event_cookie, std::string(name)});
        if (watch.mask & kOneshot) instance->Remove(wd);
    }
}

void VfsInotifyHub::Delete(std::uint64_t inode, bool directory) {
    static_cast<void>(directory);
    Emit(inode, 0x400, {}, 0, false);
    std::scoped_lock lock(mutex);
    const auto found = nodes.find(inode);
    if (found == nodes.end()) return;
    const auto targets = found->second;
    for (const auto& [key, weak] : targets)
        if (auto instance = weak.lock()) instance->Remove(key.second);
}

std::int32_t VirtualFileSystem::Impl::OpenInotify(bool non_blocking, bool close_on_exec) {
    {
        std::scoped_lock lock(inotify_->mutex);
        if (inotify_->instances >= kGuestInotifyLimits[0].value) throw VfsError(kEmfile, "inotify instance limit");
        ++inotify_->instances;
    }
    std::shared_ptr<InotifyInstance> instance;
    try {
        instance = std::make_shared<InotifyInstance>(inotify_, pipe_readiness_);
    } catch (...) {
        std::scoped_lock lock(inotify_->mutex);
        --inotify_->instances;
        throw;
    }
    return OpenObject(instance, {.read = true, .write = true, .non_blocking = non_blocking}, close_on_exec);
}

std::int32_t VirtualFileSystem::Impl::AddInotifyWatch(std::int32_t fd, std::string_view path, std::uint32_t mask) {
    std::scoped_lock lock(mutex_);
    const auto instance = std::dynamic_pointer_cast<InotifyInstance>(FindDescriptor(fd)->object);
    if (!instance) throw VfsError(kEinval, "descriptor is not inotify");
    if (!(mask & kAllEvents)) throw VfsError(kEinval, "inotify watch has no events");
    if (path.empty()) throw VfsError(kEnoent, "inotify watch path is empty");
    const auto normalized = ResolveDataPathLocked(path);
    const auto info = StatLocked(normalized);
    if ((mask & 0x01000000) && !info.is_directory) throw VfsError(kEnotdir, "inotify requires a directory");
    // The VFS has no symlink nodes; path aliases are namespace aliases and always resolve.
    if (!(info.Mode() & 0444U)) throw VfsError(kEacces, "inotify requires read permission");
    std::scoped_lock hub_lock(inotify_->mutex);
    for (auto& [wd, watch] : instance->watches_) {
        if (watch.inode != info.inode) continue;
        watch.mask = (mask & kMaskAdd) ? (watch.mask | mask) : mask;
        return wd;
    }
    if (inotify_->watch_count >= kGuestInotifyLimits[1].value) throw VfsError(kEnospc, "inotify watch limit");
    if (instance->next_wd_ > std::numeric_limits<std::int32_t>::max()) throw VfsError(kEnospc, "inotify wd exhausted");
    const auto wd = static_cast<std::int32_t>(instance->next_wd_++);
    instance->watches_.emplace(wd, Watch{info.inode, mask});
    inotify_->nodes[info.inode].emplace(std::pair{instance.get(), wd}, instance);
    ++inotify_->watch_count;
    inotify_->watched.store(true, std::memory_order_release);
    return wd;
}

void VirtualFileSystem::Impl::RemoveInotifyWatch(std::int32_t fd, std::int32_t wd) {
    const auto notify = InotifyNotify();
    const auto instance = std::dynamic_pointer_cast<InotifyInstance>(DescriptorObject(fd));
    if (!instance) throw VfsError(kEinval, "descriptor is not inotify");
    std::scoped_lock lock(inotify_->mutex);
    if (!instance->watches_.contains(wd)) throw VfsError(kEinval, "inotify watch not found");
    instance->Remove(wd);
}

void VirtualFileSystem::Impl::InotifyEventLocked(std::uint64_t inode, std::uint32_t mask, std::string_view name,
                                                 std::uint32_t cookie, bool unlinked) {
    if (!inotify_->watched.load(std::memory_order_acquire)) return;
    inotify_->Emit(inode, mask, name, cookie, unlinked);
}

void VirtualFileSystem::Impl::InotifyPathLocked(const std::string& path, std::uint32_t mask, bool directory,
                                                std::string_view spelling, std::uint32_t cookie) {
    if (!inotify_->watched.load(std::memory_order_acquire)) return;
    if (path == "/") return;
    const auto slash = path.rfind('/');
    const auto parent = slash == 0 ? std::string("/") : path.substr(0, slash);
    // Do not create an identity solely for an unwatched parent.
    const auto node = directory_inodes_.find(parent);
    if (node == directory_inodes_.end()) return;
    if (spelling.empty()) {
        const auto entry = directories_.find(path);
        spelling = entry == directories_.end() ? std::string_view(path) : std::string_view(entry->second);
    }
    const auto name = spelling.substr(spelling.rfind('/') + 1);
    InotifyEventLocked(node->second, mask | (directory ? kIsDir : 0), name, cookie);
}

void VirtualFileSystem::Impl::InotifyFileLocked(const File& file, std::uint32_t mask) {
    if (!inotify_->watched.load(std::memory_order_acquire)) return;
    if (file.notify_disabled || file.generated || file.character_device || file.canonical_path.starts_with("/proc/"))
        return;
    InotifyEventLocked(file.inode, mask, {}, 0, file.unlinked);
    const auto slash = file.canonical_path.rfind('/');
    const auto parent = slash == 0 ? std::string("/") : file.canonical_path.substr(0, slash);
    const auto node = directory_inodes_.find(parent);
    if (node != directory_inodes_.end())
        InotifyEventLocked(node->second, mask, file.spelling.substr(file.spelling.rfind('/') + 1), 0, file.unlinked);
}

void VirtualFileSystem::Impl::InotifyAccess(const File& file) {
    if (!inotify_->watched.load(std::memory_order_acquire)) return;
    std::scoped_lock lock(mutex_);
    InotifyFileLocked(file, 0x1);
}

void VirtualFileSystem::Impl::InotifyOpenLocked(OpenFile& open) {
    if (open.directory) {
        ++directory_open_counts_[open.directory->info.inode];
        InotifyEventLocked(open.directory->info.inode, 0x20 | kIsDir);
        InotifyPathLocked(open.directory->path, 0x20, true, open.directory->spelling);
    } else {
        ++open.file->open_descriptions;
        InotifyFileLocked(*open.file, 0x20);
    }
    open.on_close = [this, alive = std::weak_ptr<int>(lifetime_)](OpenFile& state) {
        if (!alive.expired()) InotifyClose(state);
    };
}

void VirtualFileSystem::Impl::InotifyClose(OpenFile& open) {
    const auto notify = InotifyNotify();
    std::scoped_lock lock(mutex_);
    const auto mask = open.writable ? 0x8U : 0x10U;
    if (open.directory) {
        const auto& directory = *open.directory;
        const auto inode = directory.info.inode;
        InotifyEventLocked(inode, mask | kIsDir);
        if (!directory.unlinked) InotifyPathLocked(directory.path, mask, true, directory.spelling);
        if (--directory_open_counts_.at(inode) == 0) {
            directory_open_counts_.erase(inode);
            if (directory.unlinked) InotifyDeleteLocked(inode, true);
        }
    } else {
        auto& file = *open.file;
        InotifyFileLocked(file, mask);
        if (--file.open_descriptions == 0 && file.unlinked) InotifyDeleteLocked(file.inode, false);
    }
}

void VirtualFileSystem::Impl::InotifyDeleteLocked(std::uint64_t inode, bool directory) {
    if (inotify_->watched.load(std::memory_order_acquire)) inotify_->Delete(inode, directory);
}

void VirtualFileSystem::Impl::InotifyUnlinkLocked(File& file) {
    file.unlinked = true;
    InotifyEventLocked(file.inode, 0x4);
    InotifyPathLocked(file.canonical_path, 0x200, false, file.spelling);
    if (file.open_descriptions == 0) InotifyDeleteLocked(file.inode, false);
}

void VirtualFileSystem::Impl::InotifyUnlinkDirectoryLocked(const std::string& path) {
    if (!inotify_->watched.load(std::memory_order_acquire)) return;
    const auto inode = DirectoryInodeLocked(path);
    InotifyEventLocked(inode, 0x4);
    const auto found = directories_.find(path);
    InotifyPathLocked(path, 0x200, true, found == directories_.end() ? path : found->second);
    if (!directory_open_counts_.contains(inode)) InotifyDeleteLocked(inode, true);
}

void VirtualFileSystem::Impl::InotifyMoveLocked(const std::string& source, const std::string& target,
                                                std::uint64_t inode, bool directory, std::string_view old_spelling,
                                                std::string_view new_spelling) {
    if (!inotify_->watched.load(std::memory_order_acquire)) return;
    // Serialized by the VFS namespace lock, including cookie allocation.
    if (++inotify_->cookie == 0) ++inotify_->cookie;
    InotifyPathLocked(source, 0x40, directory, old_spelling, inotify_->cookie);
    InotifyPathLocked(target, 0x80, directory, new_spelling, inotify_->cookie);
    InotifyEventLocked(inode, 0x800);
}

std::int32_t VirtualFileSystem::OpenInotify(bool non_blocking, bool close_on_exec) {
    return impl_->OpenInotify(non_blocking, close_on_exec);
}

std::int32_t VirtualFileSystem::AddInotifyWatch(std::int32_t fd, std::string_view path, std::uint32_t mask) {
    return impl_->AddInotifyWatch(fd, path, mask);
}

void VirtualFileSystem::RemoveInotifyWatch(std::int32_t fd, std::int32_t wd) {
    impl_->RemoveInotifyWatch(fd, wd);
}
}  // namespace ogplay::runtime
