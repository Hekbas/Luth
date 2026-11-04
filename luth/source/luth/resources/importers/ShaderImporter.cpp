#include "luthpch.h"
#include "ShaderImporter.h"
#include "luth/renderer/shader/ShaderCompiler.h"
#include "luth/resources/AssetSerializer.h"
#include "luth/resources/FileSystem.h"

#include <slang/slang-tag-version.h>

namespace Luth
{
    u32 ShaderImporter::Version() const
    {
        constexpr u32 k_Output = 1;   // bump when the compile options or the artifact change
        u32 hash = 2166136261u ^ k_Output;
        for (const char* c = SLANG_TAG_VERSION; *c; ++c) hash = (hash ^ static_cast<u8>(*c)) * 16777619u;
        return hash;
    }

    bool ShaderImporter::Import(const std::filesystem::path& source, const std::filesystem::path& destination)
    {
        if (!fs::exists(source))
        {
            LH_LOG(Shaders, error, "ShaderImporter: source not found: {0}", source.string());
            return false;
        }

        // An engine artifact outlives the open project, so that project's modules must not be compiled into it.
        const std::string engineAssets = FileSystem::EngineAssetsPath().generic_string();
        const bool engineSource = source.lexically_normal().generic_string().starts_with(engineAssets);
        ShaderCompiler::StagedSpirv compiled = ShaderCompiler::CompileStaged(source, /*projectModules*/ !engineSource);
        if (compiled.spirv.empty() || compiled.stage == ShaderStage::Unknown)
        {
            // A real compile error is already logged by the compiler; a .slang module with no single 'main'
            // entry (e.g. a multi-stage probe) isn't a single-stage asset. Nothing to serialize.
            LH_LOG(Shaders, trace, "ShaderImporter: no single-stage SPIR-V for '{0}' - skipped", source.string());
            return false;
        }

        ShaderAssetData data;
        data.Stage = compiled.stage;
        data.SpirV = std::move(compiled.spirv);
        data.SourcePath = source.string();

        return AssetSerializer::SerializeShader(destination, data);
    }
}
