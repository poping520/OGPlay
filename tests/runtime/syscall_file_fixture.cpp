#include "syscall_file_fixture.h"

#include <vector>

namespace ogplay::test {

using ogplay::memory::GuestAddress;

MetadataSyscallFixture::MetadataSyscallFixture(ogplay::runtime::VfsConfig config)
    : dispatcher(ogplay::runtime::CreateAndroidArmSyscallDispatcher(ledger)), vfs(config) {
    memory.Map({GuestAddress{0x20000}, memory.PageSize()},
               ogplay::memory::PageProtection::read | ogplay::memory::PageProtection::write);
    ogplay::runtime::BindAndroidFileSyscalls(dispatcher, vfs, memory);
    ogplay::runtime::BindAndroidFileMetadataSyscalls(dispatcher, vfs, memory);
}

void MetadataSyscallFixture::WriteString(const std::uint32_t address, const std::string& value) {
    std::vector<std::byte> bytes;
    for (const auto character : value) {
        bytes.push_back(static_cast<std::byte>(character));
    }
    bytes.push_back(std::byte{0});
    memory.Write(GuestAddress{address}, bytes);
}

std::int32_t MetadataSyscallFixture::Call(const std::uint32_t number, const std::array<std::uint32_t, 6>& args) {
    ogplay::runtime::A32SyscallFrame frame;
    frame.number = number;
    frame.thread_id = 1;
    for (std::size_t index = 0; index < args.size(); ++index) {
        frame.arguments[index] = args[index];
    }
    return dispatcher.Dispatch(frame);
}

std::uint64_t MetadataSyscallFixture::ReadField(const std::uint32_t address, const std::size_t offset,
                                                const std::size_t width) {
    std::vector<std::byte> bytes(width);
    memory.Read(GuestAddress{address + static_cast<std::uint32_t>(offset)}, bytes);
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < width; ++index) {
        value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes[index]))
                 << static_cast<unsigned>(index * 8U);
    }
    return value;
}

}  // namespace ogplay::test
