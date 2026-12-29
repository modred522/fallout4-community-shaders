local root = os.projectdir()

local function excluded(relative)
    -- SDK runtimes keep their manifest-owned install path.
    return relative == "Upscaling/XeSS"
        or relative:startswith("Upscaling/XeSS/")
        or relative == "Upscaling/FidelityFX"
        or relative:startswith("Upscaling/FidelityFX/")
        or relative == "Upscaling/Streamline"
        or relative:startswith("Upscaling/Streamline/")
end

local function stage_shaders()
    local shared = import("xmake.shared", { rootdir = root }).main()
    local shared_root = path.join(root, shared.root)
    local destination = path.absolute(
        path.join(root, "build", "ShaderStage", "Shaders")
    )
    local staged = {}

    local function shared_destination(source)
        return source:gsub("\\", "/"):match("^package/Shaders/(.+)$")
            or source:gsub("\\", "/"):match("^features/[^/]+/Shaders/(.+)$")
    end

    local function register(source, relative, from_shared)
        relative = relative:gsub("\\", "/")
        local key = relative:lower()
        if from_shared then
            assert(path.extension(source):lower() ~= ".dll",
                "shared DLLs must not be staged: " .. source)
            assert(not excluded(relative),
                "shared consumption entry is excluded from staging: " .. source)
        end
        if excluded(relative) then
            return
        end
        if staged[key] then
            raise(
                "shader stage duplicate destination '%s': '%s' and '%s'",
                relative,
                staged[key].source,
                source
            )
        end
        staged[key] = {
            relative = relative,
            source = source
        }
    end

    local shader_directories = { "package/Shaders" }
    for _, directory in ipairs(os.dirs(path.join(root, "features/*/Shaders"))) do
        table.insert(shader_directories, path.relative(directory, root))
    end
    table.sort(shader_directories)
    for _, directory in ipairs(shader_directories) do
        local source_root = path.join(root, directory)
        for _, source in ipairs(os.files(path.join(source_root, "**"))) do
            register(source, path.relative(source, source_root))
        end
    end
    for _, entry in ipairs(shared.shaders) do
        local source = path.join(shared_root, entry)
        local files = os.isdir(source) and os.files(path.join(source, "**")) or { source }
        for _, file in ipairs(files) do
            local rel_from_shared = path.relative(file, shared_root):gsub("\\", "/")
            if not (shared.shadowed and shared.shadowed[rel_from_shared:lower()]) then
                local relative = shared_destination(rel_from_shared)
                assert(relative,
                    "shared shader must be under package/Shaders or features/*/Shaders: " .. entry)
                register(file, relative, true)
            end
        end
    end

    os.tryrm(destination)
    for _, entry in pairs(staged) do
        local output = path.join(destination, entry.relative)
        os.mkdir(path.directory(output))
        os.cp(entry.source, output)
    end

    -- Offline DXC SM6.6 compilation for D3D12 shaders staged under .../DX12/*.hlsl
    -- Ships tiny precompiled .dxil blobs in the pure GPL-3.0 main pack (zero runtime dxcompiler.dll required).
    local dxc_sources = {}
    for _, entry in pairs(staged) do
        local rel = entry.relative
        if rel:lower():endswith(".hlsl") and (rel:lower():find("/dx12/", 1, true) or rel:lower():startswith("dx12/")) then
            local src_text = io.readfile(entry.source) or ""
            if not src_text:find("@dxc-skip", 1, true) then
                table.insert(dxc_sources, {
                    relative = rel,
                    source = path.join(destination, rel),
                    target = src_text:match("@dxc%-target:%s*([%w_]+)") or "cs_6_6",
                    entry = src_text:match("@dxc%-entry:%s*([%w_]+)") or "main"
                })
            end
        end
    end
    if #dxc_sources > 0 then
        table.sort(dxc_sources, function(a, b) return a.relative < b.relative end)
        local dxc = nil
        local sdkdir = os.getenv("WindowsSdkDir")
        local candidates = {}
        if sdkdir then
            table.insert(candidates, path.join(sdkdir, "bin", "10.0.26100.0", "x64", "dxc.exe"))
        end
        table.insert(candidates, "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/dxc.exe")
        for _, cand in ipairs(candidates) do
            if os.isfile(cand) then
                dxc = cand
                break
            end
        end
        if not dxc then
            local found = os.files("C:/Program Files (x86)/Windows Kits/10/bin/*/x64/dxc.exe")
            if found and #found > 0 then
                table.sort(found)
                dxc = found[#found]
            end
        end
        assert(dxc, "Offline D3D12 SM6.6 shader staging requires Windows SDK dxc.exe")
        for _, item in ipairs(dxc_sources) do
            local dxil_out = item.source:gsub("%.[Hh][Ll][Ss][Ll]$", ".dxil")
            local args = {
                "-T", item.target,
                "-E", item.entry,
                "-O3",
                "-HV", "2021",
                "-enable-16bit-types",
                "-I", destination,
                "-I", path.directory(item.source),
                "-Fo", dxil_out,
                item.source
            }
            os.vrunv(dxc, args)
        end
    end
end

target("ShaderStage", function()
    set_kind("phony")
    set_default(false)
    on_build(stage_shaders)
end)
