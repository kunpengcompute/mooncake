#include <cerrno>
#include <cstdlib>

#include <gtest/gtest.h>
#if defined(__linux__) && GTEST_HAS_DEATH_TEST
#include <unistd.h>
#endif
#include "transport/rdma_transport/ascend_storage_config.h"
using namespace mooncake;
namespace {
Json::Value Config() {
    Json::Value root;
    root["protocol"] = "rdma";
    root["ascend_transfer"]["mode"] = "data_staging";
    auto &plane = root["data_plane"];
    plane["schema_version"] = 1;
    plane["network"] = "rdma";
    plane["strict_route"] = true;
    plane["devices"]["7"]["rdma_device"] = "hns_data_7";
    plane["devices"]["7"]["rdma_ip"] = "192.0.2.17";
    return root;
}
}  // namespace
TEST(AscendStorageConfig, Legacy) {
    AscendTransferMode mode;
    EXPECT_EQ(
        AscendStorageConfig::ParseMode(Json::Value(Json::objectValue), mode),
        0);
    EXPECT_EQ(mode, AscendTransferMode::Legacy);
}

#if defined(__linux__) && GTEST_HAS_DEATH_TEST
namespace {
[[noreturn]] void CheckConfigInitialization(const std::string &json,
                                            int expected_result) {
    char path[] = "/tmp/mooncake-ascend-config-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0 || unlink(path) != 0) std::exit(1);
    if (write(fd, json.data(), json.size()) !=
        static_cast<ssize_t>(json.size()))
        std::exit(1);
    const auto descriptor_path = "/proc/self/fd/" + std::to_string(fd);
    if (setenv("MOONCAKE_CONFIG_PATH", descriptor_path.c_str(), 1) != 0)
        std::exit(1);

    auto &config = AscendStorageConfig::GetInstance();
    const int rc = config.InitializeFromEnvironment();
    if (unsetenv("MOONCAKE_CONFIG_PATH") != 0) std::exit(1);
    const int cached_result = config.InitializeFromEnvironment();
    std::exit(rc == expected_result && cached_result == expected_result &&
                       config.Mode() == AscendTransferMode::Legacy &&
                       !config.HasRoute()
                   ? 0
                   : 1);
}
}  // namespace

TEST(AscendStorageConfigDeathTest, ReadsValidLegacyConfiguration) {
    EXPECT_EXIT(CheckConfigInitialization("{}", 0),
                ::testing::ExitedWithCode(0), "");
}

TEST(AscendStorageConfigDeathTest, CachesInvalidActivePlaneError) {
    auto root = Config();
    root["data_plane"]["schema_version"] = 2;
    EXPECT_EXIT(CheckConfigInitialization(root.toStyledString(), -EINVAL),
                ::testing::ExitedWithCode(0), "");
}

#ifndef USE_ASCEND_STAGING
TEST(AscendStorageConfigDeathTest, ReportsUnavailableStagingSupport) {
    EXPECT_EXIT(CheckConfigInitialization(Config().toStyledString(), -ENOTSUP),
                ::testing::ExitedWithCode(0), "");
}
#endif

#ifndef USE_ASCEND_NDR
TEST(AscendStorageConfigDeathTest, ReportsUnavailableParameterPlaneSupport) {
    auto root = Config();
    root["ascend_transfer"]["mode"] = "parameter_direct";
    root["parameter_plane"] = root["data_plane"];
    root["parameter_plane"]["memory_registration"] = "ub";
    EXPECT_EXIT(CheckConfigInitialization(root.toStyledString(), -ENOTSUP),
                ::testing::ExitedWithCode(0), "");
}
#endif

TEST(AscendStorageConfigDeathTest, MissingEnvironmentUsesLegacyMode) {
    EXPECT_EXIT(
        {
            if (unsetenv("MOONCAKE_CONFIG_PATH") != 0) std::exit(1);
            auto &config = AscendStorageConfig::GetInstance();
            const int rc = config.InitializeFromEnvironment();
            std::exit(rc == 0 && config.Mode() == AscendTransferMode::Legacy &&
                               !config.HasRoute()
                           ? 0
                           : 1);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(AscendStorageConfigDeathTest, EmptyConfigFileFailsInitialization) {
    EXPECT_EXIT(
        {
            if (setenv("MOONCAKE_CONFIG_PATH", "/dev/null", 1) != 0)
                std::exit(1);
            const auto rc =
                AscendStorageConfig::GetInstance().InitializeFromEnvironment();
            std::exit(rc == -EINVAL ? 0 : 1);
        },
        ::testing::ExitedWithCode(0), "");
}

TEST(AscendStorageConfigDeathTest, UnreadableConfigFileFailsInitialization) {
    EXPECT_EXIT(
        {
            if (setenv("MOONCAKE_CONFIG_PATH", "/proc/self/fd/-1", 1) != 0)
                std::exit(1);
            auto &config = AscendStorageConfig::GetInstance();
            const int rc = config.InitializeFromEnvironment();
            std::exit(rc == -EINVAL && !config.HasRoute() ? 0 : 1);
        },
        ::testing::ExitedWithCode(0), "");
}
#endif
TEST(AscendStorageConfig, PhysicalMappingAndInactivePlane) {
    auto root = Config();
    root["parameter_plane"] = "invalid but inactive";
    AscendStorageDevice device;
    EXPECT_EQ(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              0);
    EXPECT_EQ(device.physical_device_id, 7);
    EXPECT_EQ(device.rdma_device, "hns_data_7");
    EXPECT_NE(AscendStorageConfig::ParseDevice(
                  root, 0, AscendTransferMode::DataStaging, device),
              0);
}
TEST(AscendStorageConfig, DirectCompatibility) {
    auto root = Config();
    root.removeMember("ascend_transfer");
    root["parameter_plane"] = root["data_plane"];
    root.removeMember("data_plane");
    root["parameter_plane"]["memory_registration"] = "ub";
    AscendTransferMode mode;
    AscendStorageDevice device;
    ASSERT_EQ(AscendStorageConfig::ParseMode(root, mode), 0);
    EXPECT_EQ(mode, AscendTransferMode::ParameterDirect);
    EXPECT_EQ(AscendStorageConfig::ParseDevice(root, 7, mode, device), 0);
}
TEST(AscendStorageConfig, ExplicitDirectConfiguration) {
    auto root = Config();
    root["ascend_transfer"]["mode"] = "parameter_direct";
    root["parameter_plane"] = root["data_plane"];
    root.removeMember("data_plane");
    root["parameter_plane"]["memory_registration"] = "ub";
    AscendTransferMode mode;
    AscendStorageDevice device;
    ASSERT_EQ(AscendStorageConfig::ParseMode(root, mode), 0);
    ASSERT_EQ(mode, AscendTransferMode::ParameterDirect);
    ASSERT_EQ(AscendStorageConfig::ParseDevice(root, 7, mode, device), 0);
    EXPECT_EQ(device.rdma_device, "hns_data_7");
    EXPECT_EQ(device.rdma_ip, "192.0.2.17");

    root["parameter_plane"]["devices"]["7"].removeMember("rdma_ip");
    EXPECT_NE(AscendStorageConfig::ParseDevice(root, 7, mode, device), 0);
}
TEST(AscendStorageConfig, RejectAmbiguousOrInvalidModes) {
    auto root = Config();
    AscendTransferMode mode;
    root.removeMember("ascend_transfer");
    EXPECT_NE(AscendStorageConfig::ParseMode(root, mode), 0);
    root["ascend_transfer"]["mode"] = "fallback";
    EXPECT_NE(AscendStorageConfig::ParseMode(root, mode), 0);
    root["ascend_transfer"]["mode"] = "parameter_direct";
    EXPECT_NE(AscendStorageConfig::ParseMode(root, mode), 0);
}
TEST(AscendStorageConfig, StrictSchemaTypesAndProtocol) {
    AscendTransferMode mode;
    for (auto value : {Json::Value("1"), Json::Value(true), Json::Value(2)}) {
        auto root = Config();
        root["data_plane"]["schema_version"] = value;
        EXPECT_NE(AscendStorageConfig::ParseMode(root, mode), 0);
    }
    auto root = Config();
    root["data_plane"]["strict_route"] = false;
    EXPECT_NE(AscendStorageConfig::ParseMode(root, mode), 0);
    root = Config();
    root["protocol"] = "ascend";
    EXPECT_NE(AscendStorageConfig::ParseMode(root, mode), 0);
}
TEST(AscendStorageConfig, RejectRouteConflictAndBadAddress) {
    auto root = Config();
    AscendStorageDevice device;
    root["device_name"] = "other_nic";
    EXPECT_NE(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              0);
    root["device_name"] = "hns_data_7";
    EXPECT_EQ(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              0);
    root["data_plane"]["devices"]["7"]["rdma_ip"] = "bad";
    EXPECT_NE(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              0);
}

TEST(AscendStorageConfig, RejectsInvalidConfigurationShapes) {
    AscendTransferMode mode;
    EXPECT_EQ(AscendStorageConfig::ParseMode(Json::Value("rdma"), mode),
              -EINVAL);

    auto root = Config();
    root["ascend_transfer"] = "data_staging";
    EXPECT_EQ(AscendStorageConfig::ParseMode(root, mode), -EINVAL);
    root["ascend_transfer"] = Json::Value(Json::objectValue);
    root["ascend_transfer"]["mode"] = 1;
    EXPECT_EQ(AscendStorageConfig::ParseMode(root, mode), -EINVAL);

    root = Config();
    root["data_plane"]["strict_route"] = "true";
    EXPECT_EQ(AscendStorageConfig::ParseMode(root, mode), -EINVAL);
    root["data_plane"].removeMember("strict_route");
    ASSERT_EQ(AscendStorageConfig::ParseMode(root, mode), 0);
    EXPECT_EQ(mode, AscendTransferMode::DataStaging);
    root["data_plane"]["devices"] = Json::Value(Json::arrayValue);
    EXPECT_EQ(AscendStorageConfig::ParseMode(root, mode), -EINVAL);
}

TEST(AscendStorageConfig, RequiresUbRegistrationOnParameterPlane) {
    auto root = Config();
    root["ascend_transfer"]["mode"] = "parameter_direct";
    root["parameter_plane"] = root["data_plane"];
    AscendTransferMode mode;
    EXPECT_EQ(AscendStorageConfig::ParseMode(root, mode), -EINVAL);
    root["parameter_plane"]["memory_registration"] = "host";
    EXPECT_EQ(AscendStorageConfig::ParseMode(root, mode), -EINVAL);
    root["parameter_plane"]["memory_registration"] = "ub";
    ASSERT_EQ(AscendStorageConfig::ParseMode(root, mode), 0);
    EXPECT_EQ(mode, AscendTransferMode::ParameterDirect);
}

TEST(AscendStorageConfig, ParsesExplicitIpv6Route) {
    auto root = Config();
    auto &entry = root["data_plane"]["devices"]["7"];
    entry["rdma_ip"] = "2001:db8::17";
    entry["rdma_port"] = 255;
    entry["gid_index"] = 0;

    AscendStorageDevice device;
    ASSERT_EQ(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              0);
    EXPECT_EQ(device.rdma_ip, "2001:db8::17");
    EXPECT_EQ(device.rdma_port, 255);
    EXPECT_EQ(device.gid_index, 0);
}

TEST(AscendStorageConfig, DeviceSelectionRequiresMatchingNonLegacyMode) {
    const auto root = Config();
    AscendStorageDevice device;
    EXPECT_EQ(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::ParameterDirect, device),
              -EINVAL);
    EXPECT_EQ(AscendStorageConfig::ParseDevice(
                  root, -1, AscendTransferMode::DataStaging, device),
              -EINVAL);
    EXPECT_EQ(AscendStorageConfig::ParseDevice(Json::Value(Json::objectValue), 7,
                                                AscendTransferMode::Legacy,
                                                device),
              -EINVAL);
}

TEST(AscendStorageConfig, LegacyDeviceNameMayBeEmptyButMustBeString) {
    auto root = Config();
    AscendStorageDevice device;
    root["device_name"] = 7;
    EXPECT_EQ(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              -EINVAL);
    root["device_name"] = "";
    ASSERT_EQ(AscendStorageConfig::ParseDevice(
                  root, 7, AscendTransferMode::DataStaging, device),
              0);
    EXPECT_EQ(device.rdma_device, "hns_data_7");
}

TEST(AscendStorageConfig, RejectsInvalidRouteFields) {
    const struct {
        const char *field;
        Json::Value value;
    } cases[] = {{"rdma_port", "1"},   {"rdma_port", 0},
                 {"rdma_port", 256},   {"gid_index", "0"},
                 {"gid_index", -1},    {"rdma_device", ""},
                 {"rdma_device", "a/b"}};

    for (const auto &test : cases) {
        SCOPED_TRACE(test.field);
        SCOPED_TRACE(test.value.toStyledString());
        auto root = Config();
        root["data_plane"]["devices"]["7"][test.field] = test.value;
        AscendStorageDevice device;
        device.rdma_device = "previous_device";
        EXPECT_EQ(AscendStorageConfig::ParseDevice(
                      root, 7, AscendTransferMode::DataStaging, device),
                  -EINVAL);
        EXPECT_EQ(device.rdma_device, "previous_device");
    }
}

#include "transport/rdma_transport/ascend_parameter_plane.h"
TEST(AscendMrRange, ReusesRegionForDifferentSmallRequests) {
    uintptr_t first = 0, second = 0;
    size_t a = 0, b = 0;
    ASSERT_TRUE(mooncake::AscendParameterPlane::GetMrRange(
        4096, 16384, 8192, 512, 65536, first, a));
    ASSERT_TRUE(mooncake::AscendParameterPlane::GetMrRange(
        4096, 16384, 12288, 1024, 65536, second, b));
    EXPECT_EQ(first, 4096);
    EXPECT_EQ(second, first);
    EXPECT_EQ(a, 16384);
    EXPECT_EQ(b, a);
}
TEST(AscendMrRange, SplitsLargeRegionsAndCoversBoundaryCrossingRequests) {
    uintptr_t base = 0;
    size_t length = 0;
    ASSERT_TRUE(mooncake::AscendParameterPlane::GetMrRange(
        4096, 16384, 12288, 512, 4096, base, length));
    EXPECT_EQ(base, 12288);
    EXPECT_EQ(length, 4096);
    ASSERT_TRUE(mooncake::AscendParameterPlane::GetMrRange(
        4096, 16384, 8000, 512, 4096, base, length));
    EXPECT_EQ(base, 8000);
    EXPECT_EQ(length, 512);
    EXPECT_FALSE(mooncake::AscendParameterPlane::GetMrRange(
        4096, 16384, 8000, 8192, 4096, base, length));
    EXPECT_FALSE(mooncake::AscendParameterPlane::GetMrRange(
        4096, 16384, 20480, 512, 4096, base, length));
}
