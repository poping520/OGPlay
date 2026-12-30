// In-process DownloadManager backend. Semantics follow pinned API19
// DownloadProvider/DownloadThread/DownloadInfo; no provider/service process.
#include "catalog.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#include "ogplay/hal/host_environment.h"
#include "ogplay/runtime/database/database_runtime.h"
#include "ogplay/runtime/net/guest_network.h"
#include "ogplay/runtime/net/http_download.h"
#include "ogplay/runtime/vfs/vfs.h"

namespace ogplay::runtime {
namespace {
using DbValue = database::Value;
using Values = std::map<std::string, DbValue>;

std::int64_t Integer(const DbValue& value) {
    if (const auto* n = std::get_if<std::int64_t>(&value)) return *n;
    if (const auto* s = std::get_if<std::string>(&value)) {
        std::int64_t n{};
        const auto [end, error] = std::from_chars(s->data(), s->data() + s->size(), n);
        if (error == std::errc{} && end == s->data() + s->size()) return n;
    }
    return 0;
}

std::string Text(const DbValue& value) {
    if (const auto* s = std::get_if<std::string>(&value)) return *s;
    if (const auto* n = std::get_if<std::int64_t>(&value)) return std::to_string(*n);
    return {};
}

const std::set<std::string> kTextColumns{"uri",
                                         "entity",
                                         "hint",
                                         "_data",
                                         "mimetype",
                                         "notificationpackage",
                                         "notificationclass",
                                         "notificationextras",
                                         "cookiedata",
                                         "useragent",
                                         "referer",
                                         "title",
                                         "description",
                                         "etag",
                                         "mediaprovider_uri",
                                         "errorMsg"};
const std::set<std::string> kIntegerColumns{"_id",
                                            "no_integrity",
                                            "destination",
                                            "visibility",
                                            "control",
                                            "status",
                                            "lastmod",
                                            "total_bytes",
                                            "current_bytes",
                                            "is_public_api",
                                            "allowed_network_types",
                                            "allow_roaming",
                                            "allow_metered",
                                            "is_visible_in_downloads_ui",
                                            "deleted",
                                            "scanned",
                                            "allow_write",
                                            "numfailed",
                                            "bypass_recommended_size_limit"};
const std::set<std::string> kBooleanColumns{
    "no_integrity", "is_public_api", "allow_roaming", "allow_metered", "is_visible_in_downloads_ui", "allow_write"};

bool Column(std::string_view name) {
    return kTextColumns.contains(std::string(name)) || kIntegerColumns.contains(std::string(name));
}

std::string Normalize(std::string_view path) {
    if (path.empty() || path.front() != '/' || path.find('\0') != path.npos)
        throw dexvm::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", "invalid download path"};
    std::vector<std::string> parts;
    std::size_t at = 1;
    while (at < path.size()) {
        const auto end = path.find('/', at);
        auto part = std::string(path.substr(at, end == path.npos ? path.size() - at : end - at));
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!part.empty() && part != ".")
            parts.push_back(std::move(part));
        if (end == path.npos) break;
        at = end + 1;
    }
    std::string out;
    for (const auto& part : parts)
        out += "/" + part;
    return out.empty() ? "/" : out;
}

void MakeParents(VirtualFileSystem& vfs, const std::string& path) {
    for (auto at = path.find('/', 1); at != path.npos; at = path.find('/', at + 1)) {
        const auto dir = path.substr(0, at);
        try {
            vfs.CreateDirectory(dir);
        } catch (const VfsError& e) {
            if (e.ErrorNumber() != 17) throw;
        }
    }
}

bool Exists(VirtualFileSystem& vfs, const std::string& path) {
    try {
        static_cast<void>(vfs.Stat(path));
        return true;
    } catch (const VfsError& e) {
        if (e.ErrorNumber() == 2) return false;
        throw;
    }
}

void RemoveIfPresent(VirtualFileSystem& vfs, const std::string& path) {
    if (path.empty()) return;
    try {
        vfs.RemoveFile(path);
    } catch (const VfsError& e) {
        if (e.ErrorNumber() != 2) throw;
    }
}
}  // namespace

class LocalDownloads final {
public:
    struct Events {
        bool changed{};
        std::vector<std::int64_t> completed;
    };

    VirtualFileSystem& vfs;
    net::GuestNetworkStack* network;
    std::shared_ptr<hal::Clock> clock;
    std::function<std::int64_t()> wall;
    std::function<void()> wake;
    std::string cache;
    std::shared_ptr<database::Connection> db;
    std::mutex mutex;
    std::condition_variable changed;
    bool stopping{}, connected{}, dirty{}, cancel{};
    std::int64_t active{};
    std::vector<std::int64_t> completed;
    std::map<std::int64_t, std::vector<std::pair<std::string, std::string>>> request_headers;
    std::map<std::int64_t, std::uint64_t> retry_at;
    std::map<std::int64_t, std::string> destinations;
    std::map<std::int64_t, unsigned> cache_generation;
    std::thread worker;

    LocalDownloads(VirtualFileSystem& fs, net::GuestNetworkStack* net, std::shared_ptr<hal::Clock> timer,
                   std::function<std::int64_t()> now, std::function<void()> notify, std::string directory)
        : vfs(fs), network(net), clock(std::move(timer)), wall(std::move(now)), wake(std::move(notify)),
          cache(std::move(directory)) {
        db = database::Connection::Open(vfs, ":memory:", {}, wall);
        std::string sql = "CREATE TABLE downloads(_id INTEGER PRIMARY KEY AUTOINCREMENT";
        for (const auto& c : kTextColumns)
            sql += "," + c + " TEXT";
        for (const auto& c : kIntegerColumns)
            if (c != "_id") sql += "," + c + " INTEGER DEFAULT 0";
        db->Execute(sql + ")");
        worker = std::thread([this] { Run(); });
    }

    ~LocalDownloads() { Stop(); }

    void Dirty() {
        dirty = true;
        wake();
    }

    void SetConnected(bool value) {
        std::scoped_lock lock(mutex);
        if (connected != value) {
            connected = value;
            changed.notify_all();
        }
    }

    database::Result Query(std::string sql, const std::vector<DbValue>& args = {}) {
        std::scoped_lock lock(mutex);
        return db->Query(sql, args);
    }

    std::int64_t Insert(Values values, std::vector<std::pair<std::string, std::string>> headers) {
        std::scoped_lock lock(mutex);
        const auto count = db->Query("SELECT COUNT(*) FROM downloads");
        if (Integer(count.rows[0][0]) >= 1024) throw std::length_error("session download table exhausted");
        const bool completed_row = Integer(values["destination"]) == 6;
        values["status"] = std::int64_t(completed_row ? 200 : 190);
        if (!completed_row) values["total_bytes"] = std::int64_t(-1);
        values["current_bytes"] = std::int64_t(0);
        values["lastmod"] = wall();
        if (!values.contains("title")) values["title"] = std::string{};
        if (!values.contains("description")) values["description"] = std::string{};
        std::string sql = "INSERT INTO downloads(", placeholders;
        std::vector<DbValue> args;
        for (const auto& [key, value] : values) {
            if (!args.empty()) {
                sql += ",";
                placeholders += ",";
            }
            sql += key;
            placeholders += "?";
            args.push_back(value);
        }
        db->Execute(sql + ") VALUES(" + placeholders + ")", args);
        const auto id = db->LastInsertRowId();
        request_headers[id] = std::move(headers);
        destinations[id] = Text(values["_data"]);
        Dirty();
        changed.notify_all();
        return id;
    }

    void UpdateValues(std::int64_t id, const Values& values) {
        std::string sql = "UPDATE downloads SET ";
        std::vector<DbValue> args;
        for (const auto& [key, value] : values) {
            if (!args.empty()) sql += ",";
            sql += key + "=?";
            args.push_back(value);
        }
        if (args.empty()) return;
        args.emplace_back(id);
        db->Execute(sql + " WHERE _id=?", args);
        Dirty();
    }

    void Remove(const std::vector<std::int64_t>& ids) {
        for (const auto id : ids) {
            std::unique_lock lock(mutex);
            const auto rows = db->Query("SELECT _data FROM downloads WHERE _id=?", std::array<DbValue, 1>{id});
            if (rows.rows.empty()) continue;
            const auto path = Text(rows.rows[0][0]);
            UpdateValues(id, {{"deleted", std::int64_t(1)}});
            if (active == id) {
                cancel = true;
                changed.notify_all();
                changed.wait(lock, [&] { return active != id; });
            }
            // The supported destinations are FILE_URI, cache, or addCompletedDownload:
            // DownloadService removes their files when the row is deleted.
            RemoveIfPresent(vfs, Temporary(id));
            RemoveIfPresent(vfs, path);
            db->Execute("DELETE FROM downloads WHERE _id=?", std::array<DbValue, 1>{id});
            request_headers.erase(id);
            retry_at.erase(id);
            std::erase(completed, id);
            Dirty();
        }
    }

    void Update(const std::vector<std::int64_t>& ids, Values values) {
        if (values.contains("deleted") && Integer(values.at("deleted")) == 1) {
            Remove(ids);
            return;
        }
        for (const auto id : ids) {
            std::unique_lock lock(mutex);
            const bool restart = values.contains("status") && Integer(values.at("status")) == 190;
            const bool pause = values.contains("control") && Integer(values.at("control")) == 1;
            if ((restart || pause) && active == id) {
                cancel = true;
                changed.notify_all();
                changed.wait(lock, [&] { return active != id; });
            }
            if (restart) {
                RemoveIfPresent(vfs, Temporary(id));
                ++cache_generation[id];
                retry_at.erase(id);
                values["etag"] = std::string{};
            }
            if (pause) values["status"] = std::int64_t(193);
            UpdateValues(id, values);
            changed.notify_all();
        }
    }

    Events Drain() {
        std::scoped_lock lock(mutex);
        Events events{std::exchange(dirty, false), {}};
        events.completed.swap(completed);
        return events;
    }

    std::string Temporary(std::int64_t id) const { return cache + "/" + std::to_string(id) + ".part"; }

    void Stop() {
        {
            std::scoped_lock lock(mutex);
            stopping = true;
            cancel = true;
            changed.notify_all();
        }
        if (worker.joinable()) worker.join();
    }

private:
    struct Job {
        std::int64_t id{}, offset{}, failures{}, destination{};
        std::string url, path, etag, mime;
        std::vector<std::pair<std::string, std::string>> headers;
    };

    std::optional<Job> Next() {
        const auto rows = db->Query(
            "SELECT _id,uri,_data,etag,current_bytes,numfailed,destination,mimetype,"
            "status,control,allowed_network_types FROM downloads WHERE deleted=0 AND status IN(190,193,194,195,196) ORDER BY _id");
        for (const auto& r : rows.rows) {
            const auto id = Integer(r[0]), status = Integer(r[8]);
            int waiting = 0;
            if (Integer(r[9]) == 1)
                waiting = 193;
            else if (!connected || !(Integer(r[10]) & 2))
                waiting = 195;
            else if (status == 194 && retry_at[id] > clock->Ticks())
                continue;
            if (waiting) {
                if (status != waiting) UpdateValues(id, {{"status", std::int64_t(waiting)}, {"lastmod", wall()}});
                continue;
            }
            Job job{id,         Integer(r[4]), Integer(r[5]), Integer(r[6]),      Text(r[1]),
                    Text(r[2]), Text(r[3]),    Text(r[7]),    request_headers[id]};
            if (job.path.empty())
                job.path = destinations[id].empty() ? cache + "/" + std::to_string(id) + "-" +
                                                          std::to_string(cache_generation[id]) + ".download"
                                                    : destinations[id];
            active = id;
            cancel = false;
            UpdateValues(id, {{"status", std::int64_t(192)}, {"_data", job.path}, {"lastmod", wall()}});
            return job;
        }
        return std::nullopt;
    }

    void Run() noexcept {
        try {
            for (;;) {
                std::optional<Job> job;
                {
                    std::unique_lock lock(mutex);
                    if (stopping) break;
                    job = Next();
                    if (!job) {
                        changed.wait_for(lock, std::chrono::milliseconds(20));
                        continue;
                    }
                }
                Execute(*job);
                {
                    std::scoped_lock lock(mutex);
                    active = 0;
                    changed.notify_all();
                }
            }
        } catch (const std::exception& error) {
            std::scoped_lock lock(mutex);
            if (active) {
                UpdateValues(
                    active,
                    {{"status", std::int64_t(491)}, {"errorMsg", std::string(error.what())}, {"lastmod", wall()}});
                completed.push_back(active);
            }
            active = 0;
            stopping = true;
            changed.notify_all();
        }
        // Session rows vanish at teardown; only completed final files survive.
        try {
            for (const auto& entry : vfs.ListDirectory(cache))
                if (entry.name.ends_with(".part")) RemoveIfPresent(vfs, cache + "/" + entry.name);
        } catch (const VfsError& error) {
            if (error.ErrorNumber() != 2 && network && network->Config().logger)
                network->Config().logger->Write(base::LogLevel::error, "runtime.downloads.cleanup", error.what());
        }
    }

    void Execute(Job& job) {
        int status = 200;
        std::string error;
        std::int32_t fd = -1;
        std::int64_t current = job.offset, total = -1;
        std::uint32_t retry_after{};
        const auto stop = [&] {
            std::scoped_lock lock(mutex);
            return stopping || cancel || !connected;
        };
        try {
            MakeParents(vfs, Temporary(job.id));
            MakeParents(vfs, job.path);
            if (Exists(vfs, job.path))
                status = 488;
            else {
                if (current > 0 && job.etag.empty()) {
                    status = 489;
                } else {
                    if (current == 0) RemoveIfPresent(vfs, Temporary(job.id));
                    fd = vfs.Open(Temporary(job.id), {.write = true, .create = true, .append = current > 0});
                    const auto result = net::DownloadHttpGet(
                        *network, *clock, {job.url, job.headers, current, job.etag}, stop, wall,
                        [&](const net::HttpDownloadResponse& response) {
                            total = response.total;
                            if (!response.etag.empty()) job.etag = response.etag;
                            std::scoped_lock lock(mutex);
                            db->Execute(
                                "UPDATE downloads SET title=CASE WHEN title IS NULL OR title='' THEN ? ELSE title END WHERE _id=?",
                                std::array<DbValue, 2>{job.path.substr(job.path.rfind('/') + 1), job.id});
                            UpdateValues(job.id, {{"total_bytes", total},
                                                  {"etag", job.etag},
                                                  {"mimetype", job.mime.empty() ? response.mime : job.mime},
                                                  {"lastmod", wall()}});
                        },
                        [&](std::span<const std::byte> bytes) {
                            while (!bytes.empty()) {
                                if (stop()) throw std::runtime_error("download cancelled");
                                const auto written = vfs.Write(fd, bytes);
                                if (!written) throw std::runtime_error("download file write made no progress");
                                bytes = bytes.subspan(written);
                                current += static_cast<std::int64_t>(written);
                                std::scoped_lock lock(mutex);
                                UpdateValues(job.id, {{"current_bytes", current}, {"lastmod", wall()}});
                            }
                        });
                    error = result.detail;
                    retry_after = result.response.retry_after_seconds;
                    using Error = net::HttpDownloadError;
                    switch (result.error) {
                    case Error::none:
                        status = result.response.status;
                        if (status == 206)
                            status = 200;
                        else if (status == 416)
                            status = 489;
                        else if (status >= 300 && status < 400)
                            status = 493;
                        else if (status != 200 && !(status >= 400 && status < 600))
                            status = 494;
                        break;
                    case Error::offline: status = 195; break;
                    case Error::cancelled: status = 490; break;
                    case Error::transport: status = current > 0 && job.etag.empty() ? 489 : 495; break;
                    case Error::redirects: status = 497; break;
                    case Error::cannot_resume: status = 489; break;
                    case Error::tls: status = 495; break;
                    case Error::protocol: status = 495; break;
                    }
                }
            }
        } catch (const VfsError& e) {
            status = e.ErrorNumber() == 28 || e.ErrorNumber() == 122 ? 198 : 492;
            error = e.what();
        } catch (const std::exception& e) {
            status = stop() ? 490 : 491;
            error = e.what();
        }
        if (fd >= 0) {
            try {
                if (status == 200) vfs.Flush(fd);
                vfs.Close(fd);
                fd = -1;
            } catch (const VfsError& e) {
                status = e.ErrorNumber() == 28 || e.ErrorNumber() == 122 ? 198 : 492;
                error = e.what();
                try {
                    vfs.Close(fd);
                } catch (const VfsError&) {
                }
            }
        }
        std::unique_lock lock(mutex);
        if (stopping || cancel) {
            // Pause/update/delete owns the subsequent row transition.
            return;
        }
        if (!connected) status = 195;
        auto failures = job.failures;
        if (status == 495 || status == 500 || status == 503) {
            failures = current > job.offset ? 1 : failures + 1;
            if (failures < 5) {
                status = 194;
                std::array<std::byte, 4> random{};
                hal::FillSecureRandom(random);
                std::uint32_t fuzz{};
                for (const auto b : random)
                    fuzz = (fuzz << 8U) | std::to_integer<std::uint32_t>(b);
                fuzz %= 1001;
                const auto millis =
                    retry_after ? std::uint64_t(std::clamp(retry_after, 30U, 86400U)) * 1000U + (fuzz % 31U) * 1000U
                                : std::uint64_t(30) * (1000 + fuzz) * (1ULL << static_cast<unsigned>(failures - 1));
                retry_at[job.id] = clock->Ticks() + millis * clock->TicksPerSecond() / 1000;
            }
        }
        if (status == 200) {
            try {
                if (Exists(vfs, job.path))
                    status = 488;
                else
                    vfs.Rename(Temporary(job.id), job.path);
            } catch (const VfsError& e) {
                status = e.ErrorNumber() == 28 ? 198 : 492;
                error = e.what();
            }
            if (total < 0) total = current;
        }
        if (status >= 400) RemoveIfPresent(vfs, Temporary(job.id));
        UpdateValues(job.id, {{"status", std::int64_t(status)},
                              {"current_bytes", current},
                              {"total_bytes", total},
                              {"_data", status >= 400 ? DbValue{} : DbValue(job.path)},
                              {"numfailed", failures},
                              {"errorMsg", error},
                              {"lastmod", wall()}});
        if (status == 200 || status >= 400) {
            completed.push_back(job.id);
            Dirty();
        }
    }
};
}  // namespace ogplay::runtime

namespace ogplay::runtime::android_intrinsics {
namespace {
using Ref = dx::VmObjectRef;
using V = dx::VmValue;
constexpr auto kBatchProvider = "Lorg/ogplay/framework/DownloadsBatchProvider;";
constexpr auto kBatchConstructor = "(Landroid/content/IContentProvider;Ljava/lang/String;)V";

[[noreturn]] void Invalid(std::string text) {
    throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", std::move(text)};
}

std::vector<std::string> Strings(dx::Interpreter& vm, Ref array) {
    std::vector<std::string> out;
    if (!array.IsValid()) return out;
    for (JniSize i = 0; i < vm.Model().ArrayLength(array); ++i)
        out.push_back(vm.StringUtf8(vm.Model().GetObjectElement(array, i)));
    return out;
}

Ref Uri(dx::Interpreter& vm, const std::string& text) {
    const auto type = vm.Linker().ResolveDescriptor("Landroid/net/Uri;");
    const auto parse = *vm.Linker().FindDirectMethod(type, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
    const auto string = vm.NewStringUtf8(text);
    const auto root = vm.ProtectReferences(std::array{string});
    const auto outcome = vm.Call(parse, std::array{V::Ref(string)});
    if (outcome.exception.IsValid()) throw dx::VmJavaThrow{"", "", outcome.exception};
    return outcome.value.ref;
}

void Caller(dx::IntrinsicContext& call, const Context& context) {
    if (!call.arguments[0].ref.IsValid() || call.vm.StringUtf8(call.arguments[0].ref) != context->package_name)
        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "downloads are confined to the calling package"};
}

struct Path {
    std::optional<std::int64_t> id;
    bool mine{};
};

Path ParsePath(dx::Interpreter& vm, Ref uri) {
    const auto authority = CallAndroidMethod(vm, uri, "getAuthority", "()Ljava/lang/String;").ref;
    if (!authority.IsValid() || vm.StringUtf8(authority) != "downloads") Invalid("unknown downloads authority");
    const auto path_ref = CallAndroidMethod(vm, uri, "getPath", "()Ljava/lang/String;").ref;
    const auto path = vm.StringUtf8(path_ref);
    const auto slash = path.find('/', 1);
    const auto name = path.substr(1, slash == path.npos ? path.size() - 1 : slash - 1);
    if (name != "my_downloads" && name != "all_downloads" && name != "download" && name != "public_downloads")
        Invalid("unknown downloads URI");
    Path out{{}, name == "my_downloads" || name == "download"};
    if (slash != path.npos) {
        const auto text = std::string_view(path).substr(slash + 1);
        std::int64_t n{};
        const auto [end, e] = std::from_chars(text.data(), text.data() + text.size(), n);
        if (e != std::errc{} || end != text.data() + text.size() || n < 1) Invalid("invalid download ID");
        out.id = n;
    }
    if (name == "public_downloads" && !out.id) Invalid("public download requires ID");
    return out;
}

void ValidateSelection(const std::string& text) {
    // Same bounded selection language as DownloadProvider.Helpers.validateSelection:
    // column comparisons, parentheses, AND/OR/IS/NULL, literals and bind args.
    for (std::size_t at = 0; at < text.size();) {
        const auto c = text[at];
        if (c == '\'') {
            ++at;
            bool closed = false;
            while (at < text.size()) {
                if (text[at++] == '\'') {
                    if (at < text.size() && text[at] == '\'') {
                        ++at;
                        continue;
                    }
                    closed = true;
                    break;
                }
            }
            if (!closed) Invalid("unterminated SQL literal");
            continue;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            const auto start = at++;
            while (at < text.size() && (std::isalnum(static_cast<unsigned char>(text[at])) || text[at] == '_'))
                ++at;
            const auto token = text.substr(start, at - start);
            if (!Column(token) && token != "AND" && token != "OR" && token != "IS" && token != "NULL" && token != "NOT")
                Invalid("invalid selection column: " + token);
        } else {
            if (!(std::isdigit(static_cast<unsigned char>(c)) ||
                  std::string_view(" ()?=<>!\t\n").find(c) != std::string_view::npos))
                Invalid("invalid SQL selection");
            ++at;
        }
    }
}

std::pair<std::string, std::vector<DbValue>> Where(dx::IntrinsicContext& call, const Path& path, std::size_t index) {
    std::string where = "1";
    std::vector<DbValue> args;
    if (path.id) {
        where += " AND _id=?";
        args.emplace_back(*path.id);
    }
    if (call.arguments[index].ref.IsValid()) {
        const auto selection = call.vm.StringUtf8(call.arguments[index].ref);
        ValidateSelection(selection);
        if (!selection.empty()) where += " AND (" + selection + ")";
    }
    for (const auto& s : Strings(call.vm, call.arguments[index + 1].ref))
        args.emplace_back(s);
    return {where, args};
}

Values ReadValues(dx::Interpreter& vm, Ref object) {
    if (!object.IsValid()) Invalid("null download values");
    Values out;
    const auto keys = CallAndroidMethod(vm, object, "keySet", "()Ljava/util/Set;").ref;
    const auto keys_root = vm.ProtectReferences(std::array{keys});
    const auto iterator = CallAndroidMethod(vm, keys, "iterator", "()Ljava/util/Iterator;").ref;
    const auto iterator_root = vm.ProtectReferences(std::array{iterator});
    while (CallAndroidMethod(vm, iterator, "hasNext", "()Z").AsInt()) {
        const auto key = CallAndroidMethod(vm, iterator, "next", "()Ljava/lang/Object;").ref;
        const auto root = vm.ProtectReferences(std::array{key});
        const auto name = vm.StringUtf8(key);
        Ref value;
        std::string getter, signature;
        if (kBooleanColumns.contains(name)) {
            getter = "getAsBoolean";
            signature = "(Ljava/lang/String;)Ljava/lang/Boolean;";
        } else if (kIntegerColumns.contains(name)) {
            getter = "getAsLong";
            signature = "(Ljava/lang/String;)Ljava/lang/Long;";
        } else {
            getter = "getAsString";
            signature = "(Ljava/lang/String;)Ljava/lang/String;";
        }
        value = CallAndroidMethod(vm, object, getter.c_str(), signature.c_str(), {V::Ref(key)}).ref;
        if (!value.IsValid())
            out[name] = DbValue{};
        else if (kBooleanColumns.contains(name))
            out[name] = std::int64_t(CallAndroidMethod(vm, value, "booleanValue", "()Z").AsInt());
        else if (kIntegerColumns.contains(name))
            out[name] = CallAndroidMethod(vm, value, "longValue", "()J").AsLong();
        else
            out[name] = vm.StringUtf8(value);
    }
    return out;
}

std::shared_ptr<LocalDownloads> Service(const Context& context) {
    std::shared_ptr<LocalDownloads> service;
    {
        // Shutdown observers may run beside guest threads: publish and retire
        // the worker under the scheduler lock so none is created after Stop.
        std::scoped_lock lock(context->scheduler_mutex);
        if (context->scheduler_shutdown)
            throw dx::VmJavaThrow{"Ljava/lang/IllegalStateException;", "download session is closed"};
        if (!context->downloads) {
            if (!context->vfs) throw std::logic_error("downloads require session VFS");
            const std::weak_ptr<DexVmAndroidContext> weak = context;
            context->downloads = std::make_shared<LocalDownloads>(
                *context->vfs, context->network, context->stall_clock,
                [weak] {
                    const auto c = weak.lock();
                    return c ? c->WallTimeMillis() : 0;
                },
                [weak] {
                    if (const auto c = weak.lock()) {
                        {
                            std::scoped_lock lock(c->scheduler_mutex);
                            for (const auto& [_, q] : c->message_queues)
                                if (q->context_token == 1) q->wake = true;
                        }
                        NotifyAndroidScheduler(*c);
                    }
                },
                "/data/data/" + context->package_name + "/cache/ogplay-downloads");
        }
        service = context->downloads;
    }
    service->SetConnected(IsSimulatedWifiConnected(context));
    return service;
}

std::vector<std::int64_t> Ids(const std::shared_ptr<LocalDownloads>& service, const std::string& where,
                              const std::vector<DbValue>& args) {
    std::vector<std::int64_t> out;
    for (const auto& row : service->Query("SELECT _id FROM downloads WHERE " + where, args).rows)
        out.push_back(Integer(row[0]));
    return out;
}

Ref Cursor(dx::Interpreter& vm, const database::Result& result) {
    const auto columns = NewServiceArray(vm, "[Ljava/lang/String;", static_cast<JniSize>(result.columns.size()));
    const auto columns_root = vm.ProtectReferences(std::array{columns});
    for (std::size_t i = 0; i < result.columns.size(); ++i)
        vm.Model().SetObjectElement(columns, static_cast<JniSize>(i), vm.NewStringUtf8(result.columns[i]));
    const auto cursor =
        NewPlatformObject(vm, "Landroid/database/MatrixCursor;", "([Ljava/lang/String;)V", {V::Ref(columns)});
    const auto cursor_root = vm.ProtectReferences(std::array{cursor});
    for (const auto& row : result.rows) {
        const auto builder =
            CallAndroidMethod(vm, cursor, "newRow", "()Landroid/database/MatrixCursor$RowBuilder;").ref;
        const auto builder_root = vm.ProtectReferences(std::array{builder});
        for (const auto& value : row) {
            Ref cell;
            if (const auto* n = std::get_if<std::int64_t>(&value))
                cell = NewPlatformObject(vm, "Ljava/lang/Long;", "(J)V", {V::Long(*n)});
            else if (const auto* s = std::get_if<std::string>(&value))
                cell = vm.NewStringUtf8(*s);
            const auto cell_root = vm.ProtectReferences(std::array{cell});
            static_cast<void>(CallAndroidMethod(
                vm, builder, "add", "(Ljava/lang/Object;)Landroid/database/MatrixCursor$RowBuilder;", {V::Ref(cell)}));
        }
    }
    return cursor;
}

std::string Projection(const std::vector<std::string>& columns) {
    if (columns.empty())
        return "_id,entity,_data,mimetype,visibility,destination,control,status,lastmod,"
               "notificationpackage,notificationclass,total_bytes,current_bytes,title,description,uri,"
               "is_visible_in_downloads_ui,hint,mediaprovider_uri,deleted,title AS _display_name,total_bytes AS _size";
    std::string sql;
    for (const auto& column : columns) {
        auto expression = column;
        if (column == "_display_name")
            expression = "title AS _display_name";
        else if (column == "_size")
            expression = "total_bytes AS _size";
        else {
            const auto as = column.find(" AS ");
            const auto base = column.substr(0, as);
            if (!Column(base) && base != "'placeholder'") Invalid("invalid projection: " + column);
            if (as != column.npos) {
                const auto alias = column.substr(as + 4);
                if (alias.empty() ||
                    !std::ranges::all_of(alias, [](unsigned char c) { return std::isalnum(c) || c == '_'; }))
                    Invalid("invalid column alias");
            }
        }
        if (!sql.empty()) sql += ",";
        sql += expression;
    }
    return sql;
}

std::string Sort(std::string text) {
    if (text.empty()) return {};
    std::string clean;
    std::size_t at = 0;
    while (at < text.size()) {
        const auto start = at;
        while (at < text.size() && (std::isalnum(static_cast<unsigned char>(text[at])) || text[at] == '_'))
            ++at;
        const auto word = text.substr(start, at - start);
        if (!word.empty() && !Column(word) && word != "ASC" && word != "DESC") Invalid("invalid download sort order");
        clean += word;
        if (at < text.size()) {
            if (text[at] != ' ' && text[at] != ',') Invalid("invalid download sort order");
            clean += text[at++];
        }
    }
    return " ORDER BY " + clean;
}
}  // namespace

void StopLocalDownloads(DexVmAndroidContext& context) {
    // Retire the in-memory SQLite connection while its VFS/Clock owners live.
    std::shared_ptr<LocalDownloads> downloads;
    {
        std::scoped_lock lock(context.scheduler_mutex);
        downloads = std::exchange(context.downloads, {});
    }
    if (downloads) downloads->Stop();
}

void PumpLocalDownloads(dx::Interpreter& vm, const Context& context) {
    std::shared_ptr<LocalDownloads> service;
    {
        std::scoped_lock lock(context->scheduler_mutex);
        if (context->scheduler_shutdown) return;
        service = context->downloads;
    }
    if (!service) return;
    const auto events = service->Drain();
    if (events.changed) {
        const auto uri = Uri(vm, "content://downloads/my_downloads");
        const auto root = vm.ProtectReferences(std::array{uri});
        const auto content = GetLocalServiceInterface(vm, "content", "Landroid/content/IContentService$Stub;",
                                                      "Landroid/content/IContentService;");
        static_cast<void>(CallAndroidMethod(vm, content, "notifyChange",
                                            "(Landroid/net/Uri;Landroid/database/IContentObserver;ZZI)V",
                                            {V::Ref(uri), V::Ref(Ref{}), V::Int(0), V::Int(0), V::Int(0)}));
    }
    for (const auto id : events.completed) {
        const auto intent = NewPlatformObject(vm, "Landroid/content/Intent;", "(Ljava/lang/String;)V",
                                              {V::Ref(vm.NewStringUtf8("android.intent.action.DOWNLOAD_COMPLETE"))});
        const auto root = vm.ProtectReferences(std::array{intent});
        static_cast<void>(CallAndroidMethod(vm, intent, "setPackage", "(Ljava/lang/String;)Landroid/content/Intent;",
                                            {V::Ref(vm.NewStringUtf8(context->package_name))}));
        static_cast<void>(CallAndroidMethod(vm, intent, "putExtra", "(Ljava/lang/String;J)Landroid/content/Intent;",
                                            {V::Ref(vm.NewStringUtf8("extra_download_id")), V::Long(id)}));
        const auto am = GetLocalServiceInterface(vm, "activity", "Landroid/app/ActivityManagerNative;",
                                                 "Landroid/app/IActivityManager;");
        static_cast<void>(CallAndroidMethod(
            vm, am, "broadcastIntent",
            "(Landroid/app/IApplicationThread;Landroid/content/Intent;Ljava/lang/String;Landroid/content/IIntentReceiver;ILjava/lang/String;Landroid/os/Bundle;Ljava/lang/String;IZZI)I",
            {V::Ref(Ref{}), V::Ref(intent), V::Ref(Ref{}), V::Ref(Ref{}), V::Int(0), V::Ref(Ref{}), V::Ref(Ref{}),
             V::Ref(Ref{}), V::Int(-1), V::Int(0), V::Int(0), V::Int(0)}));
    }
}

// ContentProviderOperation.apply requires a ContentProvider, not an IContentProvider.
// Keep back references, expected counts and assertion queries in the ROM implementation.
Decl Declare_DownloadsBatchProvider_Class() {
    constexpr auto base = "Landroid/content/ContentProvider;";
    auto builder = dx::IntrinsicClassBuilder::Class(kBatchProvider, base);
    const auto provider = builder.BoundInstanceField("provider", "Landroid/content/IContentProvider;", dx::kAccPrivate);
    const auto caller = builder.BoundInstanceField("caller", "Ljava/lang/String;", dx::kAccPrivate);
    builder.Constructor(kBatchConstructor, [=](dx::IntrinsicContext& call) {
        const auto type = call.vm.Linker().ResolveDescriptor(base);
        const auto result =
            call.vm.Call(*call.vm.Linker().FindDirectMethod(type, "<init>", "()V"), std::array{V::Ref(call.receiver)});
        if (result.exception.IsValid()) throw dx::VmJavaThrow{"", "", result.exception};
        dx::IntrinsicCall fields(call);
        fields.SetRef(provider, call.arguments[0].ref);
        fields.SetRef(caller, call.arguments[1].ref);
        return V::Void();
    });
    builder.OverrideMethod("onCreate", "()Z", [](dx::IntrinsicContext&) { return V::Int(1); });
    builder.OverrideMethod("getType", "(Landroid/net/Uri;)Ljava/lang/String;", [provider](dx::IntrinsicContext& call) {
        return CallAndroidMethod(call.vm, dx::IntrinsicCall(call).GetRef(provider), "getType",
                                 "(Landroid/net/Uri;)Ljava/lang/String;", {call.arguments[0]});
    });
    const auto forward = [=](const char* name, const char* signature, bool cancellation = false) {
        return [=](dx::IntrinsicContext& call) {
            dx::IntrinsicCall fields(call);
            std::vector<V> args{V::Ref(fields.GetRef(caller))};
            args.insert(args.end(), call.arguments.begin(), call.arguments.end());
            if (cancellation) args.push_back(V::Ref(Ref{}));
            return CallAndroidMethod(call.vm, fields.GetRef(provider), name, signature, std::move(args));
        };
    };
    builder.OverrideMethod(
        "insert", "(Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;",
        forward("insert", "(Ljava/lang/String;Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;"));
    builder.OverrideMethod(
        "update", "(Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I",
        forward(
            "update",
            "(Ljava/lang/String;Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I"));
    builder.OverrideMethod(
        "delete", "(Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I",
        forward("delete", "(Ljava/lang/String;Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I"));
    builder.OverrideMethod(
        "query",
        "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
        forward(
            "query",
            "(Ljava/lang/String;Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Landroid/os/ICancellationSignal;)Landroid/database/Cursor;",
            true));
    return std::move(builder).Build();
}

Decl Declare_local_DownloadsProvider_Class(const Context& context) {
    auto builder = dx::IntrinsicClassBuilder::Class("Lorg/ogplay/framework/LocalDownloadsProvider;",
                                                    "Landroid/os/Binder;", {"Landroid/content/IContentProvider;"});
    builder.Constructor("()V", [](dx::IntrinsicContext& call) {
        const auto type = call.vm.Linker().ResolveDescriptor("Landroid/os/Binder;");
        const auto result =
            call.vm.Call(*call.vm.Linker().FindDirectMethod(type, "<init>", "()V"), std::array{V::Ref(call.receiver)});
        if (result.exception.IsValid()) call.vm.SetPendingException(result.exception);
        return V::Void();
    });
    builder.VirtualMethod("asBinder", "()Landroid/os/IBinder;",
                          [](dx::IntrinsicContext& call) { return V::Ref(call.receiver); });
    const auto batch = [context](dx::IntrinsicContext& call, const char* name, const char* signature) {
        Caller(call, context);
        const auto adapter =
            NewPlatformObject(call.vm, kBatchProvider, kBatchConstructor, {V::Ref(call.receiver), call.arguments[0]});
        const auto root = call.vm.ProtectReferences(std::array{adapter});
        return CallAndroidMethod(call.vm, adapter, name, signature,
                                 std::vector<V>(call.arguments.begin() + 1, call.arguments.end()));
    };
    builder.VirtualMethod("bulkInsert", "(Ljava/lang/String;Landroid/net/Uri;[Landroid/content/ContentValues;)I",
                          [batch](dx::IntrinsicContext& call) {
                              return batch(call, "bulkInsert", "(Landroid/net/Uri;[Landroid/content/ContentValues;)I");
                          });
    builder.VirtualMethod(
        "applyBatch", "(Ljava/lang/String;Ljava/util/ArrayList;)[Landroid/content/ContentProviderResult;",
        [batch](dx::IntrinsicContext& call) {
            return batch(call, "applyBatch", "(Ljava/util/ArrayList;)[Landroid/content/ContentProviderResult;");
        });
    // DownloadProvider inherits the API 19 ContentProvider defaults for these optional operations.
    builder.VirtualMethod(
        "call", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Landroid/os/Bundle;)Landroid/os/Bundle;",
        [context](dx::IntrinsicContext& call) {
            Caller(call, context);
            return V::Ref(Ref{});
        });
    builder.VirtualMethod("getStreamTypes", "(Landroid/net/Uri;Ljava/lang/String;)[Ljava/lang/String;",
                          [](dx::IntrinsicContext&) { return V::Ref(Ref{}); });
    builder.VirtualMethod("canonicalize", "(Ljava/lang/String;Landroid/net/Uri;)Landroid/net/Uri;",
                          [context](dx::IntrinsicContext& call) {
                              Caller(call, context);
                              return V::Ref(Ref{});
                          });
    builder.VirtualMethod("uncanonicalize", "(Ljava/lang/String;Landroid/net/Uri;)Landroid/net/Uri;",
                          [context](dx::IntrinsicContext& call) {
                              Caller(call, context);
                              return call.arguments[1];
                          });
    builder.VirtualMethod(
        "insert", "(Ljava/lang/String;Landroid/net/Uri;Landroid/content/ContentValues;)Landroid/net/Uri;",
        [context](dx::IntrinsicContext& call) {
            Caller(call, context);
            RequireServicePermission(context, "INTERNET");
            const auto path = ParsePath(call.vm, call.arguments[1].ref);
            if (!path.mine || path.id) Invalid("insert requires my_downloads URI");
            auto values = ReadValues(call.vm, call.arguments[2].ref);
            if (Integer(values["is_public_api"]) != 1)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                      "only public DownloadManager requests are supported"};
            const auto destination = Integer(values["destination"]);
            if (destination != 2 && destination != 4 && destination != 6)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "private download destination"};
            const auto visibility = values.contains("visibility") ? Integer(values["visibility"]) : 0;
            if (visibility < 0 || visibility > 3 ||
                (visibility == 2 && !HoldsPermission(context, "android.permission.DOWNLOAD_WITHOUT_NOTIFICATION")))
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "invalid download notification visibility"};
            if (values.contains("notificationpackage") && Text(values["notificationpackage"]) != context->package_name)
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "cross-package download notification"};
            std::vector<std::pair<std::string, std::string>> headers;
            const std::set<std::string> allowed{"uri",
                                                "title",
                                                "description",
                                                "mimetype",
                                                "hint",
                                                "notificationpackage",
                                                "allowed_network_types",
                                                "allow_roaming",
                                                "allow_metered",
                                                "is_visible_in_downloads_ui",
                                                "scanned",
                                                "allow_write",
                                                "is_public_api",
                                                "destination",
                                                "visibility",
                                                "total_bytes",
                                                "_data",
                                                "status"};
            for (auto it = values.begin(); it != values.end();) {
                if (it->first.starts_with("http_header_")) {
                    const auto header = Text(it->second);
                    const auto colon = header.find(':');
                    if (colon == header.npos) Invalid("invalid request header");
                    headers.emplace_back(header.substr(0, colon), header.substr(colon + 1));
                    it = values.erase(it);
                } else {
                    if (!allowed.contains(it->first))
                        throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "invalid download column: " + it->first};
                    ++it;
                }
            }
            if (destination != 6 &&
                (values.contains("_data") || values.contains("total_bytes") || values.contains("status")))
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                      "completed-file columns require addCompletedDownload"};
            std::string target;
            if (destination == 4) {
                const auto uri = Uri(call.vm, Text(values["hint"]));
                const auto root = call.vm.ProtectReferences(std::array{uri});
                const auto scheme = CallAndroidMethod(call.vm, uri, "getScheme", "()Ljava/lang/String;").ref;
                if (!scheme.IsValid() || call.vm.StringUtf8(scheme) != "file")
                    Invalid("destination must be a file URI");
                const auto host = CallAndroidMethod(call.vm, uri, "getAuthority", "()Ljava/lang/String;").ref;
                if (host.IsValid() && !call.vm.StringUtf8(host).empty())
                    Invalid("file destination must have no authority");
                target = Normalize(
                    call.vm.StringUtf8(CallAndroidMethod(call.vm, uri, "getPath", "()Ljava/lang/String;").ref));
                const auto external = Normalize(context->external_storage_root);
                if (!target.starts_with(external + "/"))
                    throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "destination must be on external storage"};
                RequireServicePermission(context, "WRITE_EXTERNAL_STORAGE");
            } else if (destination == 6) {
                target = Normalize(Text(values["_data"]));
                if (target.starts_with(Normalize(context->external_storage_root) + "/"))
                    RequireServicePermission(context, "WRITE_EXTERNAL_STORAGE");
                else if (!target.starts_with("/data/data/" + context->package_name + "/"))
                    throw dx::VmJavaThrow{"Ljava/lang/SecurityException;",
                                          "completed download outside current app storage"};
            }
            if (!target.empty()) values["_data"] = target;
            values["notificationpackage"] = context->package_name;
            if (!values.contains("allowed_network_types")) values["allowed_network_types"] = std::int64_t(-1);
            if (!values.contains("allow_roaming")) values["allow_roaming"] = std::int64_t(1);
            if (!values.contains("allow_metered")) values["allow_metered"] = std::int64_t(1);
            if (!std::ranges::any_of(headers, [](const auto& header) {
                    auto name = header.first;
                    for (auto& c : name)
                        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
                    return name == "user-agent";
                }))
                headers.emplace_back("User-Agent", "AndroidDownloadManager");
            RecordUiDegraded(call.vm, "DownloadManager.notification_visibility");
            const auto id = Service(context)->Insert(std::move(values), std::move(headers));
            return V::Ref(Uri(call.vm, "content://downloads/my_downloads/" + std::to_string(id)));
        });
    builder.VirtualMethod(
        "query",
        "(Ljava/lang/String;Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;Landroid/os/ICancellationSignal;)Landroid/database/Cursor;",
        [context](dx::IntrinsicContext& call) {
            Caller(call, context);
            const auto path = ParsePath(call.vm, call.arguments[1].ref);
            const auto [where, args] = Where(call, path, 3);
            const auto columns = Strings(call.vm, call.arguments[2].ref);
            const auto sort = call.arguments[5].ref.IsValid() ? call.vm.StringUtf8(call.arguments[5].ref) : "";
            try {
                return V::Ref(Cursor(call.vm, Service(context)->Query("SELECT " + Projection(columns) +
                                                                          " FROM downloads WHERE " + where + Sort(sort),
                                                                      args)));
            } catch (const database::Error& e) {
                throw dx::VmJavaThrow{"Landroid/database/sqlite/SQLiteException;", e.what()};
            }
        });
    builder.VirtualMethod(
        "update",
        "(Ljava/lang/String;Landroid/net/Uri;Landroid/content/ContentValues;Ljava/lang/String;[Ljava/lang/String;)I",
        [context](dx::IntrinsicContext& call) {
            Caller(call, context);
            const auto path = ParsePath(call.vm, call.arguments[1].ref);
            const auto [where, args] = Where(call, path, 3);
            const auto service = Service(context);
            const auto ids = Ids(service, where, args);
            auto values = ReadValues(call.vm, call.arguments[2].ref);
            const std::set<std::string> allowed{"entity",
                                                "visibility",
                                                "control",
                                                "title",
                                                "description",
                                                "mediaprovider_uri",
                                                "deleted",
                                                "status",
                                                "current_bytes",
                                                "total_bytes",
                                                "_data",
                                                "numfailed",
                                                "bypass_recommended_size_limit"};
            for (const auto& [key, value] : values) {
                if (!allowed.contains(key)) Invalid("invalid download update column: " + key);
            }
            const bool restart = values.contains("status") && Integer(values["status"]) == 190;
            if (values.contains("status") && !restart) Invalid("only pending status can be requested");
            if (values.contains("_data") && (!restart || !std::holds_alternative<std::monostate>(values["_data"])))
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "download file paths cannot be changed"};
            if ((values.contains("current_bytes") && (!restart || Integer(values["current_bytes"]) != 0)) ||
                (values.contains("total_bytes") && (!restart || Integer(values["total_bytes"]) != -1)))
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "download progress is provider-owned"};
            if (values.contains("numfailed") && (!restart || Integer(values["numfailed"]) != 0))
                throw dx::VmJavaThrow{"Ljava/lang/SecurityException;", "retry counters are provider-owned"};
            if (values.contains("visibility")) RecordUiDegraded(call.vm, "DownloadManager.notification_visibility");
            service->Update(ids, std::move(values));
            return V::Int(static_cast<std::int32_t>(ids.size()));
        });
    builder.VirtualMethod("delete", "(Ljava/lang/String;Landroid/net/Uri;Ljava/lang/String;[Ljava/lang/String;)I",
                          [context](dx::IntrinsicContext& call) {
                              Caller(call, context);
                              const auto path = ParsePath(call.vm, call.arguments[1].ref);
                              const auto [where, args] = Where(call, path, 2);
                              const auto service = Service(context);
                              const auto ids = Ids(service, where, args);
                              service->Remove(ids);
                              return V::Int(static_cast<std::int32_t>(ids.size()));
                          });
    builder.VirtualMethod("getType", "(Landroid/net/Uri;)Ljava/lang/String;", [context](dx::IntrinsicContext& call) {
        const auto path = ParsePath(call.vm, call.arguments[0].ref);
        if (!path.id) return V::Ref(call.vm.NewStringUtf8("vnd.android.cursor.dir/download"));
        const auto rows =
            Service(context)->Query("SELECT mimetype FROM downloads WHERE _id=?", std::vector<DbValue>{*path.id});
        if (rows.rows.empty()) return V::Ref(Ref{});
        const auto mime = Text(rows.rows[0][0]);
        return V::Ref(call.vm.NewStringUtf8(mime.empty() ? "vnd.android.cursor.item/download" : mime));
    });
    builder.VirtualMethod(
        "openFile",
        "(Ljava/lang/String;Landroid/net/Uri;Ljava/lang/String;Landroid/os/ICancellationSignal;)Landroid/os/ParcelFileDescriptor;",
        [context](dx::IntrinsicContext& call) {
            Caller(call, context);
            const auto path = ParsePath(call.vm, call.arguments[1].ref);
            if (!path.id || call.vm.StringUtf8(call.arguments[2].ref) != "r")
                throw dx::VmJavaThrow{"Ljava/io/FileNotFoundException;",
                                      "downloads only support a single read-only file"};
            const auto rows = Service(context)->Query("SELECT _data FROM downloads WHERE deleted=0 AND _id=?",
                                                      std::vector<DbValue>{*path.id});
            if (rows.rows.empty() || Text(rows.rows[0][0]).empty())
                throw dx::VmJavaThrow{"Ljava/io/FileNotFoundException;", "no download filename"};
            const auto file = NewPlatformObject(call.vm, "Ljava/io/File;", "(Ljava/lang/String;)V",
                                                {V::Ref(call.vm.NewStringUtf8(Text(rows.rows[0][0])))});
            const auto root = call.vm.ProtectReferences(std::array{file});
            const auto type = call.vm.Linker().ResolveDescriptor("Landroid/os/ParcelFileDescriptor;");
            const auto method =
                *call.vm.Linker().FindDirectMethod(type, "open", "(Ljava/io/File;I)Landroid/os/ParcelFileDescriptor;");
            const auto result = call.vm.Call(method, std::array{V::Ref(file), V::Int(0x10000000)});
            if (result.exception.IsValid()) throw dx::VmJavaThrow{"", "", result.exception};
            return result.value;
        });
    const auto asset = [context](dx::IntrinsicContext& call, bool typed) {
        Caller(call, context);
        if (typed) {
            const auto requested = call.vm.StringUtf8(call.arguments[2].ref);
            if (requested != "*/*") {
                const auto mime = CallAndroidMethod(call.vm, call.receiver, "getType",
                                                    "(Landroid/net/Uri;)Ljava/lang/String;", {call.arguments[1]})
                                      .ref;
                const auto type = call.vm.Linker().ResolveDescriptor("Landroid/content/ClipDescription;");
                const auto compare = *call.vm.Linker().FindDirectMethod(type, "compareMimeTypes",
                                                                        "(Ljava/lang/String;Ljava/lang/String;)Z");
                const auto match = call.vm.Call(compare, std::array{V::Ref(mime), call.arguments[2]});
                if (match.exception.IsValid()) throw dx::VmJavaThrow{"", "", match.exception};
                if (!match.value.AsInt())
                    throw dx::VmJavaThrow{"Ljava/io/FileNotFoundException;", "download MIME type mismatch"};
            }
        }
        const auto mode = typed ? V::Ref(call.vm.NewStringUtf8("r")) : call.arguments[2];
        const auto pfd =
            CallAndroidMethod(
                call.vm, call.receiver, "openFile",
                "(Ljava/lang/String;Landroid/net/Uri;Ljava/lang/String;Landroid/os/ICancellationSignal;)Landroid/os/ParcelFileDescriptor;",
                {call.arguments[0], call.arguments[1], mode, call.arguments[typed ? 4 : 3]})
                .ref;
        const auto root = call.vm.ProtectReferences(std::array{pfd});
        return V::Ref(NewPlatformObject(call.vm, "Landroid/content/res/AssetFileDescriptor;",
                                        "(Landroid/os/ParcelFileDescriptor;JJ)V",
                                        {V::Ref(pfd), V::Long(0), V::Long(-1)}));
    };
    builder.VirtualMethod(
        "openAssetFile",
        "(Ljava/lang/String;Landroid/net/Uri;Ljava/lang/String;Landroid/os/ICancellationSignal;)Landroid/content/res/AssetFileDescriptor;",
        [asset](dx::IntrinsicContext& call) { return asset(call, false); });
    builder.VirtualMethod(
        "openTypedAssetFile",
        "(Ljava/lang/String;Landroid/net/Uri;Ljava/lang/String;Landroid/os/Bundle;Landroid/os/ICancellationSignal;)Landroid/content/res/AssetFileDescriptor;",
        [asset](dx::IntrinsicContext& call) { return asset(call, true); });
    builder.VirtualMethod(
        "createCancellationSignal", "()Landroid/os/ICancellationSignal;", [](dx::IntrinsicContext& call) {
            const auto type = call.vm.Linker().ResolveDescriptor("Landroid/os/CancellationSignal;");
            const auto method =
                *call.vm.Linker().FindDirectMethod(type, "createTransport", "()Landroid/os/ICancellationSignal;");
            const auto result = call.vm.Call(method, {});
            if (result.exception.IsValid()) throw dx::VmJavaThrow{"", "", result.exception};
            return result.value;
        });
    return std::move(builder).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
