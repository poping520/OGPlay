// The DNS server of the simulated Wi-Fi router (GuestNetworkConfig::gateway_ipv4,
// UDP port 53). Resolvers that games bundle read its address from net.dns1 and
// send RFC 1035 queries; the host resolver supplies the answers.

#include <algorithm>
#include <cctype>
#include <system_error>

#include "net_internal.h"

namespace ogplay::runtime::net {
namespace {

constexpr std::size_t kHeaderBytes = 12;
// RFC 1035 limit without EDNS, which this server does not implement.
constexpr std::size_t kMaxResponseBytes = 512;
constexpr std::uint32_t kAnswerTtlSeconds = 60;
constexpr std::size_t kMaxWorkers = 4;
constexpr std::size_t kMaxLookups = 64;

constexpr std::uint16_t kTypeA = 1;
constexpr std::uint16_t kTypePtr = 12;
constexpr std::uint16_t kTypeAaaa = 28;
constexpr std::uint16_t kClassIn = 1;

constexpr unsigned kNoError = 0;
constexpr unsigned kFormatError = 1;
constexpr unsigned kServerFailure = 2;
constexpr unsigned kNameError = 3;
constexpr unsigned kNotImplemented = 4;

std::uint16_t Load16(const std::span<const std::byte> bytes, const std::size_t offset) {
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(bytes[offset]) << 8U |
                                      std::to_integer<unsigned>(bytes[offset + 1]));
}

void Store16(std::vector<std::byte>& out, const std::uint16_t value) {
    out.push_back(static_cast<std::byte>(value >> 8U));
    out.push_back(static_cast<std::byte>(value & 0xffU));
}

struct Question final {
    std::string name;  // Lower case, without the root dot.
    std::uint16_t type{};
    std::size_t end{};         // Offset after QCLASS.
    unsigned error{kNoError};  // Answer with this code instead of a lookup.
};

// `query` holds at least a header. On a format error `end` stays 0.
Question ParseQuestion(const std::span<const std::byte> query) {
    Question question;
    const auto flags = Load16(query, 2);
    if ((flags >> 11U & 0xfU) != 0) {
        question.error = kNotImplemented;
        return question;
    }
    question.error = kFormatError;
    if (Load16(query, 4) != 1) return question;
    std::size_t offset = kHeaderBytes;
    bool hostname = true;
    for (;;) {
        if (offset >= query.size()) return question;
        const auto length = std::to_integer<std::size_t>(query[offset++]);
        if (length == 0) break;
        // A compressed name cannot occur in the first name of a message.
        if (length > 63 || offset + length > query.size()) return question;
        if (!question.name.empty()) question.name.push_back('.');
        for (const auto value : query.subspan(offset, length)) {
            const auto character = std::to_integer<unsigned char>(value);
            hostname = hostname && character > ' ' && character < 0x7f && character != '.';
            question.name.push_back(static_cast<char>(std::tolower(character)));
        }
        offset += length;
        if (question.name.size() > 253) return question;
    }
    if (offset + 4 > query.size()) return question;
    question.type = Load16(query, offset);
    const auto query_class = Load16(query, offset + 2);
    question.end = offset + 4;
    const bool supported = question.type == kTypeA || question.type == kTypeAaaa || question.type == kTypePtr;
    question.error = query_class != kClassIn || !supported ? kNotImplemented
                     : !hostname || question.name.empty()  ? kNameError
                                                           : kNoError;
    return question;
}

// "10.113.0.203.in-addr.arpa" to 203.0.113.10; the device has no IPv6 network.
std::optional<GuestSocketAddress> ReverseAddress(const std::string_view name) {
    constexpr std::string_view kSuffix = ".in-addr.arpa";
    if (!name.ends_with(kSuffix)) return std::nullopt;
    auto address = ParseNumericAddress(name.substr(0, name.size() - kSuffix.size()));
    if (!address || address->family != kAfInet) return std::nullopt;
    std::reverse(address->address.begin(), address->address.begin() + 4);
    return address;
}

struct Answer final {
    unsigned code{kServerFailure};
    std::vector<GuestSocketAddress> addresses;
    std::string host_name;  // PTR only.
};

std::vector<std::byte> EncodeName(std::string_view name) {
    std::vector<std::byte> out;
    while (!name.empty()) {
        const auto dot = name.find('.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63) return {};
        out.push_back(static_cast<std::byte>(label.size()));
        for (const auto value : label)
            out.push_back(static_cast<std::byte>(value));
        if (dot == std::string_view::npos) break;
        name.remove_prefix(dot + 1);
    }
    if (out.empty() || out.size() > 254) return {};
    out.push_back(std::byte{0});
    return out;
}

std::vector<std::byte> EncodeResponse(const std::span<const std::byte> query, const Question& question,
                                      const Answer& answer) {
    std::vector<std::vector<std::byte>> records;
    if (answer.code == kNoError && question.type == kTypePtr) {
        if (auto name = EncodeName(answer.host_name); !name.empty()) records.push_back(std::move(name));
    } else if (answer.code == kNoError) {
        const auto family = question.type == kTypeA ? kAfInet : kAfInet6;
        for (const auto& address : answer.addresses) {
            if (address.family != family) continue;
            const auto bytes = std::as_bytes(std::span{address.address}).first(family == kAfInet ? 4U : 16U);
            records.emplace_back(bytes.begin(), bytes.end());
        }
    }
    // Whole records only, so a client never has to retry over TCP.
    constexpr std::size_t kRecordHeaderBytes = 12;
    std::size_t size = std::max(question.end, kHeaderBytes);
    std::size_t count{};
    while (count < records.size() && size + kRecordHeaderBytes + records[count].size() <= kMaxResponseBytes)
        size += kRecordHeaderBytes + records[count++].size();

    std::vector<std::byte> out;
    Store16(out, Load16(query, 0));
    // QR and RA, with the query's opcode and RD.
    Store16(out, static_cast<std::uint16_t>(0x8080U | (Load16(query, 2) & 0x7900U) | answer.code));
    Store16(out, question.end != 0 ? 1 : 0);
    Store16(out, static_cast<std::uint16_t>(count));
    Store16(out, 0);
    Store16(out, 0);
    if (question.end != 0) {
        const auto echoed = query.subspan(kHeaderBytes, question.end - kHeaderBytes);
        out.insert(out.end(), echoed.begin(), echoed.end());
    }
    for (const auto& record : std::span{records}.first(count)) {
        Store16(out, 0xc000U | kHeaderBytes);  // The question's name.
        Store16(out, question.type);
        Store16(out, kClassIn);
        Store16(out, 0);
        Store16(out, kAnswerTtlSeconds);
        Store16(out, static_cast<std::uint16_t>(record.size()));
        out.insert(out.end(), record.begin(), record.end());
    }
    return out;
}

void DeliverLocked(SocketState& socket, const GuestSocketAddress& server, std::vector<std::byte> response) {
    if (socket.closed || socket.datagram_bytes + response.size() > kLocalQueueCapacity) return;
    socket.datagram_bytes += response.size();
    socket.datagrams.push_back({std::move(response), server});
}

// Runs without core locks; Stop cancels it.
Answer LookUp(GuestNetworkStack::Core& core, const DnsLookup& lookup) {
    const auto cancelled = [&core] { return core.stopped.load(); };
    Answer answer;
    if (lookup.reverse) {
        const auto address = ReverseAddress(lookup.name);
        std::optional<std::string> name;
        if (address && IsLoopback(*address)) {
            name = "localhost";
        } else if (address) {
            hal::HostSocketAddress host;
            std::copy_n(address->address.begin(), 4, host.address.begin());
            name = core.config.host->ReverseLookupCancellable(host, cancelled);
        }
        answer.code = name ? kNoError : kNameError;
        if (name) answer.host_name = std::move(*name);
        return answer;
    }
    auto result = ResolveName(core, lookup.name, cancelled);
    if (result.found) {
        answer.code = kNoError;
        answer.addresses = std::move(result.addresses);
        return answer;
    }
    switch (result.failure) {
    case hal::HostResolveFailure::temporary: answer.code = kServerFailure; break;
    case hal::HostResolveFailure::unknown_name: answer.code = kNameError; break;
    case hal::HostResolveFailure::no_address: answer.code = kNoError; break;
    }
    return answer;
}

// Joined by StopDnsServer, so `core` outlives the thread.
void Work(GuestNetworkStack::Core& core) {
    auto& server = core.dns;
    std::unique_lock lock(core.mutex);
    for (;;) {
        const auto next = std::find_if(server.lookups.begin(), server.lookups.end(),
                                       [](const auto& lookup) { return !lookup->started; });
        if (core.stopped.load()) return;
        if (next == server.lookups.end()) {
            ++server.idle;
            server.work.wait(lock);
            --server.idle;
            continue;
        }
        const auto lookup = *next;
        lookup->started = true;
        lock.unlock();
        const auto answer = LookUp(core, *lookup);
        lock.lock();
        std::erase(server.lookups, lookup);
        if (core.stopped.load()) return;
        for (const auto& client : lookup->clients)
            if (const auto socket = client.socket.lock())
                DeliverLocked(*socket, client.server,
                              EncodeResponse(client.query, ParseQuestion(client.query), answer));
        core.NotifyLocked();
    }
}

}  // namespace

std::int64_t SubmitDnsQueryLocked(GuestNetworkStack::Core& core, const std::shared_ptr<SocketState>& socket,
                                  const GuestSocketAddress& server, const std::span<const std::byte> query) {
    if (core.stopped.load()) return -kEbadf;
    const auto accepted = static_cast<std::int64_t>(query.size());
    // Servers ignore fragments and responses.
    if (query.size() < kHeaderBytes || (Load16(query, 2) & 0x8000U) != 0) return accepted;
    const auto question = ParseQuestion(query);
    if (question.error != kNoError) {
        DeliverLocked(*socket, server, EncodeResponse(query, question, {.code = question.error}));
        core.NotifyLocked();
        return accepted;
    }

    // A and AAAA share one host lookup, and so do retransmissions.
    auto& lookups = core.dns.lookups;
    const bool reverse = question.type == kTypePtr;
    const auto found = std::find_if(lookups.begin(), lookups.end(), [&](const auto& lookup) {
        return lookup->reverse == reverse && lookup->name == question.name;
    });
    std::shared_ptr<DnsLookup> lookup;
    if (found != lookups.end()) {
        lookup = *found;
        for (const auto& client : lookup->clients)
            if (client.socket.lock() == socket && std::ranges::equal(client.query, query)) return accepted;
    } else {
        // Overloaded: the datagram is lost, as on a congested network.
        if (lookups.size() >= kMaxLookups) return accepted;
        lookup = std::make_shared<DnsLookup>();
        lookup->name = question.name;
        lookup->reverse = reverse;
        lookups.push_back(lookup);
    }
    const bool joined = !lookup->clients.empty();
    lookup->clients.push_back({socket, server, {query.begin(), query.end()}});
    if (joined) return accepted;

    const auto waiting = static_cast<std::size_t>(
        std::count_if(lookups.begin(), lookups.end(), [](const auto& entry) { return !entry->started; }));
    if (waiting > core.dns.idle && core.dns.workers.size() < kMaxWorkers) {
        try {
            core.dns.workers.emplace_back([&core] { Work(core); });
        } catch (const std::system_error&) {
            if (core.dns.workers.empty()) {
                std::erase(lookups, lookup);
                return -kEnobufs;
            }
        }
    }
    core.dns.work.notify_one();
    return accepted;
}

void StopDnsServer(GuestNetworkStack::Core& core) {
    std::vector<std::thread> workers;
    {
        std::scoped_lock lock(core.mutex);
        workers.swap(core.dns.workers);
        core.dns.work.notify_all();
    }
    for (auto& worker : workers)
        worker.join();
}

}  // namespace ogplay::runtime::net
