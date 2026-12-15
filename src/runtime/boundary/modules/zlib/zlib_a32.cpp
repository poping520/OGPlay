// All A32 argument decoding is local to this adapter. Engine/peer code never
// reads registers or stack slots. API19's *64 aliases use its 32-bit off_t.
#include "zlib_internal.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

extern "C" void ogplay_z_gz_memory_error(gzFile);

namespace ogplay::runtime {
using namespace zlib_boundary;

namespace {
using O = Operation;
template <O Op>
constexpr bool initializing =
    Op == O::F_deflateInit_ || Op == O::F_deflateInit2_ || Op == O::F_inflateInit_ || Op == O::F_inflateInit2_;
template <O Op>
constexpr bool inflater =
    Op == O::F_inflate || Op == O::F_inflateInit_ || Op == O::F_inflateInit2_ || Op == O::F_inflateEnd ||
    Op == O::F_inflateReset || Op == O::F_inflateReset2 || Op == O::F_inflateResetKeep || Op == O::F_inflatePrime ||
    Op == O::F_inflateSetDictionary || Op == O::F_inflateGetDictionary || Op == O::F_inflateUndermine ||
    Op == O::F_inflateGetHeader || Op == O::F_inflateSync || Op == O::F_inflateSyncPoint || Op == O::F_inflateMark;
template <O Op>
constexpr bool streaming = initializing<Op> || inflater<Op> || Op == O::F_deflate || Op == O::F_deflateEnd ||
                           Op == O::F_deflateSetDictionary || Op == O::F_deflateResetKeep || Op == O::F_deflateReset ||
                           Op == O::F_deflateSetHeader || Op == O::F_deflatePending || Op == O::F_deflatePrime ||
                           Op == O::F_deflateTune || Op == O::F_deflateBound || Op == O::F_deflateParams;

std::uint32_t Word(int result) {
    return std::bit_cast<std::uint32_t>(result);
}

Bytef* Data(std::vector<std::byte>& bytes) {
    return bytes.empty() ? nullptr : reinterpret_cast<Bytef*>(bytes.data());
}

const Bytef* Data(const std::vector<std::byte>& bytes) {
    return bytes.empty() ? nullptr : reinterpret_cast<const Bytef*>(bytes.data());
}
}  // namespace

template <Operation Op>
BoundaryResult ZlibModule::Invoke(const A32CallFrame& call) {
    auto& s = *impl_;
    const auto u = [&](std::size_t i) { return call.Scalar<std::uint32_t>(i); };
    const auto i = [&](std::size_t n) { return call.Scalar<std::int32_t>(n); };
    const auto p = [&](std::size_t n) { return call.Pointer<std::byte>(n); };
    try {
        if constexpr (Op == O::F_zlibVersion)
            return s.String("1.2.8").Value();
        else if constexpr (Op == O::F_zlibCompileFlags)
            return 0x55U;
        else if constexpr (Op == O::F_zError) {
            if (i(0) < Z_VERSION_ERROR || i(0) > Z_NEED_DICT) throw std::invalid_argument("invalid zlib error code");
            return s.String(zError(i(0))).Value();
        } else if constexpr (Op == O::F_get_crc_table)
            return s.crc_table.Value();
        else if constexpr (Op == O::F_inflateBack || Op == O::F_inflateBackInit_ || Op == O::F_inflateBackEnd ||
                           Op == O::F_gzprintf || Op == O::F_gzvprintf) {
            if constexpr (Op == O::F_inflateBack) s.Unsupported("inflateBack");
            if constexpr (Op == O::F_inflateBackInit_) s.Unsupported("inflateBackInit_");
            if constexpr (Op == O::F_inflateBackEnd) s.Unsupported("inflateBackEnd");
            if constexpr (Op == O::F_gzprintf) s.Unsupported("gzprintf");
            if constexpr (Op == O::F_gzvprintf) s.Unsupported("gzvprintf");
            return Word(Op == O::F_gzprintf || Op == O::F_gzvprintf ? 0 : Z_STREAM_ERROR);
        } else if constexpr (Op == O::F_zcalloc) {
            if (!s.hooks.invoke_libc) throw std::logic_error("zlib guest malloc hook absent");
            const std::array args{u(1) * u(2)};
            return s.hooks.invoke_libc(call.ThreadId(), "malloc", args);
        } else if constexpr (Op == O::F_zcfree) {
            if (!s.hooks.invoke_libc) throw std::logic_error("zlib guest free hook absent");
            const std::array args{u(1)};
            s.hooks.invoke_libc(call.ThreadId(), "free", args);
            return 0;
        } else if constexpr (Op == O::F_adler32 || Op == O::F_crc32) {
            if constexpr (Op == O::F_adler32) {
                if (p(1).IsNull() && u(2) == 1)
                    throw memory::MemoryFault(p(1).Address(), memory::AccessType::read, memory::FaultReason::unmapped,
                                              call.ThreadId());
            }
            const auto* input = s.Direct(p(1), u(2), memory::AccessType::read);
            const auto value = Op == O::F_adler32 ? adler32(u(0), input, u(2)) : crc32(u(0), input, u(2));
            return static_cast<std::uint32_t>(value);
        } else if constexpr (Op == O::F_adler32_combine || Op == O::F_adler32_combine64 || Op == O::F_crc32_combine ||
                             Op == O::F_crc32_combine64) {
            if constexpr (Op == O::F_adler32_combine || Op == O::F_adler32_combine64)
                return static_cast<std::uint32_t>(adler32_combine(u(0), u(1), i(2)));
            else
                return static_cast<std::uint32_t>(crc32_combine(u(0), u(1), i(2)));
        } else if constexpr (Op == O::F_compressBound)
            return static_cast<std::uint32_t>(compressBound(u(0)));
        else if constexpr (Op == O::F_compress || Op == O::F_compress2 || Op == O::F_uncompress) {
            const auto requested = s.services.address_space.Read32(p(1).Address());
            const auto limit = s.Prefix(p(0), requested, memory::AccessType::write);
            const auto length = Op == O::F_uncompress ? s.Prefix(p(2), u(3), memory::AccessType::read) : u(3);
            auto* output = s.Direct(p(0), limit, memory::AccessType::write);
            const auto* input = s.Direct(p(2), length, memory::AccessType::read);
            uLongf capacity = limit;
            int result;
            if constexpr (Op == O::F_uncompress)
                result = uncompress(output, &capacity, input, length);
            else if constexpr (Op == O::F_compress)
                result = compress(output, &capacity, input, length);
            else
                result = compress2(output, &capacity, input, length, i(4));
            s.services.address_space.Write32(p(1).Address(),
                                             result == Z_OK ? static_cast<std::uint32_t>(capacity) : requested);
            if (result == Z_BUF_ERROR && limit < requested) s.OutputFault(p(0), limit, call.ThreadId());
            return Word(result);
        } else if constexpr (streaming<Op>) {
            if constexpr (initializing<Op>) {
                constexpr auto version_index = Op == O::F_deflateInit2_   ? 6U
                                               : Op == O::F_deflateInit_  ? 2U
                                               : Op == O::F_inflateInit2_ ? 2U
                                                                          : 1U;
                if (p(version_index).IsNull() || u(version_index + 1) != stream_layout.size ||
                    s.services.address_space.Read8(p(version_index).Address()) != static_cast<std::uint8_t>('1'))
                    return Word(Z_VERSION_ERROR);
            }
            if (p(0).IsNull()) {
                if constexpr (Op == O::F_deflateBound) return static_cast<std::uint32_t>(deflateBound(nullptr, u(1)));
                return Word(Op == O::F_inflateMark ? -65536 : Z_STREAM_ERROR);
            }
            StreamRecord record;
            s.services.address_space.Read(p(0).Address(), record.bytes);
            auto token = record.Get(state);
            std::shared_ptr<Stream> peer;
            if constexpr (initializing<Op>) {
                peer = std::make_shared<Stream>(inflater<Op>);
                peer->hooks = &s.hooks;
                if (record.Ptr(zalloc).IsNull()) {
                    record.Set(zalloc, s.default_alloc.Value());
                    record.Set(opaque, 0);
                }
                if (record.Ptr(zfree).IsNull()) record.Set(zfree, s.default_free.Value());
            } else {
                peer = s.Get(token, inflater<Op>);
                if (!peer) {
                    if constexpr (Op == O::F_deflateBound)
                        return static_cast<std::uint32_t>(deflateBound(nullptr, u(1)));
                    return Word(Op == O::F_inflateMark ? -65536 : Z_STREAM_ERROR);
                }
            }
            Active active(peer.get());
            const std::lock_guard lock(peer->mutex);
            peer->tid = call.ThreadId();
            peer->failure = {};
            s.SyncIn(*peer, record);
            AllocationScope allocating(*peer);
            int result = Z_OK;
            std::uint32_t scalar = 0;
            // One engine call works on the checked guest backing directly: zlib only
            // reads input it consumes and output it produced in this call, so no
            // snapshot or write-back is needed. Ranges are resolved per call only.
            constexpr bool has_output = Op == O::F_inflate || Op == O::F_deflate || Op == O::F_deflateParams;
            constexpr bool has_input = has_output || Op == O::F_inflateSync;
            auto& stream = peer->z;
            if constexpr (has_input && inflater<Op>)
                stream.avail_in = s.Prefix(record.Ptr(next_in), stream.avail_in, memory::AccessType::read);
            if constexpr (has_output)
                stream.avail_out = s.Prefix(record.Ptr(next_out), stream.avail_out, memory::AccessType::write);
            const auto input_limit = stream.avail_in;
            const auto output_limit = stream.avail_out;
            if constexpr (has_input)
                stream.next_in = s.Direct(record.Ptr(next_in), input_limit, memory::AccessType::read);
            if constexpr (has_output)
                stream.next_out = s.Direct(record.Ptr(next_out), output_limit, memory::AccessType::write);
            if constexpr (Op == O::F_deflateInit_)
                result = deflateInit(&peer->z, i(1));
            else if constexpr (Op == O::F_deflateInit2_)
                result = deflateInit2(&peer->z, i(1), i(2), i(3), i(4), i(5));
            else if constexpr (Op == O::F_inflateInit_)
                result = inflateInit(&peer->z);
            else if constexpr (Op == O::F_inflateInit2_)
                result = inflateInit2(&peer->z, i(1));
            else if constexpr (Op == O::F_deflate || Op == O::F_inflate || Op == O::F_deflateParams) {
                const std::lock_guard header_lock(peer->header->mutex);
                const bool sync_header =
                    inflater<Op> ? ogplay_z_inflate_header_active(&stream) : ogplay_z_deflate_header_active(&stream);
                if (sync_header) s.ReadHeader(*peer, inflater<Op>);
                if constexpr (Op == O::F_deflate)
                    result = deflate(&peer->z, i(1));
                else if constexpr (Op == O::F_inflate)
                    result = inflate(&peer->z, i(1));
                else
                    result = deflateParams(&peer->z, i(1), i(2));
                if (sync_header) s.WriteHeader(*peer);
            } else if constexpr (Op == O::F_deflateEnd)
                result = deflateEnd(&peer->z);
            else if constexpr (Op == O::F_inflateEnd)
                result = inflateEnd(&peer->z);
            else if constexpr (Op == O::F_deflateReset)
                result = deflateReset(&peer->z);
            else if constexpr (Op == O::F_inflateReset)
                result = inflateReset(&peer->z);
            else if constexpr (Op == O::F_inflateReset2)
                result = inflateReset2(&peer->z, i(1));
            else if constexpr (Op == O::F_deflateResetKeep)
                result = deflateResetKeep(&peer->z);
            else if constexpr (Op == O::F_inflateResetKeep)
                result = inflateResetKeep(&peer->z);
            else if constexpr (Op == O::F_deflatePrime)
                result = deflatePrime(&peer->z, i(1), i(2));
            else if constexpr (Op == O::F_inflatePrime)
                result = inflatePrime(&peer->z, i(1), i(2));
            else if constexpr (Op == O::F_deflateTune)
                result = deflateTune(&peer->z, i(1), i(2), i(3), i(4));
            else if constexpr (Op == O::F_inflateSync)
                result = inflateSync(&peer->z);
            else if constexpr (Op == O::F_inflateSyncPoint)
                result = inflateSyncPoint(&peer->z);
            else if constexpr (Op == O::F_inflateUndermine)
                result = inflateUndermine(&peer->z, i(1));
            else if constexpr (Op == O::F_inflateMark)
                scalar = static_cast<std::uint32_t>(inflateMark(&peer->z));
            else if constexpr (Op == O::F_deflateBound)
                scalar = static_cast<std::uint32_t>(deflateBound(&peer->z, u(1)));
            else if constexpr (Op == O::F_deflateSetDictionary || Op == O::F_inflateSetDictionary) {
                if (p(1).IsNull() && u(2))
                    s.services.address_space.Validate({p(1).Address(), u(2)}, memory::AccessType::read);
                const auto dictionary = s.Read(p(1), u(2));
                if constexpr (Op == O::F_deflateSetDictionary)
                    result = deflateSetDictionary(&peer->z, Data(dictionary), u(2));
                else
                    result = inflateSetDictionary(&peer->z, Data(dictionary), u(2));
            } else if constexpr (Op == O::F_inflateGetDictionary) {
                std::array<Bytef, 32768> dictionary{};
                uInt count = 0;
                result = inflateGetDictionary(&peer->z, p(1).IsNull() ? nullptr : dictionary.data(), &count);
                if (result == Z_OK) {
                    if (!p(1).IsNull()) s.Write(p(1), std::as_bytes(std::span(dictionary).first(count)));
                    if (!p(2).IsNull()) s.services.address_space.Write32(p(2).Address(), count);
                }
            } else if constexpr (Op == O::F_deflatePending) {
                unsigned pending = 0;
                int bits = 0;
                result = deflatePending(&peer->z, &pending, &bits);
                if (result == Z_OK) {
                    if (!p(1).IsNull()) s.services.address_space.Write32(p(1).Address(), pending);
                    if (!p(2).IsNull()) s.services.address_space.Write32(p(2).Address(), Word(bits));
                }
            } else if constexpr (Op == O::F_inflateGetHeader || Op == O::F_deflateSetHeader) {
                const auto previous = peer->header;
                peer->header = std::make_shared<Header>();
                peer->header->address = p(1);
                bool installed = false;
                try {
                    s.ReadHeader(*peer, inflater<Op>);
                    if constexpr (Op == O::F_inflateGetHeader) {
                        if (p(1).IsNull())
                            s.services.address_space.Validate({p(1).Address(), header_layout.size},
                                                              memory::AccessType::write);
                    }
                    auto* header = p(1).IsNull() ? nullptr : &peer->header->value;
                    if constexpr (Op == O::F_inflateGetHeader)
                        result = inflateGetHeader(&peer->z, header);
                    else
                        result = deflateSetHeader(&peer->z, header);
                    installed = result == Z_OK;
                    if (installed)
                        s.WriteHeader(*peer);
                    else
                        peer->header = previous;
                } catch (...) {
                    if (!installed) peer->header = previous;
                    throw;
                }
            }
            if constexpr (initializing<Op>) {
                peer->initialized = result == Z_OK;
                peer->first_allocation = false;
                if (peer->initialized) token = s.Add(peer);
            }
            if constexpr (Op == O::F_deflateEnd || Op == O::F_inflateEnd) {
                // deflateEnd also frees the state on Z_DATA_ERROR.
                peer->initialized = peer->z.state != nullptr;
                if (!peer->initialized) s.Erase(token);
            }
            // Restore the unoffered tail and advance only by the bytes actually used.
            if constexpr (has_input) {
                const auto consumed = input_limit - stream.avail_in;
                record.Set(next_in, record.Get(next_in) + consumed);
                stream.avail_in = record.Get(avail_in) - consumed;
            }
            if constexpr (has_output) {
                const auto produced = output_limit - stream.avail_out;
                record.Set(next_out, record.Get(next_out) + produced);
                stream.avail_out = record.Get(avail_out) - produced;
            }
            peer->z.next_in = nullptr;
            peer->z.next_out = nullptr;
            s.SyncOut(*peer, record, token);
            s.Write(p(0), record.bytes);
            if (peer->failure) std::rethrow_exception(peer->failure);
            if constexpr (Op == O::F_inflateMark || Op == O::F_deflateBound) return scalar;
            return Word(result);
        } else if constexpr (Op == O::F_deflateCopy || Op == O::F_inflateCopy) {
            if (p(0).IsNull() || p(1).IsNull()) return Word(Z_STREAM_ERROR);
            StreamRecord record;
            s.services.address_space.Read(p(1).Address(), record.bytes);
            constexpr bool inflate = Op == O::F_inflateCopy;
            const auto source = s.Get(record.Get(state), inflate);
            if (!source) return Word(Z_STREAM_ERROR);
            Active active(source.get());
            const std::lock_guard lock(source->mutex);
            auto target = std::make_shared<Stream>(inflate);
            target->hooks = &s.hooks;
            target->tid = source->tid = call.ThreadId();
            s.SyncIn(*source, record);
            s.SyncIn(*target, record);
            AllocationScope allocating(*target);
            const auto result = inflate ? inflateCopy(&target->z, &source->z) : deflateCopy(&target->z, &source->z);
            if (result == Z_OK) {
                target->initialized = true;
                const auto token = s.Add(target);
                ConfigureAllocators(*target);
                // The native copy retains the same caller-owned gz_header. Keep
                // its mirror alive independently of the source stream's lifetime.
                target->header = source->header;
                s.SyncOut(*target, record, token);
                s.Write(p(0), record.bytes);
            }
            if (target->failure) std::rethrow_exception(target->failure);
            return Word(result);
        } else if constexpr (Op == O::F_gzopen || Op == O::F_gzopen64 || Op == O::F_gzdopen) {
            const auto mode = s.ReadString(p(1));
            auto peer = std::make_shared<Gzip>();
            peer->hooks = &s.hooks;
            peer->tid = call.ThreadId();
            ConfigureIo(*peer);
            // Reserve an arena slot before opening: exhaustion must not create or
            // truncate a guest file and gzdopen must not claim its fd on failure.
            const auto address = s.AddFile(peer);
            if (!address) return 0;
            IoScope io(*peer);
            if constexpr (Op == O::F_gzdopen)
                peer->file = gzdopen(i(0), mode.c_str());
            else {
                const auto path = s.ReadString(p(0));
                peer->file = gzopen(path.c_str(), mode.c_str());
            }
            if (!peer->file) {
                s.EraseFile(peer->address);
                return 0;
            }
            s.WriteFile(*peer);
            return address;
        } else {
            // All remaining exports operate on gzFile; gzungetc puts its file second.
            const auto file_pointer = p(Op == O::F_gzungetc ? 1 : 0);
            const auto peer = s.File(file_pointer);
            if (!peer) {
                if constexpr (Op == O::F_gzerror || Op == O::F_gzgets || Op == O::F_gzclearerr || Op == O::F_gzeof ||
                              Op == O::F_gzdirect || Op == O::F_gzwrite)
                    return 0;
                if constexpr (Op == O::F_gzclose || Op == O::F_gzclose_r || Op == O::F_gzclose_w ||
                              Op == O::F_gzsetparams)
                    return Word(Z_STREAM_ERROR);
                return UINT32_MAX;
            }
            Active active(peer.get());
            const std::lock_guard lock(peer->mutex);
            if (!peer->file) return Word(Z_STREAM_ERROR);
            peer->tid = call.ThreadId();
            std::uint32_t result = 0;
            if constexpr (Op == O::F_gzbuffer)
                result = Word(gzbuffer(peer->file, u(1)));
            else if constexpr (Op == O::F_gzrewind)
                result = Word(gzrewind(peer->file));
            else if constexpr (Op == O::F_gzseek || Op == O::F_gzseek64)
                result = static_cast<std::uint32_t>(gzseek(peer->file, i(1), i(2)));
            else if constexpr (Op == O::F_gztell || Op == O::F_gztell64)
                result = static_cast<std::uint32_t>(gztell(peer->file));
            else if constexpr (Op == O::F_gzoffset || Op == O::F_gzoffset64)
                result = static_cast<std::uint32_t>(gzoffset(peer->file));
            else if constexpr (Op == O::F_gzeof)
                result = Word(gzeof(peer->file));
            else if constexpr (Op == O::F_gzdirect)
                result = Word(gzdirect(peer->file));
            else if constexpr (Op == O::F_gzclearerr)
                gzclearerr(peer->file);
            else if constexpr (Op == O::F_gzgetc || Op == O::F_gzgetc_)
                result = Word(gzgetc(peer->file));
            else if constexpr (Op == O::F_gzungetc)
                result = Word(gzungetc(i(0), peer->file));
            else if constexpr (Op == O::F_gzputc)
                result = Word(gzputc(peer->file, i(1)));
            else if constexpr (Op == O::F_gzflush)
                result = Word(gzflush(peer->file, i(1)));
            else if constexpr (Op == O::F_gzsetparams)
                result = Word(gzsetparams(peer->file, i(1), i(2)));
            else if constexpr (Op == O::F_gzread || Op == O::F_gzwrite) {
                constexpr auto access = Op == O::F_gzread ? memory::AccessType::write : memory::AccessType::read;
                const bool oversized = u(2) > std::numeric_limits<int>::max();
                if (!oversized && p(1).IsNull() && u(2))
                    s.services.address_space.Validate({p(1).Address(), 1}, access, call.ThreadId());
                const auto length = !oversized && Op == O::F_gzread ? s.Prefix(p(1), u(2), access) : u(2);
                auto* buffer = oversized ? nullptr : s.Direct(p(1), length, access);
                if constexpr (Op == O::F_gzread) {
                    result = Word(gzread(peer->file, buffer, length));
                    if (length < u(2) && result == length) s.OutputFault(p(1), length, call.ThreadId());
                } else
                    result = Word(gzwrite(peer->file, buffer, length));
            } else if constexpr (Op == O::F_gzputs) {
                const auto text = s.ReadString(p(1), UINT32_MAX);
                result = Word(gzputs(peer->file, text.c_str()));
            } else if constexpr (Op == O::F_gzgets) {
                if (i(2) <= 0 || p(1).IsNull()) return 0;
                const auto limit = s.Prefix(p(1), u(2), memory::AccessType::write);
                auto bytes = s.Output(p(1), limit);
                // With only one accessible byte, distinguish EOF from a missing terminator.
                if (limit == 1 && limit < u(2)) bytes.resize(2);
                const auto line =
                    gzgets(peer->file, reinterpret_cast<char*>(Data(bytes)), static_cast<int>(bytes.size()));
                if (line) {
                    const auto end = std::find(bytes.rbegin(), bytes.rend(), std::byte{0}).base();
                    const auto count = static_cast<std::size_t>(end - bytes.begin());
                    if (count > limit || (limit < u(2) && count == limit && line[count - 2] != '\n'))
                        s.OutputFault(p(1), limit, call.ThreadId());
                    s.Write(p(1), std::span(bytes).first(count));
                    result = u(1);
                }
            } else if constexpr (Op == O::F_gzerror) {
                int error = 0;
                const char* message = gzerror(peer->file, &error);
                if (std::strlen(message) + 1 > kErrorCapacity) {
                    ogplay_z_gz_memory_error(peer->file);
                    message = gzerror(peer->file, &error);
                }
                const auto address = peer->address.Add(16);
                s.Write(Pointer(address), std::as_bytes(std::span(message, std::strlen(message) + 1)));
                if (!p(1).IsNull()) s.services.address_space.Write32(p(1).Address(), Word(error));
                result = address.Value();
            } else if constexpr (Op == O::F_gzclose || Op == O::F_gzclose_r || Op == O::F_gzclose_w) {
                int error;
                if constexpr (Op == O::F_gzclose_r)
                    error = gzclose_r(peer->file);
                else if constexpr (Op == O::F_gzclose_w)
                    error = gzclose_w(peer->file);
                else
                    error = gzclose(peer->file);
                // Wrong close direction is a stream error and retains the file.
                if (error != Z_STREAM_ERROR) {
                    peer->file = nullptr;
                    s.EraseFile(peer->address);
                }
                if (peer->failure) std::rethrow_exception(peer->failure);
                return Word(error);
            } else
                static_assert(Op != Op, "unbound zlib operation");
            s.WriteFile(*peer);
            if (peer->failure) std::rethrow_exception(peer->failure);
            return result;
        }
    } catch (const std::bad_alloc&) {
        if constexpr (Op == O::F_gzopen || Op == O::F_gzopen64 || Op == O::F_gzdopen) return 0;
        return Word(Z_MEM_ERROR);
    }
}

template <Operation Op>
bool ZlibModule::CanRunFast(const A32CallFrame& call) const noexcept {
    // gz I/O errors read guest strerror; zcalloc/zcfree call guest libc.
    if constexpr (Op >= O::F_gzopen || Op == O::F_zcalloc || Op == O::F_zcfree) {
        return false;
    } else if constexpr (streaming<Op> || Op == O::F_deflateCopy || Op == O::F_inflateCopy) {
        // Only custom allocators run guest code; the same rule as SyncIn.
        try {
            const auto stream = call.Pointer<std::byte>(Op == O::F_deflateCopy || Op == O::F_inflateCopy ? 1 : 0);
            if (stream.IsNull()) return true;
            const auto alloc = impl_->services.address_space.Read32(
                stream.Address().Add(static_cast<std::uint32_t>(stream_layout.offsets[zalloc])));
            return alloc == 0 || alloc == impl_->default_alloc.Value();
        } catch (...) {
            return false;  // The slow boundary reports the same access fault.
        }
    } else {
        return true;
    }
}

#define OGPLAY_ZLIB_INSTANTIATE(name, id, count, op)                                                                   \
    template BoundaryResult ZlibModule::Invoke<Operation::op>(const A32CallFrame&);                                    \
    template bool ZlibModule::CanRunFast<Operation::op>(const A32CallFrame&) const noexcept;
OGPLAY_ZLIB_EXPORTS(OGPLAY_ZLIB_INSTANTIATE)
#undef OGPLAY_ZLIB_INSTANTIATE
}  // namespace ogplay::runtime
