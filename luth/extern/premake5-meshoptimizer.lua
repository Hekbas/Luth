project "meshoptimizer"
   kind "StaticLib"
   language "C++"
   cppdialect "C++20"

   targetdir ("%{wks.location}/bin/" .. outputdir .. "/%{prj.name}")
   objdir ("%{wks.location}/bin-int/" .. outputdir .. "/%{prj.name}")

   -- zeux/meshoptimizer release 1.3 (MIT), src/ only: the import-time geometry cook (vertex cache/fetch order, LOD
   -- simplification). Demo, tools, JS and gltfpack are not vendored.
   files
   {
      "source/meshoptimizer/*.h",
      "source/meshoptimizer/*.cpp"
   }

   includedirs
   {
      "source/meshoptimizer"
   }

   filter "configurations:Debug"
      runtime "Debug"
      symbols "on"
      -- Import-tool code, never single-stepped; an unoptimized simplifier makes a cold Bistro import crawl.
      optimize "Speed"

   filter "configurations:Release"
      runtime "Release"
      optimize "on"

   filter "configurations:Dist"
      runtime "Release"
      optimize "on"

   filter "configurations:DebugASan"
      runtime "Release"
      symbols "on"
      optimize "Speed"
