// SPDX-License-Identifier: GPL-3.0-or-later
#include "svc_test_util.h"
#include "nxrt/config.h"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <unistd.h>

NXTEST_GROUP(guest_fsp)

NXTEST(list_mount_and_read_sparse_addons) {
    namespace fs = std::filesystem;
    using nxsvc::Args;
    std::string dir = (fs::temp_directory_path() / "xc2-dlc-XXXXXX").string();
    REQUIRE(mkdtemp(dir.data()));
    struct Cleanup {
        fs::path root;
        ~Cleanup() {
            nxrt::config_clear();
            nxrt::services::profile_reload();
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    } temp{dir};
    const auto root = temp.root / "dlc";
    const auto dump = temp.root / "source";
    fs::create_directories(dump);
    std::ofstream(dump / "file") << "linked";
    fs::create_directories(root / "0100e95004039001");
    fs::create_directory_symlink(dump, root / "0100e95004039001/romfs");
    for (const auto& [folder, data] : {
             std::pair{"0100E95004039063/0/data/0/romfs", "old"},
             std::pair{"0100E95004039063/0/updates/65536/data/0/RomFS", "new"},
             std::pair{"0100e95004039062/romfs", "upgrade"},
             std::pair{"0100e95004038008/0/romfs", "alternate"},
             std::pair{"0100e95004038000/romfs", "base"}}) {
        fs::create_directories(root / folder);
        std::ofstream(root / folder / "file") << data;
    }
    nxsvc::Env env;
    nxrt::config_set("process", "program_id", "0x0100E95004038000");
    nxrt::config_set("aoc", "dir", root.c_str());
    nxrt::services::profile_reload();
    auto aoc = nxsvc::connect("aoc:u");
    auto fsp = nxsvc::connect("fsp-srv");
    REQUIRE(aoc.valid() && fsp.valid());
    auto& ids = nxsvc::guest_array<4, uint32_t>();
    auto list = aoc.call(3, Args().u32(0).u32(4).buf_b(ids, sizeof ids));
    REQUIRE(list.ok() && list.get<int32_t>(0) == 3);
    REQUIRE(ids[0] == 1 && ids[1] == 7 && ids[2] == 99);
    auto base = aoc.call(5, Args().with_pid());
    REQUIRE(base.ok());
    auto open = [&](uint32_t index) {
        return fsp.call(202, Args().u64(0).u64(base.get<uint64_t>(0) + index));
    };
    auto& buffer = nxsvc::guest_array<32, char>();
    const char* expected[] = {"linked", "alternate", "new"};
    for (size_t i = 0; i < 3; ++i) {
        auto storage = fsp.sub(open(ids[i]));
        REQUIRE(storage.valid());
        const auto size = std::strlen(expected[i]);
        REQUIRE(storage.call(0, Args().i64(0x200).i64(size).buf_b(buffer, size)).ok());
        CHECK(std::memcmp(buffer, expected[i], size) == 0);
    }
    CHECK(!open(98).ok());
    CHECK(!open(2).ok());
    auto page = aoc.call(3, Args().u32(1).u32(1).buf_b(ids, sizeof ids));
    CHECK(page.ok() && page.get<int32_t>(0) == 1 && ids[0] == 7);
    auto end = aoc.call(3, Args().u32(3).u32(4).buf_b(ids, sizeof ids));
    CHECK(end.ok() && end.get<int32_t>(0) == 0);

    nxrt::config_set("aoc", "list", "0");
    auto disabled = aoc.call(2, Args().with_pid());
    CHECK(disabled.ok() && disabled.get<int32_t>(0) == 0);
    CHECK(!open(1).ok());
    std::ofstream(root / "indices.txt") << "99\n98\n2\n99\n";
    nxrt::config_set("aoc", "list", "1");
    auto filtered = aoc.call(3, Args().u32(0).buf_b(ids, sizeof ids));
    CHECK(filtered.ok() && filtered.get<int32_t>(0) == 1 && ids[0] == 99);
    CHECK(!open(1).ok());

    const auto other = temp.root / "other";
    fs::create_directories(other / "0100e95004039001/romfs");
    std::ofstream(other / "0100e95004039001/romfs/file") << "second";
    nxrt::config_set("aoc", "dir", other.c_str());
    auto storage = fsp.sub(open(1));
    REQUIRE(storage.valid());
    REQUIRE(storage.call(0, Args().i64(0x200).i64(6).buf_b(buffer, 6)).ok());
    CHECK(std::memcmp(buffer, "second", 6) == 0);
}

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
