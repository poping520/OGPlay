#include "zlib_internal.h"
#include "zlib_messages.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "ogplay/base/capability_ledger.h"
#include "runtime/boundary/modules/module_catalog.h"

extern "C" {
extern const unsigned char ogplay_z__dist_code[512];
extern const unsigned char ogplay_z__length_code[256];
extern const char ogplay_z_deflate_copyright[68];
extern const char ogplay_z_inflate_copyright[47];
extern const char* const ogplay_z_z_errmsg[10];
}

namespace ogplay::runtime {
using namespace zlib_boundary;

namespace {
constexpr AndroidApiRange api19{AndroidApi::api19, AndroidApi::api19};
constexpr auto base = kBoundaryZlibData.Start();
constexpr std::array data_exports{
    BoundaryExportDefinition{"_dist_code", 200, 0, api19, BoundaryExportKind::public_data, base, 512},
    BoundaryExportDefinition{"_length_code", 201, 0, api19, BoundaryExportKind::public_data, base.Add(512), 256},
    BoundaryExportDefinition{"deflate_copyright", 202, 0, api19, BoundaryExportKind::public_data, base.Add(768), 68},
    BoundaryExportDefinition{"inflate_copyright", 203, 0, api19, BoundaryExportKind::public_data, base.Add(836), 47},
    BoundaryExportDefinition{"z_errmsg", 204, 0, api19, BoundaryExportKind::public_data, base.Add(1024), 40}};

void Put32(memory::AddressSpace& space, Address p, std::uint32_t v) {
    space.Write32(p, v);
}
}  // namespace

std::span<const BoundaryExportDefinition> ZlibDataExports() {
    return data_exports;
}

ZlibModule::ZlibModule(BoundaryCallServices& services, const ZlibBoundaryHooks& hooks)
    : impl_(std::make_unique<Impl>(services, hooks)) {}

ZlibModule::~ZlibModule() = default;

BoundaryCallServices& ZlibModule::CallServices() noexcept {
    return impl_->services;
}

ZlibModule::Impl::Impl(BoundaryCallServices& services, const ZlibBoundaryHooks& hooks)
    : services(services), hooks(hooks), next_token(kBoundaryZlibTokens.Start().Value()) {
    const auto* module = AndroidBoundaryCatalog(AndroidApi::api19).FindModule("libz.so");
    if (!module) throw std::logic_error("zlib catalog missing");
    for (const auto& e : module->exports) {
        if (e.name == "zcalloc") default_alloc = e.address;
        if (e.name == "zcfree") default_free = e.address;
    }
    auto& space = services.address_space;
    space.Map(kBoundaryZlibData, rw);
    // Explicit PROT_NONE makes forged dereferences fault; reserved layout also
    // excludes tokens from mmap placement. Tokens never become pointer backing.
    space.Map(kBoundaryZlibTokens, memory::PageProtection::none);
    space.Map(kBoundaryZlibFiles, rw);
    const auto copy = [&](std::uint32_t offset, const auto& bytes) {
        space.Write(base.Add(offset), std::as_bytes(std::span(bytes)));
    };
    copy(0, ogplay_z__dist_code);
    copy(512, ogplay_z__length_code);
    copy(768, ogplay_z_deflate_copyright);
    copy(836, ogplay_z_inflate_copyright);
    std::uint32_t cursor = 0x4000;
    for (const auto text : messages) {
        const auto p = base.Add(cursor);
        space.Write(p, std::as_bytes(std::span(text.data(), text.size())));
        space.Write8(p.Add(static_cast<std::uint32_t>(text.size())), 0);
        strings.emplace(text, p);
        cursor += static_cast<std::uint32_t>(text.size() + 1);
    }
    if (cursor > kBoundaryZlibData.Size()) throw std::length_error("zlib string reservation exhausted");
    for (std::uint32_t i = 0; i < 10; ++i)
        Put32(space, base.Add(1024 + i * 4), String(ogplay_z_z_errmsg[i]).Value());
    crc_table = base.Add(0x1000);
    // get_crc_table in the original ELF returns 0x11c04 (0x2384 + 0xf880).
    // Its complete BYFOUR table is 8 * 256 uint32_t entries, 8192 bytes.
    const auto* table = get_crc_table();
    for (std::uint32_t i = 0; i < 8 * 256; ++i)
        Put32(space, crc_table.Add(i * 4), static_cast<std::uint32_t>(table[i]));
    space.Protect(kBoundaryZlibData, memory::PageProtection::read);
}

ZlibModule::Impl::~Impl() {
    // Hooks and AddressSpace still outlive peers at this point, but guest
    // execution has stopped: custom allocator peers release host memory only.
    files.fill(nullptr);
    for (auto& [token, peer] : streams)
        peer->retiring = true;
    streams.clear();
}

std::uint32_t ZlibModule::Impl::Add(std::shared_ptr<Stream> peer) {
    const std::lock_guard lock(registry);
    if (next_token >= kBoundaryZlibTokens.EndExclusive()) throw std::bad_alloc();
    const auto result = next_token;
    next_token += 4;
    streams.emplace(result, std::move(peer));
    return result;
}

std::shared_ptr<Stream> ZlibModule::Impl::Get(std::uint32_t token, bool inflate) {
    const std::lock_guard lock(registry);
    const auto it = streams.find(token);
    return it != streams.end() && it->second->inflating == inflate ? it->second : nullptr;
}

void ZlibModule::Impl::Erase(std::uint32_t token) {
    const std::lock_guard lock(registry);
    streams.erase(token);
}

std::shared_ptr<Gzip> ZlibModule::Impl::File(Pointer p) {
    const auto address = p.Address().Value();
    if (address < kBoundaryZlibFiles.Start().Value()) return {};
    const auto offset = address - kBoundaryZlibFiles.Start().Value();
    if (offset % kFileStride != 0 || offset / kFileStride >= files.size()) return {};
    const std::lock_guard lock(registry);
    return files[offset / kFileStride];
}

std::uint32_t ZlibModule::Impl::AddFile(std::shared_ptr<Gzip> peer) {
    const std::lock_guard lock(registry);
    for (std::uint32_t i = 0; i < files.size(); ++i) {
        if (files[i]) continue;
        peer->address = kBoundaryZlibFiles.Start().Add(i * kFileStride);
        files[i] = std::move(peer);
        return files[i]->address.Value();
    }
    return 0;
}

void ZlibModule::Impl::EraseFile(Address address) {
    const std::lock_guard lock(registry);
    files[(address.Value() - kBoundaryZlibFiles.Start().Value()) / kFileStride].reset();
}

Address ZlibModule::Impl::String(std::string_view text) const {
    const auto found = strings.find(text);
    if (found == strings.end()) throw std::logic_error("unregistered zlib msg: " + std::string(text));
    return found->second;
}

std::string ZlibModule::Impl::ReadString(Pointer p, std::size_t maximum) const {
    const auto n = services.address_space.CStringLength(p.Address(), maximum);
    std::string s(n, '\0');
    services.address_space.Read(p.Address(), std::as_writable_bytes(std::span(s)));
    return s;
}

std::vector<std::byte> ZlibModule::Impl::Read(Pointer p, std::uint32_t size) const {
    if (p.IsNull()) return {};
    if (size != 0) services.address_space.Validate({p.Address(), size}, memory::AccessType::read);
    std::vector<std::byte> data(std::max<std::size_t>(size, 1));
    services.address_space.Read(p.Address(), std::span(data).first(size));
    return data;
}

std::vector<std::byte> ZlibModule::Impl::Output(Pointer p, std::uint32_t size) const {
    if (p.IsNull()) return {};
    if (size != 0) services.address_space.Validate({p.Address(), size}, memory::AccessType::write);
    // gzgets may contain embedded zeros. Mark the untouched tail with nonzero bytes.
    return std::vector<std::byte>(std::max<std::size_t>(size, 1), std::byte{0xff});
}

std::uint32_t ZlibModule::Impl::Prefix(Pointer p, std::uint32_t size, memory::AccessType access) const {
    if (p.IsNull() || size == 0) return size;
    const auto length = services.address_space.AccessiblePrefix(p.Address(), size, access);
    if (!length) services.address_space.Validate({p.Address(), 1}, access);
    return static_cast<std::uint32_t>(length);
}

void ZlibModule::Impl::OutputFault(Pointer p, std::uint32_t length, std::uint64_t tid) const {
    // The first byte beyond 4 GiB wraps to zero in the A32 ABI.
    const Address end(p.Address().Value() + length);
    if (end.Value() != 0) services.address_space.Validate({end, 1}, memory::AccessType::write, tid);
    throw memory::MemoryFault(end, memory::AccessType::write, memory::FaultReason::unmapped, tid);
}

Bytef* ZlibModule::Impl::Direct(Pointer p, std::uint32_t size, memory::AccessType access) const {
    if (p.IsNull()) return nullptr;
    static Bytef empty;
    if (size == 0) return &empty;
    return reinterpret_cast<Bytef*>(services.address_space.ResolveNativeRange({p.Address(), size}, access));
}

void ZlibModule::Impl::Write(Pointer p, std::span<const std::byte> bytes) const {
    if (!bytes.empty()) services.address_space.Write(p.Address(), bytes);
}

void ZlibModule::Impl::SyncIn(Stream& peer, const StreamRecord& record) {
    auto& z = peer.z;
    z.avail_in = record.Get(avail_in);
    z.avail_out = record.Get(avail_out);
    z.total_in = record.Get(total_in);
    z.total_out = record.Get(total_out);
    z.data_type = std::bit_cast<std::int32_t>(record.Get(data_type));
    z.adler = record.Get(adler);
    z.reserved = record.Get(reserved);
    peer.alloc = record.Ptr(zalloc);
    peer.free = record.Ptr(zfree);
    peer.user = record.Ptr(opaque);
    peer.custom = !peer.alloc.IsNull() && peer.alloc.Address() != default_alloc;
    ConfigureAllocators(peer);
}

void ZlibModule::Impl::SyncOut(Stream& peer, StreamRecord& record, std::uint32_t token) {
    record.Set(avail_in, peer.z.avail_in);
    record.Set(avail_out, peer.z.avail_out);
    record.Set(total_in, static_cast<std::uint32_t>(peer.z.total_in));
    record.Set(total_out, static_cast<std::uint32_t>(peer.z.total_out));
    record.Set(data_type, static_cast<std::uint32_t>(peer.z.data_type));
    record.Set(adler, static_cast<std::uint32_t>(peer.z.adler));
    record.Set(reserved, static_cast<std::uint32_t>(peer.z.reserved));
    record.Set(msg, peer.z.msg ? String(peer.z.msg).Value() : 0);
    record.Set(state, peer.initialized ? token : 0);
}

void ZlibModule::Impl::Unsupported(std::string_view name) {
    if (services.ledger) services.ledger->RecordUnimplemented("boundary.libz." + std::string(name), 0);
}

void ZlibModule::Impl::WriteFile(Gzip& peer) {
    Record<file_layout> head;
    head.Set(have, 0);
    head.Set(next, 0);
    head.Set(position, static_cast<std::uint32_t>(peer.file->pos));
    Write(Pointer(peer.address), head.bytes);
}
}  // namespace ogplay::runtime
