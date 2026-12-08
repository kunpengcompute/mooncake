#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {
// Only mock RDMA sysfs lookups on the thread running an isolated route test.
// All other paths and interface lookups keep their normal libc behavior.
thread_local const char* mock_root = nullptr;
thread_local char netdev[] = "mock-netdev";
thread_local sockaddr_in ipv4{};
thread_local sockaddr_in6 ipv6{};
thread_local ifaddrs addresses[3]{};

const char* Redirect(const char* path, std::string& redirected) {
    constexpr std::string_view sysfs = "/sys/class/infiniband/";
    if (!mock_root || !path || !std::string_view(path).starts_with(sysfs))
        return path;
    redirected = mock_root;
    redirected += '/';
    redirected += path + sysfs.size();
    return redirected.c_str();
}

template <typename Function>
Function SystemFunction(const char* name) {
    auto function = reinterpret_cast<Function>(dlsym(RTLD_NEXT, name));
    if (!function) std::abort();
    return function;
}
}  // namespace

namespace mooncake::test_support {
void RedirectAscendSysfs(const char* root) { mock_root = root; }
}  // namespace mooncake::test_support

extern "C" int getifaddrs(ifaddrs** result) noexcept {
    if (!mock_root) {
        static auto real = SystemFunction<decltype(&getifaddrs)>("getifaddrs");
        return real(result);
    }
    ipv4.sin_family = AF_INET;
    ipv6.sin6_family = AF_INET6;
    inet_pton(AF_INET, "192.0.2.17", &ipv4.sin_addr);
    inet_pton(AF_INET6, "2001:db8::17", &ipv6.sin6_addr);
    addresses[0].ifa_next = &addresses[1];
    addresses[1].ifa_next = &addresses[2];
    addresses[1].ifa_name = netdev;
    addresses[1].ifa_addr = reinterpret_cast<sockaddr*>(&ipv4);
    addresses[2].ifa_name = netdev;
    addresses[2].ifa_addr = reinterpret_cast<sockaddr*>(&ipv6);
    *result = addresses;
    return 0;
}

extern "C" void freeifaddrs(ifaddrs* result) noexcept {
    if (result == addresses) return;
    static auto real = SystemFunction<decltype(&freeifaddrs)>("freeifaddrs");
    real(result);
}

extern "C" DIR* opendir(const char* path) {
    static auto real = SystemFunction<decltype(&opendir)>("opendir");
    std::string redirected;
    return real(Redirect(path, redirected));
}

extern "C" int stat(const char* path, struct stat* info) noexcept {
    static auto real = SystemFunction<decltype(&stat)>("stat");
    std::string redirected;
    return real(Redirect(path, redirected), info);
}

#if defined(__GLIBC__)
extern "C" int stat64(const char* path, struct stat64* info) noexcept {
    static auto real = SystemFunction<decltype(&stat64)>("stat64");
    std::string redirected;
    return real(Redirect(path, redirected), info);
}

extern "C" int __xstat(int version, const char* path,
                       struct stat* info) noexcept {
    using Function = int (*)(int, const char*, struct stat*);
    static auto real = SystemFunction<Function>("__xstat");
    std::string redirected;
    return real(version, Redirect(path, redirected), info);
}
extern "C" int __xstat64(int version, const char* path,
                         struct stat64* info) noexcept {
    using Function = int (*)(int, const char*, struct stat64*);
    static auto real = SystemFunction<Function>("__xstat64");
    std::string redirected;
    return real(version, Redirect(path, redirected), info);
}
#endif

extern "C" FILE* fopen(const char* path, const char* mode) {
    static auto real = SystemFunction<decltype(&fopen)>("fopen");
    std::string redirected;
    return real(Redirect(path, redirected), mode);
}

#if defined(__GLIBC__)
extern "C" FILE* fopen64(const char* path, const char* mode) {
    static auto real = SystemFunction<decltype(&fopen64)>("fopen64");
    std::string redirected;
    return real(Redirect(path, redirected), mode);
}
#endif
