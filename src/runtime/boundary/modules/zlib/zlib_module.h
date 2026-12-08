#pragma once

#include <memory>
#include <span>

#include "runtime/boundary/core/boundary_binding.h"
#include "runtime/boundary/core/boundary_catalog.h"
#include "zlib_exports.h"

namespace ogplay::runtime {
struct ZlibBoundaryHooks;
std::span<const BoundaryExportDefinition> ZlibDataExports();

class ZlibModule final {
public:
    ZlibModule(BoundaryCallServices& services, const ZlibBoundaryHooks& hooks);
    ~ZlibModule();
    [[nodiscard]] BoundaryCallServices& CallServices() noexcept;
    template <zlib_boundary::Operation Op>
    BoundaryResult Invoke(const A32CallFrame& call);
    // False when the call may run guest code (custom allocator, guest libc or
    // gz error text); such calls take the slow boundary.
    template <zlib_boundary::Operation Op>
    bool CanRunFast(const A32CallFrame& call) const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace ogplay::runtime
