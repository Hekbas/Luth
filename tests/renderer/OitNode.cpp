// The OIT node pool is sized in C++ and addressed in Slang: a smaller C++ node lets the store write past the pool.

#include <doctest/doctest.h>

#include "luth/renderer/subsystems/TransparencySubsystem.h"

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace Luth;

TEST_CASE("OitNode: the C++ pool and oit_common.slang agree on the node size [renderer]")
{
    const fs::path common = fs::path(__FILE__).parent_path().parent_path().parent_path()
                          / "luth" / "assets" / "shaders" / "common" / "oit_common.slang";
    std::ifstream f(common, std::ios::binary);
    REQUIRE(f.good());
    std::stringstream ss; ss << f.rdbuf();
    const std::string src = ss.str();
    std::smatch m;
    REQUIRE(std::regex_search(src, m, std::regex(R"(OIT_NODE_BYTES\s*=\s*(\d+)u)")));
    CHECK(std::stoull(m[1].str()) == k_OitNodeBytes);
}
