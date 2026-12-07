#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace mooncake::test_support {

void RedirectAscendSysfs(const char* root);

class MockRnicTree {
   public:
    MockRnicTree() {
        char location[] = "/tmp/mooncake-sysfs-XXXXXX";
        if (auto* directory = mkdtemp(location)) root = directory;
    }

    ~MockRnicTree() {
        RedirectAscendSysfs(nullptr);
        if (!root.empty()) {
            std::error_code error;
            std::filesystem::remove_all(root, error);
        }
    }

    bool Write(const std::string& path, const std::string& value) const {
        const auto file = std::filesystem::path(root) / "mock-rnic" / "ports" /
                          path;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream output(file);
        output << value;
        output.close();
        return output.good();
    }

    bool AddGid(int port, int index, const char* address) const {
        const auto prefix = std::to_string(port) + '/';
        const auto gid = std::to_string(index);
        return Write(prefix + "state", "4: ACTIVE \t\n") &&
               Write(prefix + "gid_attrs/ndevs/" + gid, "mock-netdev\r\n") &&
               Write(prefix + "gids/" + gid, address);
    }

    std::string root;
};

}  // namespace mooncake::test_support
