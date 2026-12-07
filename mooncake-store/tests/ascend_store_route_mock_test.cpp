#include <acl/acl.h>
#include <glog/logging.h>
#include <gtest/gtest.h>

#include <cstdlib>
#include <memory>

#include "ascend_mock_sysfs.h"
#include "real_client.h"
#include "transport/rdma_transport/ascend_storage_config.h"

extern "C" aclError aclrtGetDevice(int32_t* device) {
    *device = 7;
    return ACL_SUCCESS;
}

extern "C" aclError aclrtGetPhyDevIdByLogicDevId(int32_t, int32_t* device) {
    *device = 17;
    return ACL_SUCCESS;
}

namespace mooncake {
namespace {
#if GTEST_HAS_DEATH_TEST
struct SetupOptions {
    size_t global_size{};
    size_t local_size{};
    bool staging{true};
    bool offload{false};
    bool shared_engine{false};
    const char* ipc_path{""};
    const char* force_transport{nullptr};
};

bool RejectsRouteSetup(const SetupOptions& options) {
    FLAGS_logtostderr = true;
    test_support::MockRnicTree tree;
    if (tree.root.empty() || !tree.AddGid(2, 3, "::ffff:192.0.2.17\n"))
        return false;

    Json::Value config;
    config["protocol"] = "rdma";
    config["ascend_transfer"]["mode"] =
        options.staging ? "data_staging" : "parameter_direct";
    auto& plane = config[options.staging ? "data_plane" : "parameter_plane"];
    plane["schema_version"] = 1;
    plane["network"] = "rdma";
    plane["memory_registration"] = "ub";
    plane["devices"]["17"]["rdma_device"] = "mock-rnic";
    plane["devices"]["17"]["rdma_ip"] = "192.0.2.17";
    const auto path = std::filesystem::path(tree.root) / "routing.json";
    std::ofstream output(path);
    output << config.toStyledString();
    output.close();
    if (!output || setenv("MOONCAKE_CONFIG_PATH", path.c_str(), 1) != 0 ||
        setenv("MC_STORE_NOF_HOST_STAGING", "0", 1) != 0)
        return false;
    for (const char* flag : {"MC_USE_TENT", "MC_USE_TEV1", "MC_FORCE_TCP",
                             "MC_FORCE_SHM"}) {
        if (unsetenv(flag) != 0) return false;
    }
    if (options.force_transport && setenv(options.force_transport, "1", 1) != 0)
        return false;
    test_support::RedirectAscendSysfs(tree.root.c_str());

    auto client = RealClient::create();
    const auto engine = options.shared_engine ? std::make_shared<TransferEngine>()
                                              : nullptr;
    const int result = client->setup_real(
        "127.0.0.1", "P2PHANDSHAKE", options.global_size, options.local_size,
        "rdma", "", "127.0.0.1:1", engine, options.ipc_path, options.offload);
    return AscendStorageConfig::GetInstance().HasRoute() &&
           result == static_cast<int>(ErrorCode::INVALID_PARAMS);
}

TEST(AscendStoreRouteDeathTest, RejectsSharedEngineAndIpcRoutes) {
    EXPECT_EXIT(std::exit(RejectsRouteSetup({.shared_engine = true}) ? 0 : 1),
                ::testing::ExitedWithCode(0), "independent classic RDMA");
    EXPECT_EXIT(std::exit(RejectsRouteSetup({.ipc_path = "unused"}) ? 0 : 1),
                ::testing::ExitedWithCode(0), "independent classic RDMA");
}

TEST(AscendStoreRouteDeathTest, RejectsMemoryAndFileOffloadWithoutLocalPool) {
    EXPECT_EXIT(std::exit(RejectsRouteSetup({.global_size = 4096}) ? 0 : 1),
                ::testing::ExitedWithCode(0), "independent classic RDMA");
    EXPECT_EXIT(std::exit(RejectsRouteSetup({.offload = true}) ? 0 : 1),
                ::testing::ExitedWithCode(0), "independent classic RDMA");
}

TEST(AscendStoreRouteDeathTest, RejectsTransportOverrides) {
    for (const char* flag : {"MC_USE_TENT", "MC_USE_TEV1", "MC_FORCE_TCP",
                             "MC_FORCE_SHM"}) {
        SCOPED_TRACE(flag);
        EXPECT_EXIT(std::exit(RejectsRouteSetup({.force_transport = flag}) ? 0 : 1),
                    ::testing::ExitedWithCode(0), "independent classic RDMA");
    }
}

TEST(AscendStoreRouteDeathTest, RejectsRoutesUnsupportedByStoreBuild) {
    EXPECT_EXIT(std::exit(RejectsRouteSetup({.local_size = 4096}) ? 0 : 1),
                ::testing::ExitedWithCode(0), "");
    EXPECT_EXIT(std::exit(RejectsRouteSetup({.staging = false}) ? 0 : 1),
                ::testing::ExitedWithCode(0), "");
}
#endif
}  // namespace
}  // namespace mooncake
