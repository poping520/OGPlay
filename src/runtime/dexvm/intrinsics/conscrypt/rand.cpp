#include "shared.h"
#include <climits>
#include "ogplay/runtime/dexvm/io_runtime.h"
#include "ogplay/runtime/vfs/vfs.h"
#include <algorithm>

namespace ogplay::runtime::dexvm::intrinsics::conscrypt {
void AddRand(Builder& b) {
    Bind(b, "clinit", "()V", [](Call& c) {
        (void)c;
        return VmValue::Void();
    });
    Bind(b, "RAND_seed", "([B)V", [](Call& c) {
        auto bytes = Bytes(c, c.arguments[0].ref);
        RAND_seed(bytes.data(), static_cast<int>(bytes.size()));
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Void();
    });
    Bind(b, "RAND_bytes", "([B)V", [](Call& c) {
        auto a = c.arguments[0].ref;
        Range(c, a, 0, 0);
        int left = c.vm.Model().ArrayLength(a), offset = 0;
        std::array<unsigned char, 4096> bytes{};
        while (left) {
            int n = std::min(left, static_cast<int>(bytes.size()));
            Check(RAND_bytes(bytes.data(), n) == 1, "Ljava/security/ProviderException;", "RAND_bytes failed");
            Write(c, a, offset, std::span(bytes).first(static_cast<std::size_t>(n)));
            left -= n;
            offset += n;
        }
        OPENSSL_cleanse(bytes.data(), bytes.size());
        return VmValue::Void();
    });
    Bind(b, "RAND_load_file", "(Ljava/lang/String;J)I", [](Call& c) {
        const auto path = Text(c, c.arguments[0].ref, "filename == null");
        auto* fs = c.vm.IO().FileSystem();
        if (!fs) return VmValue::Int(-1);
        auto limit = c.arguments[1].AsLong();
        if (limit < 0) limit = static_cast<std::int64_t>(fs->Stat(path).value_or(IoFileInfo{}).size);
        int fd = -1, total = 0;
        try {
            fd = fs->OpenHandle(path, true, false, false, false);
            std::array<std::byte, 4096> bytes{};
            while (total < limit && total < INT_MAX) {
                const auto size =
                    static_cast<std::size_t>(std::min<std::int64_t>({limit - total, 4096, INT_MAX - total}));
                const auto n = fs->ReadHandle(fd, std::span(bytes).first(size));
                if (!n) break;
                total += static_cast<int>(n);
            }
            fs->CloseHandle(fd);
            return VmValue::Int(total);
        } catch (const IoRuntimeError&) {
            if (fd >= 0) fs->CloseHandle(fd);
            return VmValue::Int(-1);
        }
    });
}
}  // namespace ogplay::runtime::dexvm::intrinsics::conscrypt
