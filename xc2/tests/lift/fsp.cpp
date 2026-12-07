// SPDX-License-Identifier: GPL-3.0-or-later
#include "svc_test_util.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <unistd.h>

NXTEST_GROUP(guest_fsp)

NXTEST(read_romfs_through_service_manager) {
    REQUIRE(nxrt::mem::init());
    nxrt::svc_init();
    nxrt::services::register_all();
    auto fsp = nxsvc::connect("fsp-srv");
    REQUIRE(fsp.valid());
    auto reply = fsp.call(200);  // OpenDataStorageByCurrentProcess
    REQUIRE(reply.ok());
    auto storage = fsp.sub(reply);
    REQUIRE(storage.valid());
    auto* buffer = reinterpret_cast<char*>(nxrt::mem::alloc_kernel(nxrt::mem::kPage));
    REQUIRE(buffer);
    REQUIRE(storage.call(0, nxsvc::Args().i64(0).i64(0x50).buf_b(buffer, 0x50)).ok());
    uint64_t header[10];
    std::memcpy(header, buffer, sizeof(header));
    REQUIRE(header[0] == 0x50 && header[9] == 0x200);
    constexpr char expected[] = "guest file read";
    constexpr auto size = sizeof(expected) - 1;
    REQUIRE(storage.call(0, nxsvc::Args().i64(header[9]).i64(size).buf_b(buffer, size)).ok());
    CHECK(std::memcmp(buffer, expected, size) == 0);
}

NXTEST(commit_and_reopen_account_save) {
    namespace fs = std::filesystem;
    using nxsvc::Args;
    constexpr char env_key[] = "NXRT_FS_SAVE_DIR";
    std::string dir = (fs::temp_directory_path() / "xc2-fsp-XXXXXX").string();
    REQUIRE(mkdtemp(dir.data()));
    struct Restore {
        fs::path dir;
        std::optional<std::string> previous;
        ~Restore() {
            if (previous) setenv("NXRT_FS_SAVE_DIR", previous->c_str(), 1);
            else unsetenv("NXRT_FS_SAVE_DIR");
            std::error_code error;
            fs::remove_all(dir, error);
        }
    };
    const char* previous = std::getenv(env_key);
    Restore cleanup{dir, previous ? std::optional<std::string>(previous) : std::nullopt};
    REQUIRE(setenv(env_key, dir.c_str(), 1) == 0);

    nxsvc::Env env;
    auto fsp = nxsvc::connect("fsp-srv");
    REQUIRE(fsp.valid());
    REQUIRE(fsp.call(1, Args().with_pid().u64(0)).ok());  // SetCurrentProcess
    std::array<uint8_t, 0x40> attr{};
    attr[8] = 1; attr[16] = 2;  // account UID
    attr[0x20] = 1;             // SaveDataType::Account
    Args create;
    create.bytes(attr.data(), attr.size()).i64(65536).i64(16384).u64(65536).u64(0).u32(0).u8(1).pad(0x1b).pad(0x10);
    REQUIRE(fsp.call(22, create).ok());  // CreateSaveDataFileSystem
    Args mount;
    mount.u8(1).pad(7).bytes(attr.data(), attr.size());  // User space

    auto* path = reinterpret_cast<char*>(nxrt::mem::alloc_kernel(nxrt::mem::kPage));
    REQUIRE(path);
    std::strcpy(path, "/slot.bin");
    constexpr std::array<uint8_t, 6> expected{0x58, 0x43, 0, 0x32, 0xff, 0x21};
    const auto host_file = fs::path(dir) / "account/01000000000000000200000000000000/slot.bin";
    {
        auto volume = fsp.sub(fsp.call(51, mount));
        REQUIRE(volume.valid());
        REQUIRE(volume.call(0, Args().u32(0).pad(4).i64(expected.size()).buf_x(path, 0x301)).ok());  // CreateFile
        auto file = volume.sub(volume.call(8, Args().u32(2).buf_x(path, 0x301)));  // OpenFile(Write)
        REQUIRE(file.valid());
        REQUIRE(file.call(1, Args().u32(1).pad(4).i64(0).i64(expected.size()).send_bytes(expected.data(), expected.size())).ok());
        file.close();
        REQUIRE(!fs::exists(host_file));
        REQUIRE(volume.call(10).ok());  // Commit
    }
    std::ifstream committed(host_file, std::ios::binary);
    std::array<uint8_t, expected.size()> bytes{};
    REQUIRE(committed.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
    CHECK(bytes == expected && committed.peek() == std::ifstream::traits_type::eof());

    auto reopened = fsp.sub(fsp.call(51, mount));
    REQUIRE(reopened.valid());
    auto file = reopened.sub(reopened.call(8, Args().u32(1).buf_x(path, 0x301)));  // OpenFile(Read)
    REQUIRE(file.valid());
    auto* buffer = path + 0x400;
    const auto read = file.call(0, Args().u32(0).pad(4).i64(0).i64(expected.size()).buf_b(buffer, expected.size()));
    REQUIRE(read.ok());
    CHECK(read.get<uint64_t>(0) == expected.size());
    CHECK(std::memcmp(buffer, expected.data(), expected.size()) == 0);
}
