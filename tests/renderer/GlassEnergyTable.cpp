// The glass energy table is sized in C++ and addressed in Slang: a mismatch samples between the wrong texels and
// shifts every rough glass surface by a few percent without an error.

#include <doctest/doctest.h>

#include "luth/renderer/lighting/IBLPrecompute.h"

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace Luth;

TEST_CASE("GlassEnergyTable: the C++ image and ggx.slang agree on its size [renderer]")
{
    const fs::path ggx = fs::path(__FILE__).parent_path().parent_path().parent_path()
                       / "luth" / "assets" / "shaders" / "common" / "ggx.slang";
    std::ifstream f(ggx, std::ios::binary);
    REQUIRE(f.good());
    std::stringstream ss; ss << f.rdbuf();
    const std::string src = ss.str();
    std::smatch m;
    REQUIRE(std::regex_search(src, m, std::regex(R"(k_GlassEnergySize\s*=\s*(\d+)u)")));
    CHECK(static_cast<u32>(std::stoul(m[1].str())) == k_GlassEnergySize);
}
