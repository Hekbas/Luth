// Every half-resolution pass must read the same full-resolution G-buffer texel (common/gbuffer_texel.slang). A pass that
// maps the pixel in floats instead picks the texel by a rounding the driver may change mid-run, which blows up ReSTIR.

#include <doctest/doctest.h>

#include "luth/core/types/LuthTypes.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using namespace Luth;

namespace
{
    fs::path ShaderDir() { return fs::path(__FILE__).parent_path().parent_path().parent_path() / "luth" / "assets" / "shaders"; }

    // Source without line comments, so a comment can name the forbidden form.
    std::string ReadCode(const fs::path& p)
    {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss; ss << f.rdbuf();
        return std::regex_replace(ss.str(), std::regex("//[^\n]*"), "");
    }

    // The balanced argument list that opens at `open` (the index of its parenthesis).
    std::string Balanced(const std::string& s, size_t open)
    {
        i32 depth = 0;
        for (size_t i = open; i < s.size(); ++i)
        {
            if (s[i] == '(') ++depth;
            else if (s[i] == ')' && --depth == 0) return s.substr(open + 1, i - open - 1);
        }
        return {};
    }

    std::set<std::string> Captures(const std::string& s, const std::regex& re)
    {
        std::set<std::string> out;
        for (std::sregex_iterator it(s.begin(), s.end(), re), end; it != end; ++it) out.insert((*it)[1].str());
        return out;
    }

    bool MentionsAny(const std::string& expr, const std::set<std::string>& names)
    {
        for (const std::string& n : names)
            if (std::regex_search(expr, std::regex("\\b" + n + "\\b"))) return true;
        return false;
    }

    // Integer casts of a float product with a full-resolution extent, whatever the extent is called.
    std::string FloatMapping(const std::string& src)
    {
        std::set<std::string> extents = Captures(src, std::regex(R"((?:u?int2|float2)\s+(\w+)\s*=[^;]*\b(?:viewportSize|fullW)\b[^;]*;)"));
        extents.insert({ "viewportSize", "fullW", "fullH" });
        const std::regex cast(R"(\bu?int2?\s*\()");
        for (std::sregex_iterator it(src.begin(), src.end(), cast), end; it != end; ++it)
        {
            const std::string arg = Balanced(src, size_t(it->position()) + it->length() - 1);
            const size_t mul = arg.find('*');
            if (mul == std::string::npos) continue;
            for (size_t m = mul; m != std::string::npos; m = arg.find('*', m + 1))
            {
                const std::string rhs = arg.substr(m + 1, std::min(arg.find_first_of("*/+-,", m + 1), arg.size()) - m - 1);
                if (MentionsAny(rhs, extents)) return arg;
            }
            if (MentionsAny(arg.substr(0, mul), extents) && arg.substr(0, mul).find('/') == std::string::npos) return arg;
        }
        return {};
    }

    // A G-buffer guide loaded at a coordinate that did not come from GbufferTexel (directly or through a wrapper).
    std::string UnmappedLoad(const std::string& src)
    {
        std::set<std::string> mappers = Captures(src, std::regex(R"(int2\s+(\w+)\s*\([^)]*\)\s*\{[^}]*\bGbufferTexel\s*\()"));
        mappers.insert("GbufferTexel");
        std::set<std::string> mapped = mappers;
        for (const std::string& m : mappers)
            for (const std::string& v : Captures(src, std::regex(R"(int2\s+(\w+)\s*=\s*)" + m + R"(\s*\()"))) mapped.insert(v);

        const std::regex load(R"(\bu_\w*(?:Depth|Normal|Motion|Rough|Roughness|F0|MatId)\s*\.\s*(?:Load|SampleLevel|Sample)\s*\()");
        for (std::sregex_iterator it(src.begin(), src.end(), load), end; it != end; ++it)
        {
            const std::string arg = Balanced(src, size_t(it->position()) + it->length() - 1);
            if (!MentionsAny(arg, mapped)) return it->str() + arg + ")";
        }
        return {};
    }
}

TEST_CASE("GbufferTexel: equals floor((p + 0.5) * full / working) for every extent [renderer]")
{
    // The mirror below is only worth checking while the shader still says the same.
    REQUIRE(ReadCode(ShaderDir() / "common" / "gbuffer_texel.slang")
                .find("clamp(p * scale + (scale >> 1), int2(0), full - int2(1))") != std::string::npos);
    auto texel = [](i32 p, i32 scale, i32 full) { return std::clamp(p * scale + (scale >> 1), 0, full - 1); };

    i32 bad = 0;
    for (i32 full = 2; full <= 4096; ++full)
    {
        const i32 half = std::max(full / 2, 1);   // ViewResources: odd extents round down
        for (i32 p = 0; p < half; ++p)
            bad += texel(p, 2, full) != std::min(((2 * p + 1) * full) / (2 * half), full - 1);
        for (i32 p : { 0, full / 2, full - 1 }) bad += texel(p, 1, full) != p;
    }
    CHECK(bad == 0);
}

TEST_CASE("Shaders: working-resolution passes read the G-buffer through GbufferTexel [renderer]")
{
    // The scan has to catch what it claims to catch.
    CHECK(!FloatMapping("int2 a = int2(uv * ubo.viewportSize);").empty());
    CHECK(!FloatMapping("int2 a = clamp(int2(uv * float2(full)), x, y); int2 full = int2(ubo.viewportSize);").empty());
    CHECK(!FloatMapping("float2 dims = ubo.viewportSize; int2 a = int2(dims * uv);").empty());
    CHECK(!FloatMapping("int2 a = int2(((float2(h) + 0.5) / float2(pc.halfW, pc.halfH)) * float2(pc.fullW, pc.fullH));").empty());
    CHECK(FloatMapping("int2 a = int2((float2(px) + 0.5) / pc.viewportSize * pc.reservoirSize);").empty());
    const std::string wrapper = "int2 G(int2 p) { return GbufferTexel(p, 2, f); } ";
    CHECK(UnmappedLoad(wrapper + "float d = u_Depth.Load(int3(G(pixel), 0)).r; int2 gp = G(q); u_SlimNormal.Load(int3(gp, 0));").empty());
    CHECK(!UnmappedLoad(wrapper + "float d = u_Depth.Load(int3(G(pixel), 0)).r; float r = u_SlimRoughness.Load(int3(pixel, 0)).r;").empty());

    REQUIRE(fs::exists(ShaderDir()));
    u32 users = 0;
    for (const auto& e : fs::recursive_directory_iterator(ShaderDir()))
    {
        if (e.path().extension() != ".slang") continue;
        const std::string src = ReadCode(e.path());
        const std::string name = e.path().filename().string();
        const std::string mapping = FloatMapping(src);
        CHECK_MESSAGE(mapping.empty(), name << " maps a G-buffer texel in floats: " << mapping);
        if (src.find("gbufferScale") == std::string::npos) continue;   // a pass that can run below full resolution
        ++users;
        const std::string load = UnmappedLoad(src);
        CHECK_MESSAGE(load.empty(), name << " reads the G-buffer at an unmapped texel: " << load);
    }
    CHECK(users >= 13);
}

TEST_CASE("Shaders: ReSTIR DI merges weigh every sample with a recomputed target [renderer]")
{
    // A targetPdf stored by an earlier pass divides by a target recomputed here: any difference compounds in W. The
    // merge passes may not read the stored value at all, so no alias can carry it into a weight.
    const std::regex stored(R"(\.\s*targetPdf\b(?!\s*=[^=]))");
    CHECK(std::regex_search(std::string("ReservoirMergeSel(c, r.lightIndex, r.uvPacked, r.targetPdf, r.W, r.M, x);"), stored));
    CHECK(std::regex_search(std::string("float t = r.targetPdf;"), stored));
    CHECK(!std::regex_search(std::string("r.targetPdf = 0.0; float targetPdfAtCurr = canonTgt;"), stored));

    u32 merges = 0;
    for (const char* name : { "restir_temporal.slang", "restir_spatial.slang" })
    {
        const std::string src = ReadCode(ShaderDir() / name);
        const std::regex call(R"(\bReservoirMerge(?:Sel)?\s*\()");
        merges += u32(std::distance(std::sregex_iterator(src.begin(), src.end(), call), std::sregex_iterator()));
        CHECK_MESSAGE(!std::regex_search(src, stored), name << " reads a stored targetPdf");
        CHECK_MESSAGE(src.find("RestirBoundedW(") != std::string::npos, name << " finalizes W without the bound");
    }
    CHECK(merges == 4);
}
