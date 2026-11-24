// Slang writes through failed allocations, so a compile on a machine that is out of commit memory must be refused
// before it starts. Cooking on every background worker at once must work too: each compile owns its session.

#include <doctest/doctest.h>

#include "luth/renderer/shader/SlangCompiler.h"
#include "support/JobSystemFixture.h"

#include <atomic>
#include <filesystem>
#include <fstream>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Psapi.h>

using namespace Luth;
namespace fs = std::filesystem;

namespace
{
    struct ShaderFixture
    {
        fs::path Root   = fs::temp_directory_path() / "luth_slang_compiler_test";
        fs::path Shader = Root / "fill.slang";

        ShaderFixture()
        {
            fs::remove_all(Root);
            fs::create_directories(Root);
            std::ofstream(Shader, std::ios::binary)
                << "RWStructuredBuffer<uint> o;\n"
                   "[shader(\"compute\")] [numthreads(1, 1, 1)]\n"
                   "void main(uint3 id : SV_DispatchThreadID) { o[id.x] = id.x; }\n";
        }
        ~ShaderFixture() { fs::remove_all(Root); }
    };

    // Caps what this process may commit. A process cannot leave a job, so the destructor lifts the limit instead.
    struct CommitCap
    {
        HANDLE Job = CreateJobObjectW(nullptr, nullptr);
        bool   Ok  = false;

        explicit CommitCap(size_t headroom)
        {
            PROCESS_MEMORY_COUNTERS_EX used{};
            K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&used), sizeof(used));
            Ok = Set(JOB_OBJECT_LIMIT_PROCESS_MEMORY, used.PrivateUsage + headroom) &&
                 AssignProcessToJobObject(Job, GetCurrentProcess());
        }
        ~CommitCap()
        {
            Set(0, 0);
            CloseHandle(Job);
        }

        bool Set(DWORD flags, size_t bytes)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
            info.BasicLimitInformation.LimitFlags = flags;
            info.ProcessMemoryLimit = bytes;
            return SetInformationJobObject(Job, JobObjectExtendedLimitInformation, &info, sizeof(info));
        }
    };
}

TEST_CASE("SlangCompiler: a compile without commit memory fails instead of crashing [smoke]")
{
    ShaderFixture fx;
    {
        CommitCap cap(48ull << 20);
        REQUIRE(cap.Ok);
        CHECK(SlangCompiler::CompileReflectStage(fx.Shader).spirv.empty());
        CHECK(SlangCompiler::Compile(fx.Shader).empty());
        CHECK_FALSE(SlangCompiler::Available());
    }
    CHECK_FALSE(SlangCompiler::CompileReflectStage(fx.Shader).spirv.empty());
}

TEST_CASE("SlangCompiler: every background worker compiles at once [smoke]")
{
    ShaderFixture fx;
    LuthTests::JobSystemFixture jobs;

    struct Shared { fs::path Shader; std::atomic<u32> Compiled{ 0 }; } shared{ fx.Shader };
    constexpr u32 k_Compiles = 64;
    JobSystem::Counter done{ 0 };
    for (u32 i = 0; i < k_Compiles; ++i)
        JobSystem::Execute([](JobSystem::JobArgs args)
        {
            auto* s = static_cast<Shared*>(args.data);
            if (SlangCompiler::CompileReflectStage(s->Shader).stage == ShaderStage::Compute) ++s->Compiled;
        }, &shared, &done, "SlangCompile", JobSystem::Priority::Low);
    JobSystem::WaitForCounter(&done);
    CHECK(shared.Compiled == k_Compiles);
}
