set_xmakever("3.0.0")

set_config("commonlib_xbyak", true)

-- CommonLibF4 owns the plugin, install, and package rules.
includes("extern/CommonLibF4")

local plugin_name = "CommonwealthShaders"
local plugin_version = "1.0.0"
local plugin_version_major, plugin_version_minor, plugin_version_patch =
    plugin_version:match("^(%d+)%.(%d+)%.(%d+)$")

-- Every features/<Name>/src directory is a feature.
local features = {}
for _, directory in ipairs(os.dirs(path.join(os.scriptdir(), "features", "*", "src"))) do
    table.insert(features, path.basename(path.directory(directory)))
end
table.sort(features)

-- Tests enumerate contributions via each feature's ShaderDefines.h.
local generated_defines = path.join("build", ".gens", "TestFeatureShaderDefines")

target("TestFeatureShaderDefines", function()
    set_kind("phony")
    set_default(false)
    set_policy("build.fence", true)

    on_prepare(function()
        local lines = { "#pragma once" }
        for _, feature in ipairs(features) do
            if os.isfile(path.join("features", feature, "src", "ShaderDefines.h")) then
                table.insert(lines, '#include "../../../features/' .. feature .. '/src/ShaderDefines.h"')
            end
        end
        local content = table.concat(lines, "\n") .. "\n"
        local output = path.join(generated_defines, "FeatureShaderDefines.h")
        if not os.isfile(output) or io.readfile(output) ~= content then
            os.mkdir(path.directory(output))
            io.writefile(output, content)
        end
    end)
end)

set_project(plugin_name)
set_version(plugin_version)
set_license("GPL-3.0-or-later")
-- MSVC's C++23 mode exposes a broken branch in the pinned Streamline headers.
set_languages("c++latest")
set_toolchains("msvc")
set_arch("x64")
set_warnings("allextra", "error")
set_encodings("utf-8")
set_runtimes("MD")
add_cxxflags(
    "/EHsc",
    "/permissive-",
    "/Zc:__cplusplus",
    "/Zc:preprocessor",
    "/arch:AVX",
    { force = true }
)
add_ldflags("/WX", { force = true })

add_rules("mode.release", "mode.releasedbg")
add_rules("plugin.vsxmake.autoupdate")

option("tracy", function()
    set_default(false)
    set_description("Enable Tracy profiler instrumentation")
end)

option("nvperf_sdk", function()
    set_default("")
    set_showmenu(true)
    set_description("Nsight Perf SDK folder holding include/nvperf_host.h; empty disables the GPU counter profiler")
end)

option("release_identity", function()
    set_default("")
    set_showmenu(true)
    set_description("Release tag embedded in the build and package filename")
end)

task("release-info", function()
    set_category("plugin")
    on_run("xmake.release_info")
    set_menu {
        usage = "xmake release-info [options]",
        description = "Compute release metadata for the checked-out commit",
        options = {
            { nil, "before", "kv", nil, "Previous push commit" },
            { nil, "dispatch", "k", nil, "Select the stable release channel" },
            { nil, "no-publish", "k", nil, "Build without publishing" },
            { nil, "output", "kv", nil, "Append metadata to this output file" }
        }
    }
end)

add_repositories("fo4cs-repository xmake")

-- vcpkg 2026.10.16; xmake's default baseline moves with each xmake release
add_requireconfs("vcpkg::*", {
    configs = { baseline = "9eec002df1cd109f8f104cd966a763daf9751489" }
})

add_requires("vcpkg::detours")
add_requires("vcpkg::directx-headers")
add_requires("vcpkg::directxmath")
add_requires("vcpkg::directxtex")
add_requires("vcpkg::directxtk")
add_requires("vcpkg::imgui", {
    configs = { features = { "dx11-binding", "win32-binding" } }
})
add_requires("vcpkg::magic-enum")
add_requires("vcpkg::tomlplusplus")

if has_config("tracy") then
    add_requires("vcpkg::tracy", {
        configs = { features = { "on-demand" } }
    })
end

rule("fo4cs.directxtk", function()
    on_config(function(target)
        local package = target:pkg("vcpkg::directxtk")
        local includedirs = table.wrap(
            package:get("sysincludedirs") or package:get("includedirs")
        )
        target:add("includedirs", path.join(includedirs[1], "directxtk"))
    end)
end)

local required_sdk_assets = {
    "features/Upscaling/Shaders/Upscaling/Streamline/nvngx_dlss.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/nvngx_dlssg.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.interposer.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.common.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.dlss.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.dlss_g.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.fsr.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.fsr_g.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.pcl.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/sl.reflex.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/amd_fidelityfx_framegeneration_dx12.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/amd_fidelityfx_upscaler_dx12.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/cs_fidelityfx_framegeneration_dx12.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/cs_fidelityfx_upscaler_dx12.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/D3D12/D3D12Core.dll",
    "features/Upscaling/Shaders/Upscaling/Streamline/D3D12/LICENSE.txt",
    "features/Upscaling/Shaders/Upscaling/Streamline/license.txt",
    "features/Upscaling/Shaders/Upscaling/Streamline/3rd-party-licenses.md",
    "features/Upscaling/Shaders/Upscaling/Streamline/amd-fidelityfx-license.md",
    "features/Upscaling/Shaders/Upscaling/Streamline/amd-fidelityfx-third-party-notices.md",
    "features/Upscaling/Shaders/Upscaling/Streamline/nvngx_dlss.license.txt",
    "features/Upscaling/Shaders/Upscaling/Streamline/reflex.license.txt"
}

rule("fo4cs.sdk-assets", function()
    before_package(function()
        for _, asset in ipairs(required_sdk_assets) do
            assert(
                os.isfile(path.join(os.projectdir(), asset)),
                "Missing required SDK package asset: " .. asset
            )
        end
    end)
end)

rule("fo4cs.release-package", function()
    on_config(function(target)
        -- Mod managers and Nexus expect F4SE\ and Shaders\ at the archive root.
        target:data_set("commonlib.plugin.package", { prefixdir = "" })
    end)
    after_package(function(target)
        import("xmake.release_package", { rootdir = os.projectdir() }).main(target)
    end)
end)

includes("xmake/shaders.lua")

local generated_include = path.join("build", ".gens", plugin_name)

target(plugin_name .. "Version", function()
    set_kind("phony")
    set_default(false)
    set_policy("build.fence", true)

    on_prepare(function()
        import("core.project.config")

        local describe = "unknown"
        local sha = "unknown"
        if os.isfile(".git") or os.isdir(".git") then
            describe = os.iorunv(
                "git",
                { "describe", "--tags", "--dirty", "--always" }
            ):trim()
            sha = os.iorunv("git", { "rev-parse", "HEAD" }):trim()
        end
        local identity = config.get("release_identity") or ""
        if identity ~= "" then
            assert(identity:match("^v%d+%.%d+%.%d+$") or identity:match("^v%d+%.%d+%.%d+%-dev%.%d+$"),
                "release_identity must be a stable or dev release tag")
            describe = identity
        end
        local variables = {
            BUILD_DESCRIBE = describe,
            BUILD_GIT_SHA = sha,
            PROJECT_NAME = plugin_name,
            PROJECT_VERSION_MAJOR = plugin_version_major,
            PROJECT_VERSION_MINOR = plugin_version_minor,
            PROJECT_VERSION_PATCH = plugin_version_patch
        }

        -- BuildIdentity.h changes every commit; only the TUs that print it include it.
        for _, header in ipairs({ "Plugin.h", "BuildIdentity.h" }) do
            local content = io.readfile(path.join("xmake", header .. ".in"))
            for name, value in pairs(variables) do
                content = content:gsub("@" .. name .. "@", value)
            end

            local output = path.join(generated_include, header)
            if not os.isfile(output) or io.readfile(output) ~= content then
                os.mkdir(path.directory(output))
                io.writefile(output, content)
            end
        end
    end)
end)

target(plugin_name, function()
    set_kind("shared")

    add_rules("commonlibf4.plugin", {
        name = plugin_name,
        author = "Commonwealth Shaders",
        description = "Commonwealth Shaders for Fallout 4",
        plugin_template = "xmake/commonlibf4-plugin.cpp.in"
    })
    add_rules("fo4cs.directxtk", "fo4cs.sdk-assets", "fo4cs.release-package")
    add_deps(plugin_name .. "Version", "NaniteBakerCore")
    add_deps("FO4CommunityShadersCompat", { inherit = false })

    add_files(
        "src/**.cpp|Compat/LegacyModuleMarker.cpp",
        "features/*/src/**.cpp",
        "extern/bethesda-devbench/include/DevBenchAPI.cpp"
    )

    add_headerfiles("src/**.h", "features/*/src/**.h")
    add_includedirs(generated_include, "src", "extern", "tools/NaniteBaker/third_party/lz4")
    on_load(function(target)
        import("xmake.shared", { rootdir = os.projectdir() }).main(target)
        local sdk = get_config("nvperf_sdk")
        if not sdk or sdk == "" then
            return
        end
        -- The SDK is a login-gated download; its DLL is staged next to the plugin data.
        local library = path.join(sdk, "bin", "x64", "nvperf_grfx_host.lib")
        local runtime = path.join(sdk, "bin", "x64", "nvperf_grfx_host.dll")
        assert(os.isfile(path.join(sdk, "include", "nvperf_host.h")) and os.isfile(library) and os.isfile(runtime),
            "nvperf_sdk lacks include/nvperf_host.h or bin/x64/nvperf_grfx_host.{lib,dll}: " .. sdk)
        target:add("defines", "NVPERF_ENABLED")
        target:add("sysincludedirs", path.join(sdk, "include"))
        target:add("linkdirs", path.directory(library))
        target:add("links", "nvperf_grfx_host")
        target:add("syslinks", "delayimp")
        target:add("shflags", "/DELAYLOAD:nvperf_grfx_host.dll", { force = true })
        target:add("installfiles", runtime, { prefixdir = "F4SE/Plugins/CommonwealthShaders/NvPerf" })
    end)
    for _, feature in ipairs(features) do
        add_includedirs(path.join("features", feature, "src"))
    end
    add_includedirs(
        "features/Upscaling/src/RCAS",
        "extern/RenderDoc/include",
        "extern/ReShade/include",
        "extern/Streamline/include",
        "extern/Streamline/external/nvapi",
        "extern/bethesda-devbench/include"
    )

    add_packages(
        "vcpkg::detours",
        "vcpkg::directx-headers",
        "vcpkg::directxmath",
        "vcpkg::directxtex",
        "vcpkg::directxtk",
        "vcpkg::imgui",
        "vcpkg::magic-enum",
        "vcpkg::tomlplusplus"
    )
    if has_config("tracy") then
        add_packages("vcpkg::tracy")
        add_defines("TRACY_SUPPORT", "TRACY_ENABLE")
    end

    add_linkdirs("extern/Streamline/external/nvapi/amd64")
    add_links("nvapi64")

    add_syslinks(
        "bcrypt",
        "d3dcompiler",
        "d3d12",
        "dxgi",
        "imm32",
        "ole32",
        "oleaut32",
        "version"
    )

    add_defines(
        "_WINDOWS",
        "_AMD64_",
        "_UNICODE",
        "UNICODE",
        "COMMONLIB_RUNTIMECOUNT=3"
    )
    if is_mode("release", "releasedbg") then
        -- Never /LTCG:INCREMENTAL: once a constant table gains entries, it crashes (C1001) or keeps the old table.
        set_policy("build.optimization.lto", true)
    end

    -- A failed link leaves a broken DLL newer than every input, which xmake would take as up to date. A completed
    -- link writes its dependency file last, so a DLL newer than that file is a leftover.
    before_link(function(target)
        local dll = target:targetfile()
        if os.isfile(dll) and os.mtime(dll) > os.mtime(target:dependfile()) then
            os.rm(dll)
        end
    end)

    set_pcxxheader("src/PCH.h")

    add_deps("ShaderStage")
    add_installfiles("package/(**)|Shaders/**", { prefixdir = "." })
    add_installfiles("build/ShaderStage/(Shaders/**)", { prefixdir = "." })
    -- Proprietary Streamline/DLSS/FFX/Agility runtimes are packaged separately via scripts/build_release_package.py.
    add_installfiles("LICENSE", "EXCEPTIONS.md", "ATTRIBUTION.md", { prefixdir = "." })
    add_installfiles("extern/AntiLag2-SDK/LICENSE-AMD-AntiLag2-MIT.txt",
        { prefixdir = "F4SE/Plugins/CommonwealthShaders/Licenses" })
    add_installfiles("$(builddir)/$(plat)/$(arch)/$(mode)/CompatMarker/FO4CommunityShaders.dll",
        { prefixdir = "F4SE/Plugins/CommonwealthShaders" })
end)

-- Legacy module-name compatibility marker loaded by CommonwealthShaders.dll from its private
-- subfolder so third-party F4SE plugins probing GetModuleHandleW(L"FO4CommunityShaders.dll")
-- (e.g. TrueThroughScope, FakeThroughScope) activate their Community Shaders compatibility paths.
target("FO4CommunityShadersCompat", function()
    set_kind("shared")
    set_default(false)
    set_basename("FO4CommunityShaders")
    set_targetdir("$(builddir)/$(plat)/$(arch)/$(mode)/CompatMarker")
    add_files("src/Compat/LegacyModuleMarker.cpp")
    add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX")
    add_ldflags("/OPT:REF", "/OPT:ICF", { force = true })
end)

-- Host tests remain ordinary, non-default C++ executable targets.
add_includedirs("src")

target("FeatureConfigTests", function()
    set_kind("binary")
    set_default(false)
    set_group("unit")
    add_files(
        "tests/FeatureConfigTests.cpp",
        "features/LightLimitFix/src/Authoring/LightAuthoring.cpp",
        "src/Settings/FeatureConfig.cpp",
        "src/World/Weather/Catalog.cpp"
    )
    add_headerfiles(
        "src/Settings/FeatureConfig.h",
        "src/Settings/FeatureKeys.h"
    )
    for _, feature in ipairs(features) do
        add_includedirs("features/" .. feature .. "/src")
    end
    add_packages("spdlog", "vcpkg::tomlplusplus")
end)

-- The physical sky's contract (features/Atmosphere/SkyContract.toml): the renderer reads no weather records, game light
-- or authored colours beyond the ledger's legacy list, which only shrinks.
target("SkyContract", function()
    set_kind("phony")
    set_default(false)
    set_group("unit")
    add_tests("SkyContract")
    on_test(function(target, opt)
        return try { function()
            os.vrunv("python", { path.join(os.projectdir(), "scripts", "sky-contract.py") })
            return true
        end } == true
    end)
end)

target("AgilityBootstrapTests", function()
    set_kind("binary")
    set_default(false)
    set_group("unit")
    add_files(
        "tests/AgilityBootstrapTests.cpp",
        "src/Render/D3D12/AgilityBootstrap.cpp"
    )
    add_headerfiles("src/Render/D3D12/AgilityBootstrap.h", "src/Render/D3D12/D3D12Capabilities.h")
    add_includedirs("src")
    add_packages("vcpkg::directx-headers")
    add_syslinks("d3d12", "dxgi", "ole32", "version")
    add_tests("AgilityBootstrap", {
        runargs = {
            "--agility",
            path.join(os.projectdir(), "features/Upscaling/Shaders/Upscaling/Streamline/D3D12")
        }
    })
end)

target("D3D12ChannelTests", function()
    set_kind("binary")
    set_default(false)
    set_group("unit")
    add_deps("ShaderStage")
    add_files(
        "tests/D3D12ChannelTests.cpp",
        "src/Render/D3D12/AgilityBootstrap.cpp",
        "src/Render/D3D12/D3D12Device.cpp",
        "src/Render/D3D12/D3D12DeferredRelease.cpp",
        "src/Render/D3D12/D3D12MultiQueueTimer.cpp",
        "src/Render/D3D12/D3D12Queues.cpp",
        "src/Render/D3D12/D3D12Descriptors.cpp",
        "src/Render/D3D12/D3D12Channel.cpp",
        "src/Render/D3D12/D3D12ShaderPipeline.cpp"
    )
    add_includedirs("src")
    add_packages("vcpkg::directx-headers")
    add_syslinks("d3d11", "d3d12", "dxgi", "dxguid", "ole32", "version")
    add_tests("D3D12Channel", {
        runargs = {
            "--shaders",
            path.join(os.projectdir(), "build/ShaderStage/Shaders/FO4/DX12")
        }
    })
end)
-- Each test binary carries its own d3dcompiler_47.dll (exe-dir lookup).
local function stage_shader_compiler(target)
    local source = target:values("fo4cs.identity_compiler")
    if source then
        source = path.join(os.projectdir(), source)
        assert(os.isfile(source), "Shader compiler requires " .. source .. "; run scripts\\fetch-sdks.ps1")
    else
        local vcvars = target:toolchain("msvc"):config("vcvars")
        local sdkdir = os.getenv("WindowsSdkDir") or (vcvars and vcvars.WindowsSdkDir)
        assert(sdkdir, "Cannot locate Windows SDK for the pinned shader compiler")
        source = path.join(sdkdir, "bin", "10.0.26100.0", "x64", "d3dcompiler_47.dll")
        assert(os.isfile(source), "Shader compiler requires SDK bin/10.0.26100.0/x64/d3dcompiler_47.dll")
    end
    os.cp(source, target:targetdir())
end

-- The runtime shader cache the shader test binaries compile through.
local shader_cache_sources = {
    "src/Utils/BCryptHash.cpp",
    "src/Utils/CSSha256.cpp",
    "src/Utils/ShaderCache/CacheRecord.cpp",
    "src/Utils/ShaderCache/CacheStorage.cpp",
    "src/Utils/ShaderCache/CompilerIdentity.cpp",
    "src/Utils/ShaderCache/DependencyTrace.cpp",
    "src/Utils/ShaderCache/RevalidationContext.cpp",
    "src/Utils/ShaderCache/ShaderCache.cpp",
    "src/Utils/ShaderCache/ShaderRecipe.cpp",
    "src/Utils/ShaderCache/SourceCompile.cpp"
}

-- Local default; an explicit FO4CS_SHADER_TEST_CACHE wins.
local function use_shader_test_cache()
    if not os.getenv("FO4CS_SHADER_TEST_CACHE") then
        set_runenv("FO4CS_SHADER_TEST_CACHE", path.join(os.projectdir(), ".shader-test-cache"))
    end
end

-- One gate binary per compiler: d3dcompiler_47.dll resolves from the executable directory.
-- A nil compiler selects the pinned Windows SDK copy; otherwise it is a project-relative path.
local function stock_shader_identity_target(name, compiler, tests)
    target(name, function()
        set_kind("binary")
        set_default(false)
        set_group("shaders")
        set_targetdir("$(builddir)/$(plat)/$(arch)/$(mode)/" .. name)
        add_deps("ShaderStage", "TestFeatureShaderDefines")
        use_shader_test_cache()
        add_files(
            "tests/StockShaderIdentityTests.cpp",
            "tests/ShaderABIChecks.cpp",
            "src/Render/ShaderFamilyDescriptor.cpp",
            "src/Render/ShaderInjectionCompileRequest.cpp",
            "src/Render/ShaderVariantRecipe.cpp",
            "tests/StockShaderTable.cpp",
            "tests/CSSha1.cpp",
            "src/Utils/ShaderCompile.cpp"
        )
        add_files(shader_cache_sources)
        add_defines("NOMINMAX", 'FO4CS_TEST_SHADER_DIR="' .. (path.join(os.projectdir(), "tests", "shaders"):gsub("\\", "/")) .. '"')
        add_includedirs(generated_defines, "features/ScreenSpaceGI/src", "features/ScreenSpaceReflections/src", "features/SubsurfaceScattering/src", "features/VanillaPBR/src")
        add_packages("spdlog", "vcpkg::directxmath", "vcpkg::tomlplusplus")
        add_syslinks("bcrypt", "d3dcompiler", "version")
        set_values("fo4cs.identity_compiler", compiler)
        after_build(stage_shader_compiler)
        for test, spec in pairs(tests) do
            add_tests(test, {
                runargs = {
                    path.join(os.projectdir(), "build/ShaderStage/Shaders"),
                    path.join(os.projectdir(), "tests/data", spec.file),
                    spec.mode
                },
                run_timeout = 600000
            })
        end
    end)
end

stock_shader_identity_target("StockShaderIdentityTests", nil, {
    StockShaderIdentityAE = { file = "stock-shader-identity-AE.tsv" },
    FeatureShaderCompileAE = { file = "stock-shader-identity-AE.tsv", mode = "--features-on" },
    FeatureShaderIsolatedAE = { file = "stock-shader-identity-AE.tsv", mode = "--features-isolated" },
    -- OG recipes compile at runtime with the system compiler, so feature coverage uses it too.
    FeatureShaderCompileOG = { file = "stock-shader-identity-OG.tsv", mode = "--features-on" }
})

-- The compiler OG 1.10.163 shipped with; staged by scripts\fetch-sdks.ps1, never packaged.
stock_shader_identity_target("StockShaderIdentityOGTests", "build/tools/d3dcompiler-6.3.9600.16384/d3dcompiler_47.dll", {
    StockShaderIdentityOG = { file = "stock-shader-identity-OG.tsv" }
})

-- Compiles every runtime feature shader variant against the staged tree.
target("RuntimeShaderTests", function()
    set_kind("binary")
    set_default(false)
    set_group("shaders")
    set_targetdir("$(builddir)/$(plat)/$(arch)/$(mode)/RuntimeShaderTests")
    add_deps("ShaderStage")
    use_shader_test_cache()
    add_files("tests/RuntimeShaderTests.cpp", "src/Utils/ShaderCompile.cpp")
    add_files(shader_cache_sources)
    add_packages("vcpkg::directxmath")
    add_syslinks("bcrypt", "d3dcompiler", "version")
    after_build(stage_shader_compiler)
    add_tests("RuntimeShaderCompile", {
        runargs = { path.join(os.projectdir(), "build/ShaderStage/Shaders") },
        run_timeout = 600000
    })
end)

target("ShaderCacheTests", function()
    set_kind("binary")
    set_default(false)
    set_group("unit")
    add_files(
        "tests/ShaderCacheTests.cpp",
        "src/Render/ShaderVariantCompilation.cpp",
        "src/Utils/ShaderCompile.cpp"
    )
    add_files(shader_cache_sources)
    add_headerfiles(
        "src/Utils/CSSha256.h",
        "src/Utils/ShaderCompile.h",
        "src/Utils/ShaderCache/ByteCodec.h",
        "src/Utils/ShaderCache/CacheRecord.h",
        "src/Utils/ShaderCache/CacheStorage.h",
        "src/Utils/ShaderCache/CompilerIdentity.h",
        "src/Utils/ShaderCache/DependencyTrace.h",
        "src/Utils/ShaderCache/RevalidationContext.h",
        "src/Utils/ShaderCache/ShaderCache.h",
        "src/Utils/ShaderCache/ShaderRecipe.h",
        "src/Utils/ShaderCache/SourceCompile.h"
    )
    add_syslinks("bcrypt", "d3dcompiler", "d3d11", "version")
end)

target("FeatureConfigTests", function()
    add_tests("FeatureConfig")
end)

target("ShaderCacheTests", function()
    add_tests("ShaderCache")
end)

-- Shared BSD-2 LZ4 static library used by both runtime .snan streaming and CWMeshBaker.
target("NaniteLz4", function()
    set_kind("static")
    set_default(false)
    set_warnings("none")
    add_files("tools/NaniteBaker/third_party/lz4/lz4.c")
    add_includedirs("tools/NaniteBaker/third_party/lz4", { public = true })
end)

-- MIT/BSD third-party baker dependencies (meshoptimizer + miniz) compiled without -Werror.
target("NaniteBakerThirdParty", function()
    set_kind("static")
    set_default(false)
    set_warnings("none")
    add_defines("_CRT_SECURE_NO_WARNINGS")
    add_files(
        "tools/NaniteBaker/third_party/miniz/miniz.c",
        "tools/NaniteBaker/third_party/meshoptimizer/allocator.cpp",
        "tools/NaniteBaker/third_party/meshoptimizer/clusterizer.cpp",
        "tools/NaniteBaker/third_party/meshoptimizer/indexgenerator.cpp",
        "tools/NaniteBaker/third_party/meshoptimizer/simplifier.cpp",
        "tools/NaniteBaker/third_party/meshoptimizer/spatialorder.cpp",
        "tools/NaniteBaker/third_party/meshoptimizer/vcacheoptimizer.cpp"
    )
    add_includedirs(
        "tools/NaniteBaker/third_party/miniz",
        "tools/NaniteBaker/third_party/meshoptimizer",
        "tools/NaniteBaker/third_party/xxhash",
        { public = true }
    )
end)

-- Core Distant Nanite Mesh & Grass Cluster DAG Baker static library.
-- Linked directly into CommonwealthShaders.dll (in-process low-priority background baker, zero .exe in main release)
-- and also wrapped by the optional standalone CWMeshBaker CLI tool.
target("NaniteBakerCore", function()
    set_kind("static")
    set_default(false)
    add_deps("NaniteLz4", "NaniteBakerThirdParty")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "_CRT_SECURE_NO_WARNINGS", "XXH_INLINE_ALL")
    add_files(
        "tools/NaniteBaker/src/Ba2Reader.cpp",
        "tools/NaniteBaker/src/EsmReader.cpp",
        "tools/NaniteBaker/src/NifBgsmLoader.cpp",
        "tools/NaniteBaker/src/DagBaker.cpp",
        "tools/NaniteBaker/src/GrassBaker.cpp",
        "tools/NaniteBaker/src/BakeRunner.cpp"
    )
    add_headerfiles(
        "src/Render/Scene/NaniteFormat.h",
        "tools/NaniteBaker/src/*.h"
    )
    add_includedirs("src", "tools/NaniteBaker/src", { public = true })
    add_packages("vcpkg::directxmath", "vcpkg::directxtex")
end)

-- Optional standalone offline/incremental CLI baker (distributed separately on GitHub; not needed by main Nexus zip).
target("CWMeshBaker", function()
    set_kind("binary")
    set_default(false)
    set_group("tools")
    add_deps("NaniteBakerCore")
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "_CRT_SECURE_NO_WARNINGS")
    add_files("tools/NaniteBaker/src/main.cpp")
    add_packages("vcpkg::directxmath", "vcpkg::directxtex")
    add_syslinks("ole32")
end)
