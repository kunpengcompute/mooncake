#include <gtest/gtest.h>
#include <acl/acl.h>
#include <atomic>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <thread>
#include <unistd.h>
#include <vector>
#include "ascend_mock_sysfs.h"
#include "config.h"
#include "error.h"
#include "rdma_test_peers.h"
#include "transfer_metadata.h"
#include "transport/rdma_transport/ascend_parameter_plane.h"

namespace {
std::atomic<int> ub_registers{0}, ub_unregisters{0}, mr_registers{0},
    mr_unregisters{0};
std::atomic<bool> fail_deregister{false};
bool fail_query_device = false;
uint64_t queried_max_mr_size = 4096;
bool fail_register_mr = false;
void* fail_mr_at = nullptr;
bool fail_register_ub = false;
bool fail_unregister_ub = false;
bool fail_pointer_query = false;
bool host_pointer = false;
int pointer_device = 7;
int32_t logical_device = 7;
int32_t physical_device = 17;
bool fail_logical_query = false;
bool fail_physical_query = false;
}  // namespace

extern "C" aclError aclrtGetDevice(int32_t* id) {
    *id = logical_device;
    return fail_logical_query ? static_cast<aclError>(1) : ACL_SUCCESS;
}

extern "C" aclError aclrtGetPhyDevIdByLogicDevId(int32_t logical, int32_t* id) {
    *id = physical_device;
    return fail_physical_query || logical != logical_device
               ? static_cast<aclError>(1)
               : ACL_SUCCESS;
}

extern "C" aclError aclrtPointerGetAttributes(const void*,
                                              aclrtPtrAttributes* attr) {
    if (fail_pointer_query) return static_cast<aclError>(1);
    attr->location.type = host_pointer ? ACL_MEM_LOCATION_TYPE_HOST
                                      : ACL_MEM_LOCATION_TYPE_DEVICE;
    attr->location.id = pointer_device;
    return ACL_SUCCESS;
}
extern "C" int halMemRegUbSegment(uint32_t, uint64_t, uint64_t) {
    ++ub_registers;
    return fail_register_ub ? EIO : 0;
}
extern "C" int halMemUnRegUbSegment(uint32_t, uint64_t) {
    ++ub_unregisters;
    return fail_unregister_ub ? EIO : 0;
}
extern "C" int __wrap_ibv_query_device(ibv_context*, ibv_device_attr* attr) {
    if (fail_query_device) return EIO;
    attr->max_mr_size = queried_max_mr_size;
    return 0;
}
extern "C" ibv_mr* __wrap_ibv_reg_mr(ibv_pd* pd, void* addr, size_t length,
                                     int) {
    if (fail_register_mr || addr == fail_mr_at) {
        errno = ENOMEM;
        return nullptr;
    }
    auto* mr = new ibv_mr{};
    mr->pd = pd;
    mr->addr = addr;
    mr->length = length;
    mr->lkey = ++mr_registers;
    mr->rkey = mr->lkey + 100;
    return mr;
}
extern "C" ibv_mr* __wrap_ibv_reg_mr_iova2(ibv_pd* pd, void* addr,
                                           size_t length, uint64_t,
                                           unsigned int access) {
    return __wrap_ibv_reg_mr(pd, addr, length, access);
}
extern "C" int __wrap_ibv_dereg_mr(ibv_mr* mr) {
    if (fail_deregister) return EIO;
    ++mr_unregisters;
    delete mr;
    return 0;
}

namespace mooncake {
class AscendParameterPlaneTestPeer {
   public:
    static void Enable() {
        auto& plane = AscendParameterPlane::GetInstance();
        plane.Shutdown();
        plane.initialization_attempted_ = true;
        plane.initialization_result_ = 0;
        plane.enabled_ = true;
        plane.device_.logical_device_id = 7;
        plane.device_.physical_device_id = 7;
    }
};
namespace {
#if GTEST_HAS_DEATH_TEST
void SetMockRouteConfig(const char* devices) {
    char path[] = "/tmp/mooncake-mock-route-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0 || unlink(path) != 0) std::exit(1);
    const std::string config =
        R"({"protocol":"rdma","ascend_transfer":{"mode":"parameter_direct"},)"
        R"("parameter_plane":{"schema_version":1,"network":"rdma",)"
        R"("memory_registration":"ub","devices":)" +
        std::string(devices) + "}}";
    if (write(fd, config.data(), config.size()) !=
        static_cast<ssize_t>(config.size()))
        std::exit(1);
    const auto location = "/proc/self/fd/" + std::to_string(fd);
    if (setenv("MOONCAKE_CONFIG_PATH", location.c_str(), 1) != 0) std::exit(1);
}

[[noreturn]] void CheckMockRouteInitialization(const char* devices,
                                               int expected) {
    SetMockRouteConfig(devices);
    auto& routing = AscendStorageConfig::GetInstance();
    const int result = routing.InitializeFromEnvironment();
    std::exit(result == expected && !routing.HasRoute() ? 0 : 1);
}

TEST(AscendMockRouteDeathTest, RejectsUnavailableLogicalAndPhysicalDevices) {
    EXPECT_EXIT(
        {
            fail_logical_query = true;
            CheckMockRouteInitialization("{}", -ENODEV);
        },
        testing::ExitedWithCode(0), "");
    EXPECT_EXIT(
        {
            fail_physical_query = true;
            CheckMockRouteInitialization("{}", -ENODEV);
        },
        testing::ExitedWithCode(0), "");
    EXPECT_EXIT(
        {
            physical_device = -1;
            CheckMockRouteInitialization("{}", -ENODEV);
        },
        testing::ExitedWithCode(0), "");
}

TEST(AscendMockRouteDeathTest, LooksUpPhysicalDeviceAndRejectsMissingRnic) {
    constexpr auto logical_only =
        R"({"7":{"rdma_device":"mooncake-test-nonexistent-rnic","rdma_ip":"192.0.2.17"}})";
    EXPECT_EXIT(CheckMockRouteInitialization(logical_only, -EINVAL),
                testing::ExitedWithCode(0), "");
    constexpr auto missing_rnic =
        R"({"17":{"rdma_device":"mooncake-test-nonexistent-rnic","rdma_ip":"192.0.2.17"}})";
    EXPECT_EXIT(CheckMockRouteInitialization(missing_rnic, -ENODEV),
                testing::ExitedWithCode(0), "Configured RDMA device does not exist");
}

TEST(AscendMockRouteDeathTest, ParameterPlaneCachesRoutingFailure) {
    EXPECT_EXIT(
        {
            SetMockRouteConfig("{}");
            fail_logical_query = true;
            auto& plane = AscendParameterPlane::GetInstance();
            const int first = plane.InitializeFromEnvironment();
            fail_logical_query = false;
            const int retry = plane.InitializeFromEnvironment();
            std::exit(first == -ENODEV && retry == first && !plane.IsEnabled()
                          ? 0
                          : 1);
        },
        testing::ExitedWithCode(0), "");
}

enum class RouteCandidates { SingleIpv4, ExplicitIpv6, Missing, Ambiguous,
                             TransportBind };

bool CheckSyntheticRoute(RouteCandidates scenario) {
    test_support::MockRnicTree tree;
    if (tree.root.empty() || !tree.AddGid(2, 3, "::ffff:192.0.2.17\n") ||
        !tree.AddGid(2, 4, "not-a-gid\n") ||
        !tree.AddGid(3, 3, "::ffff:192.0.2.17\n") ||
        !tree.Write("3/state", "1: DOWN\n") ||
        !tree.Write("invalid/state", "4: ACTIVE\n") ||
        !tree.Write("2/gid_attrs/ndevs/invalid", "mock-netdev\n"))
        return false;

    const bool check_transport = scenario == RouteCandidates::TransportBind;
    const bool ipv6 = scenario == RouteCandidates::ExplicitIpv6 || check_transport;
    const bool missing = scenario == RouteCandidates::Missing;
    const bool ambiguous = scenario == RouteCandidates::Ambiguous;
    if (ipv6 && !tree.AddGid(2, 7, "2001:db8::17\n")) return false;
    if (ambiguous && !tree.AddGid(2, 8, "::ffff:192.0.2.17\n")) return false;
    if (missing && !tree.Write("2/gids/3", "::ffff:192.0.2.99\n")) return false;

    const char* devices = ipv6
        ? R"({"17":{"rdma_device":"mock-rnic","rdma_ip":"2001:db8::17","rdma_port":2,"gid_index":7}})"
        : R"({"17":{"rdma_device":"mock-rnic","rdma_ip":"192.0.2.17"}})";
    SetMockRouteConfig(devices);
    test_support::RedirectAscendSysfs(tree.root.c_str());
    auto& routing = AscendStorageConfig::GetInstance();
    const int result = routing.InitializeFromEnvironment();
    if (missing || ambiguous)
        return result == (missing ? -ENOENT : -EEXIST) && !routing.HasRoute();
    const auto& device = routing.Device();
    if (result != 0 || routing.Mode() != AscendTransferMode::ParameterDirect ||
        device.logical_device_id != 7 || device.physical_device_id != 17 ||
        device.rdma_device != "mock-rnic" || device.rdma_port != 2 ||
        device.gid_index != (ipv6 ? 7 : 3) ||
        AscendParameterPlane::GetInstance().InitializeFromEnvironment() != 0 ||
        !AscendParameterPlane::GetInstance().IsEnabled())
        return false;
    if (!check_transport) return true;

    if (setenv("MC_RDMA_BIND_ADDRESS", "192.0.2.99", 1) != 0) return false;
    auto metadata = std::make_shared<TransferMetadata>(P2PHANDSHAKE);
    auto topology = std::make_shared<Topology>();
    std::string label = "127.0.0.1:12345";
    RdmaTransport transport;
    const int install = transport.install(label, metadata, topology);
    return install == ERR_DEVICE_NOT_FOUND &&
           RdmaTransportTestPeer::rdmaServerName(transport) == "[2001:db8::17]:12345";
}

TEST(AscendMockRouteDeathTest, SelectsUniqueIpv4MappedGid) {
    EXPECT_EXIT(std::exit(CheckSyntheticRoute(RouteCandidates::SingleIpv4) ? 0 : 1),
                testing::ExitedWithCode(0), "");
}

TEST(AscendMockRouteDeathTest, HonorsExplicitIpv6PortAndGid) {
    EXPECT_EXIT(std::exit(CheckSyntheticRoute(RouteCandidates::ExplicitIpv6) ? 0 : 1),
                testing::ExitedWithCode(0), "");
}

TEST(AscendMockRouteDeathTest, RdmaTransportPrefersRouteAddressOverBindOverride) {
    EXPECT_EXIT(std::exit(CheckSyntheticRoute(RouteCandidates::TransportBind) ? 0 : 1),
                testing::ExitedWithCode(0), "");
}

TEST(AscendMockRouteDeathTest, RejectsMissingAndAmbiguousGids) {
    EXPECT_EXIT(std::exit(CheckSyntheticRoute(RouteCandidates::Missing) ? 0 : 1),
                testing::ExitedWithCode(0), "");
    EXPECT_EXIT(std::exit(CheckSyntheticRoute(RouteCandidates::Ambiguous) ? 0 : 1),
                testing::ExitedWithCode(0), "");
}
#endif

class AscendRegistrationTest : public testing::Test {
   protected:
    void SetUp() override {
        AscendParameterPlaneTestPeer::Enable();
        ub_registers = ub_unregisters = mr_registers = mr_unregisters = 0;
        fail_deregister = false;
        fail_query_device = false;
        queried_max_mr_size = 4096;
        fail_register_mr = false;
        fail_mr_at = nullptr;
        fail_register_ub = false;
        fail_unregister_ub = false;
        fail_pointer_query = false;
        host_pointer = false;
        pointer_device = 7;
        pd.context = &context;
        other_pd.context = &context;
    }
    void TearDown() override {
        fail_deregister = false;
        fail_unregister_ub = false;
        AscendParameterPlane::GetInstance().Shutdown();
    }
    AscendParameterPlane& plane = AscendParameterPlane::GetInstance();
    std::array<char, 8192> memory{};
    ibv_context context{};
    ibv_pd pd{}, other_pd{};
};

class AscendRdmaTransportTest : public AscendRegistrationTest {
   protected:
    void SetUp() override {
        AscendRegistrationTest::SetUp();
        previous_mr_limit = globalConfig().max_mr_size;
        globalConfig().max_mr_size = 4096;
        auto segment = std::make_shared<TransferMetadata::SegmentDesc>();
        const std::string name = "ascend-ub-registration-test";
        segment->name = name;
        segment->protocol = "rdma";
        RdmaTransportTestPeer::bindMetadata(transport, metadata, name);
        ASSERT_EQ(metadata->addLocalSegment(LOCAL_SEGMENT_ID, name,
                                             std::move(segment)),
                  0);
    }

    void TearDown() override {
        globalConfig().max_mr_size = previous_mr_limit;
        AscendRegistrationTest::TearDown();
    }

    std::shared_ptr<TransferMetadata> metadata =
        std::make_shared<TransferMetadata>(P2PHANDSHAKE);
    RdmaTransport transport;
    uint64_t previous_mr_limit{};
};

TEST_F(AscendRegistrationTest, SharedUbReferenceAndPerPdMrCache) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    EXPECT_EQ(ub_registers, 1);
    ibv_mr *first = nullptr, *again = nullptr, *other = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &first),
              0);
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data() + 512, 512,
                                  IBV_ACCESS_LOCAL_WRITE, &again),
              0);
    ASSERT_EQ(plane.GetOrCreateMr(&other_pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &other),
              0);
    EXPECT_EQ(first, again);
    EXPECT_NE(first, other);
    EXPECT_EQ(mr_registers, 2);
    ASSERT_EQ(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_EQ(mr_unregisters, 0);
    EXPECT_TRUE(plane.Contains(memory.data(), memory.size()));
    ASSERT_EQ(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_EQ(mr_unregisters, 2);
    EXPECT_EQ(ub_unregisters, 1);
}
TEST_F(AscendRegistrationTest, FailedDeregistrationRetainsRangeForRetry) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ibv_mr* mr = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              0);
    fail_deregister = true;
    EXPECT_NE(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_TRUE(plane.Contains(memory.data(), 512));
    EXPECT_EQ(ub_unregisters, 0);
    fail_deregister = false;
    EXPECT_EQ(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_FALSE(plane.Contains(memory.data(), 512));
    EXPECT_EQ(ub_unregisters, 1);
}
TEST_F(AscendRegistrationTest, ConcurrentLookupsCreateOneMrAndInvalidateOnePd) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    std::array<ibv_mr*, 8> results{};
    std::vector<std::thread> threads;
    for (size_t i = 0; i < results.size(); ++i)
        threads.emplace_back([&, i] {
            EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                          IBV_ACCESS_LOCAL_WRITE, &results[i]),
                      0);
        });
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(mr_registers, 1);
    for (auto* mr : results) EXPECT_EQ(mr, results[0]);
    ibv_mr* other = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&other_pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &other),
              0);
    plane.InvalidatePd(&pd);
    EXPECT_EQ(mr_unregisters, 1);
    ibv_mr* again = nullptr;
    EXPECT_EQ(plane.GetOrCreateMr(&other_pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &again),
              0);
    EXPECT_EQ(other, again);
    EXPECT_EQ(mr_registers, 2);
}
TEST_F(AscendRegistrationTest, RejectsForeignDeviceAndOverlappingRanges) {
    pointer_device = 8;
    EXPECT_EQ(plane.RegisterRegion(memory.data(), memory.size()), -EXDEV);
    pointer_device = 7;
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    EXPECT_EQ(plane.RegisterRegion(memory.data() + 128, 1024), -EADDRINUSE);
    ibv_mr* mr = nullptr;
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), memory.size(),
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -E2BIG);
}

TEST_F(AscendRegistrationTest, FailedMrCreationCanBeRetried) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ibv_mr* mr = nullptr;
    fail_query_device = true;
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -EIO);
    EXPECT_EQ(mr, nullptr);

    fail_query_device = false;
    fail_register_mr = true;
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -ENOMEM);
    EXPECT_EQ(mr, nullptr);
    EXPECT_EQ(mr_registers, 0);

    fail_register_mr = false;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              0);
    EXPECT_NE(mr, nullptr);
    EXPECT_EQ(mr_registers, 1);
}

TEST_F(AscendRegistrationTest, ZeroMrLimitCanBeRetriedWithoutCachingFailure) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ibv_mr* mr = nullptr;
    queried_max_mr_size = 0;
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -EINVAL);
    EXPECT_EQ(mr, nullptr);
    EXPECT_EQ(mr_registers, 0);

    queried_max_mr_size = 2048;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              0);
    ASSERT_NE(mr, nullptr);
    EXPECT_EQ(mr->length, 2048u);
    EXPECT_EQ(mr_registers, 1);
}
TEST_F(AscendRegistrationTest, UbFailuresPreserveRegistrationStateForRetry) {
    EXPECT_EQ(plane.RegisterRegion(nullptr, memory.size()), -EINVAL);
    EXPECT_EQ(plane.RegisterRegion(memory.data(), SIZE_MAX), -EOVERFLOW);
    EXPECT_EQ(ub_registers, 0);

    fail_register_ub = true;
    EXPECT_EQ(plane.RegisterRegion(memory.data(), memory.size()), -EIO);
    EXPECT_FALSE(plane.Contains(memory.data(), 512));
    EXPECT_EQ(plane.UnregisterRegion(memory.data()), -ENOENT);

    fail_register_ub = false;
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    fail_unregister_ub = true;
    EXPECT_EQ(plane.UnregisterRegion(memory.data()), -EIO);
    EXPECT_TRUE(plane.Contains(memory.data(), 512));

    fail_unregister_ub = false;
    EXPECT_EQ(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_FALSE(plane.Contains(memory.data(), 512));
    EXPECT_EQ(ub_registers, 2);
    EXPECT_EQ(ub_unregisters, 2);
}

TEST_F(AscendRegistrationTest, FailedPdInvalidationRetainsMrUntilRetry) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ibv_mr* mr = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              0);
    fail_deregister = true;
    plane.InvalidatePd(&pd);
    EXPECT_EQ(mr_unregisters, 0);

    ibv_mr* retained = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &retained),
              0);
    EXPECT_EQ(retained, mr);
    EXPECT_EQ(mr_registers, 1);

    fail_deregister = false;
    plane.InvalidatePd(&pd);
    EXPECT_EQ(mr_unregisters, 1);
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &retained),
              0);
    EXPECT_EQ(mr_registers, 2);
}

TEST_F(AscendRegistrationTest, RejectsInvalidMrLookupsWithoutRegistering) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ibv_mr* mr = nullptr;
    EXPECT_EQ(plane.GetOrCreateMr(nullptr, memory.data(), 1,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -EINVAL);
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 1,
                                  IBV_ACCESS_LOCAL_WRITE, nullptr),
              -EINVAL);
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 0,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -EINVAL);
    EXPECT_EQ(plane.GetOrCreateMr(&pd, memory.data() + memory.size() - 1, 2,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              -ENOENT);
    EXPECT_EQ(mr, nullptr);
    EXPECT_EQ(mr_registers, 0);
}

TEST_F(AscendRegistrationTest, CrossWindowRequestRegistersEntireSpan) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    auto* address = memory.data() + 4096 - 64;
    ibv_mr *crossing = nullptr, *again = nullptr, *adjacent = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, address, 128, IBV_ACCESS_LOCAL_WRITE,
                                  &crossing),
              0);
    ASSERT_NE(crossing, nullptr);
    EXPECT_EQ(crossing->addr, address);
    EXPECT_EQ(crossing->length, 128u);
    ASSERT_EQ(plane.GetOrCreateMr(&pd, address, 128, IBV_ACCESS_LOCAL_WRITE,
                                  &again),
              0);
    EXPECT_EQ(crossing, again);
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data() + 4096, 128,
                                  IBV_ACCESS_LOCAL_WRITE, &adjacent),
              0);
    EXPECT_NE(adjacent, crossing);
    EXPECT_EQ(mr_registers, 2);
}

TEST_F(AscendRegistrationTest, RejectsHostPointersAndPointerQueryFailures) {
    int device = -1;
    EXPECT_FALSE(plane.IsDeviceMemory(nullptr, &device));
    host_pointer = true;
    EXPECT_FALSE(plane.IsDeviceMemory(memory.data(), &device));
    EXPECT_EQ(plane.RegisterRegion(memory.data(), 512), -EINVAL);
    host_pointer = false;
    fail_pointer_query = true;
    EXPECT_FALSE(plane.IsDeviceMemory(memory.data(), &device));
    EXPECT_EQ(plane.RegisterRegion(memory.data(), 512), -EINVAL);
    EXPECT_EQ(device, -1);
    EXPECT_EQ(ub_registers, 0);

    fail_pointer_query = false;
    EXPECT_TRUE(plane.IsDeviceMemory(memory.data(), nullptr));
    EXPECT_TRUE(plane.IsDeviceMemory(memory.data(), &device));
    EXPECT_EQ(device, pointer_device);
}

TEST_F(AscendRegistrationTest, ShutdownReleasesAllMrsAndDisablesRegistration) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    for (auto* domain : {&pd, &other_pd}) {
        ibv_mr* mr = nullptr;
        ASSERT_EQ(plane.GetOrCreateMr(domain, memory.data(), 512,
                                      IBV_ACCESS_LOCAL_WRITE, &mr),
                  0);
        EXPECT_NE(mr, nullptr);
    }

    plane.Shutdown();
    EXPECT_FALSE(plane.IsEnabled());
    EXPECT_FALSE(plane.Contains(memory.data(), 512));
    EXPECT_EQ(mr_unregisters, 2);
    EXPECT_EQ(ub_unregisters, 1);
    EXPECT_EQ(plane.RegisterRegion(memory.data(), 512), -ENOTSUP);
    plane.Shutdown();
    EXPECT_EQ(mr_unregisters, 2);
    EXPECT_EQ(ub_unregisters, 1);
}

TEST_F(AscendRegistrationTest, RdmaContextBorrowsUbMrAndReportsCreationFailure) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    RdmaTransport transport;
    RdmaTransportTestPeer::bindMetadata(
        transport, std::make_shared<TransferMetadata>(P2PHANDSHAKE),
        "ascend-mr-test");
    RdmaContext rdma(transport, "mock-rdma");
    RdmaContextTestPeer::bindProtectionDomain(rdma, &pd);
    DmabufExport export_info{};

    fail_register_mr = true;
    EXPECT_EQ(rdma.registerMemoryRegion(memory.data(), 512,
                                         IBV_ACCESS_LOCAL_WRITE, export_info),
              ERR_CONTEXT);
    EXPECT_FALSE(RdmaContextTestPeer::hasMemoryRegion(rdma, memory.data()));

    fail_register_mr = false;
    ASSERT_EQ(rdma.registerMemoryRegion(memory.data(), 512,
                                         IBV_ACCESS_LOCAL_WRITE, export_info),
              0);
    ibv_mr* mr = nullptr;
    ASSERT_EQ(plane.GetOrCreateMr(&pd, memory.data(), 512,
                                  IBV_ACCESS_LOCAL_WRITE, &mr),
              0);
    ASSERT_NE(mr, nullptr);
    EXPECT_EQ(rdma.rkey(memory.data()), mr->rkey);
    EXPECT_EQ(mr_registers, 1);

    ASSERT_EQ(rdma.unregisterMemoryRegion(memory.data()), 0);
    EXPECT_FALSE(RdmaContextTestPeer::hasMemoryRegion(rdma, memory.data()));
    EXPECT_EQ(mr_unregisters, 0);
    ASSERT_EQ(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_EQ(mr_unregisters, 1);
}

TEST_F(AscendRdmaTransportTest, RetriesUbCleanupAfterMetadataRemoval) {
    fail_register_ub = true;
    EXPECT_EQ(transport.registerLocalMemory(memory.data(), 512, "cpu", true,
                                            false),
              ERR_CONTEXT);
    EXPECT_FALSE(plane.Contains(memory.data(), 512));

    fail_register_ub = false;
    ASSERT_EQ(transport.registerLocalMemory(memory.data(), 512, "cpu", true,
                                            false),
              0);
    ASSERT_TRUE(plane.Contains(memory.data(), 512));
    const auto local = metadata->getSegmentDescByID(LOCAL_SEGMENT_ID);
    ASSERT_NE(local, nullptr);
    ASSERT_EQ(local->buffers.size(), 1u);
    EXPECT_EQ(local->buffers.front().name, "npu:7");
    fail_unregister_ub = true;
    EXPECT_EQ(transport.unregisterLocalMemory(memory.data(), false), -EIO);
    EXPECT_TRUE(plane.Contains(memory.data(), 512));

    fail_unregister_ub = false;
    EXPECT_EQ(transport.unregisterLocalMemory(memory.data(), false), 0);
    EXPECT_FALSE(plane.Contains(memory.data(), 512));
    EXPECT_EQ(ub_unregisters, 2);
    EXPECT_EQ(transport.unregisterLocalMemory(memory.data(), false),
              ERR_ADDRESS_NOT_REGISTERED);
    EXPECT_EQ(ub_unregisters, 2);
}

TEST_F(AscendRdmaTransportTest, RollsBackUbRegistrationWhenSecondChunkFails) {
    auto rdma = std::make_shared<RdmaContext>(transport, "mock-rdma");
    RdmaContextTestPeer::bindProtectionDomain(*rdma, &pd);
    RdmaTransportTestPeer::addContext(transport, rdma);
    fail_mr_at = memory.data() + 4096;

    EXPECT_NE(transport.registerLocalMemory(memory.data(), memory.size(), "cpu",
                                            true, false),
              0);
    EXPECT_FALSE(plane.Contains(memory.data(), 512));
    EXPECT_FALSE(RdmaContextTestPeer::hasMemoryRegion(*rdma, memory.data()));
    EXPECT_TRUE(metadata->getSegmentDescByID(LOCAL_SEGMENT_ID)->buffers.empty());
    EXPECT_EQ(ub_registers, 1);
    EXPECT_EQ(ub_unregisters, 1);
    EXPECT_EQ(mr_registers, 1);
    EXPECT_EQ(mr_unregisters, 1);

    fail_mr_at = nullptr;
    ASSERT_EQ(transport.registerLocalMemory(memory.data(), memory.size(), "cpu",
                                            true, false),
              0);
    EXPECT_EQ(transport.unregisterLocalMemory(memory.data(), false), 0);
    EXPECT_EQ(mr_registers, 3);
    EXPECT_EQ(mr_unregisters, 3);
    EXPECT_EQ(ub_unregisters, 2);
}

TEST_F(AscendRdmaTransportTest, ChunkedUbCleanupKeepsRegistrationUntilRetry) {
    auto rdma = std::make_shared<RdmaContext>(transport, "mock-rdma");
    RdmaContextTestPeer::bindProtectionDomain(*rdma, &pd);
    RdmaTransportTestPeer::addContext(transport, rdma);

    ASSERT_EQ(transport.registerLocalMemory(memory.data(), memory.size(), "cpu",
                                            true, false),
              0);
    const auto local = metadata->getSegmentDescByID(LOCAL_SEGMENT_ID);
    ASSERT_NE(local, nullptr);
    ASSERT_EQ(local->buffers.size(), 2u);
    EXPECT_EQ(ub_registers, 1);
    EXPECT_EQ(mr_registers, 2);

    fail_unregister_ub = true;
    EXPECT_EQ(transport.unregisterLocalMemory(memory.data(), false), -EIO);
    EXPECT_TRUE(plane.Contains(memory.data(), memory.size()));
    EXPECT_FALSE(RdmaContextTestPeer::hasMemoryRegion(*rdma, memory.data()));
    EXPECT_EQ(mr_unregisters, 2);
    fail_unregister_ub = false;
    ASSERT_EQ(transport.unregisterLocalMemory(memory.data(), false), 0);
    EXPECT_FALSE(plane.Contains(memory.data(), memory.size()));
    EXPECT_EQ(ub_unregisters, 2);
    EXPECT_EQ(mr_unregisters, 2);
}

TEST_F(AscendRdmaTransportTest, UnregisterDoesNotReleaseOtherUbOwner) {
    ASSERT_EQ(plane.RegisterRegion(memory.data(), memory.size()), 0);
    ASSERT_EQ(transport.registerLocalMemory(memory.data(), memory.size(), "cpu",
                                            true, false),
              0);
    EXPECT_EQ(ub_registers, 1);
    ASSERT_EQ(transport.unregisterLocalMemory(memory.data(), false), 0);
    EXPECT_TRUE(plane.Contains(memory.data(), memory.size()));
    EXPECT_EQ(ub_unregisters, 0);

    ASSERT_EQ(plane.UnregisterRegion(memory.data()), 0);
    EXPECT_FALSE(plane.Contains(memory.data(), memory.size()));
    EXPECT_EQ(ub_unregisters, 1);
}
}  // namespace
}  // namespace mooncake
