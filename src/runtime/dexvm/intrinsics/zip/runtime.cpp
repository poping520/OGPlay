#include "runtime.h"

namespace ogplay::runtime::dexvm {
ZipNativeRuntime::Stream::~Stream() {
    if (!initialized) return;
    if (kind == Kind::inflater)
        inflateEnd(&z);
    else
        deflateEnd(&z);
}
}  // namespace ogplay::runtime::dexvm
