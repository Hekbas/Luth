project "Luthien"
   kind "StaticLib"
   language "C++"
   cppdialect "C++20"

   targetdir ("%{wks.location}/bin/" .. outputdir .. "/%{prj.name}")
	objdir ("%{wks.location}/bin-int/" .. outputdir .. "/%{prj.name}")

   pchheader "lepch.h"
   pchsource "source/lepch.cpp"

   buildoptions { "/utf-8" }

   defines
   {
      "GLFW_INCLUDE_NONE",
      "FMT_HEADER_ONLY=1",
      "IMGUI_ENABLE_TEST_ENGINE"
   }

   files
   {
      "source/**.h",
      "source/**.cpp",
   }

   includedirs
   {
      "source",
      "%{wks.location}/luth/source",
      "%{wks.location}/luth/extern/source",
      "%{wks.location}/luth/extern/config-headers",
      IncludeDir["assimp"],
      IncludeDir["glfw"],
      IncludeDir["glm"],
      IncludeDir["imgui"],
      IncludeDir["imguizmo"],
      IncludeDir["spdlog"],
      IncludeDir["tracy"],
      IncludeDir["vulkan"],
      IncludeDir["spirv_cross"]
   }

   libdirs
   {
      "%{wks.location}/luth/extern/source/vulkan/lib",
   }

   local vulkanSDK = os.getenv("VULKAN_SDK")
   if vulkanSDK then
      libdirs { vulkanSDK .. "/Lib" }
   end

   links
   {
      "Luth",
      "imgui",
      "ImGuizmo"
   }

   filter "configurations:Debug"
      defines { "LUTH_BUILD_DEBUG", "TRACY_ENABLE", "TRACY_FIBERS", "TRACY_ON_DEMAND", "TRACY_ONLY_LOCALHOST" }
      runtime "Debug"
      symbols "on"

   filter "configurations:Release"
      defines { "LUTH_BUILD_RELEASE", "TRACY_ENABLE", "TRACY_FIBERS", "TRACY_ON_DEMAND", "TRACY_ONLY_LOCALHOST" }
      runtime "Release"
      optimize "on"

   filter "configurations:Dist"
      defines { "LUTH_BUILD_DIST" }
      runtime "Release"
      optimize "on"

   -- DebugASan: as in luth/premake5.lua (Release CRT, no Tracy).
   filter "configurations:DebugASan"
      defines { "LUTH_BUILD_DEBUG" }
      runtime "Release"
      symbols "on"
      editandcontinue "Off"
      buildoptions { "/fsanitize=address" }

   filter {}
