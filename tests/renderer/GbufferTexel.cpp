// Every half-resolution pass must read the same full-resolution G-buffer texel (common/gbuffer_texel.slang). A pass that
// maps the pixel in floats instead picks the texel by a rounding the driver may change mid-run, which blows up ReSTIR.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace
{
    fs::path ShaderDir() { return fs::path(__FILE__).parent_path().parent_path().parent_path() / "luth" / "assets" / "shaders"; }

    std::string ReadText(const fs::path& p)
    {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss; ss << f.rdbuf();
        return ss.str();
    }
}

TEST_CASE("Shaders: half-resolution passes map to the G-buffer in integers [renderer]")
{
    REQUIRE(fs::exists(ShaderDir()));
    // int2(uv * float2(full)), int2((... / size) * float2(full)): an integer texel taken from a float product of extents.
    const std::regex floatMapping(R"(int2\([^;]*\*\s*float2\((full|pc\.fullW)[^;]*;)");
    unsigned users = 0;
    for (const auto& e : fs::recursive_directory_iterator(ShaderDir()))
    {
        if (e.path().extension() != ".slang") continue;
        const std::string src = ReadText(e.path());
        CHECK_MESSAGE(!std::regex_search(src, floatMapping), e.path().filename().string() << " maps a G-buffer texel in floats");
        if (src.find("gbufferScale") == std::string::npos) continue;
        ++users;
        CHECK_MESSAGE(src.find("GbufferTexel(") != std::string::npos, e.path().filename().string() << " does not use GbufferTexel");
    }
    CHECK(users >= 13);
}
