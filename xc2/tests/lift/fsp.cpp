// SPDX-License-Identifier: GPL-3.0-or-later
#include "svc_test_util.h"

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
