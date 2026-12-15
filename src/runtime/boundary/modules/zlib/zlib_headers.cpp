#include "zlib_internal.h"
#include <cstring>

namespace ogplay::runtime {
using namespace zlib_boundary;

void ZlibModule::Impl::ReadHeader(Stream& peer, bool inflate) {
    auto& h = *peer.header;
    if (h.address.IsNull()) return;
    services.address_space.Read(h.address.Address(), h.record.bytes);
    using H = HeaderField;
    const auto& r = h.record;
    h.value.text = std::bit_cast<std::int32_t>(r.Get(H::text));
    h.value.time = r.Get(H::time);
    h.value.xflags = std::bit_cast<std::int32_t>(r.Get(H::xflags));
    h.value.os = std::bit_cast<std::int32_t>(r.Get(H::os));
    h.value.extra_len = r.Get(H::extra_len);
    h.value.extra_max = r.Get(H::extra_max);
    h.value.name_max = r.Get(H::name_max);
    h.value.comm_max = r.Get(H::comm_max);
    h.value.hcrc = std::bit_cast<std::int32_t>(r.Get(H::hcrc));
    h.value.done = std::bit_cast<std::int32_t>(r.Get(H::done));
    const auto buffer = [&](Pointer p, std::uint32_t capacity, std::vector<Bytef>& bytes) -> Bytef* {
        if (p.IsNull()) return nullptr;
        if (capacity != 0)
            services.address_space.Validate({p.Address(), capacity},
                                            inflate ? memory::AccessType::write : memory::AccessType::read);
        bytes.resize(std::max<std::size_t>(capacity, 1));
        if (inflate)
            services.address_space.ReadMapped(p.Address(), std::as_writable_bytes(std::span(bytes).first(capacity)));
        else
            services.address_space.Read(p.Address(), std::as_writable_bytes(std::span(bytes).first(capacity)));
        return bytes.data();
    };
    h.value.extra = buffer(r.Ptr(H::extra), inflate ? h.value.extra_max : h.value.extra_len, h.extra);
    const auto string = [&](Pointer p, std::uint32_t capacity, std::vector<Bytef>& bytes) -> Bytef* {
        if (!inflate && !p.IsNull())
            capacity = static_cast<std::uint32_t>(services.address_space.CStringLength(p.Address(), UINT32_MAX) + 1);
        return buffer(p, capacity, bytes);
    };
    h.value.name = string(r.Ptr(H::name), h.value.name_max, h.name);
    h.value.comment = string(r.Ptr(H::comment), h.value.comm_max, h.comment);
}

void ZlibModule::Impl::WriteHeader(Stream& peer) {
    auto& h = *peer.header;
    if (h.address.IsNull() || !peer.inflating) return;
    using H = HeaderField;
    auto& r = h.record;
    r.Set(H::text, static_cast<std::uint32_t>(h.value.text));
    r.Set(H::time, static_cast<std::uint32_t>(h.value.time));
    r.Set(H::xflags, static_cast<std::uint32_t>(h.value.xflags));
    r.Set(H::os, static_cast<std::uint32_t>(h.value.os));
    r.Set(H::extra_len, h.value.extra_len);
    r.Set(H::hcrc, static_cast<std::uint32_t>(h.value.hcrc));
    r.Set(H::done, static_cast<std::uint32_t>(h.value.done));
    if (!h.value.extra) r.Set(H::extra, 0);
    if (!h.value.name) r.Set(H::name, 0);
    if (!h.value.comment) r.Set(H::comment, 0);
    if (h.value.extra) Write(r.Ptr(H::extra), std::as_bytes(std::span(h.extra).first(h.value.extra_max)));
    if (h.value.name) Write(r.Ptr(H::name), std::as_bytes(std::span(h.name).first(h.value.name_max)));
    if (h.value.comment) Write(r.Ptr(H::comment), std::as_bytes(std::span(h.comment).first(h.value.comm_max)));
    Write(h.address, r.bytes);
}
}  // namespace ogplay::runtime
