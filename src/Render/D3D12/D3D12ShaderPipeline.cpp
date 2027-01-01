#include "Render/D3D12/D3D12ShaderPipeline.h"

#include <atomic>
#include <cstring>
#include <format>
#include <fstream>
#include <utility>

#include <windows.h>

namespace cs::render::d3d12
{
	namespace
	{
		constexpr std::uint32_t kPsoCacheMagic = 0x314F5350u;  // "PSO1"
		constexpr std::uint32_t kPsoCacheSchemaVersion = 1u;

		struct PsoCacheHeader
		{
			std::uint32_t magic = kPsoCacheMagic;
			std::uint32_t schemaVersion = kPsoCacheSchemaVersion;
			std::uint32_t vendorId = 0;
			std::uint32_t deviceId = 0;
			std::uint32_t agilityMajor = 0;
			std::uint32_t agilityMinor = 0;
			std::uint64_t payloadBytes = 0;
		};
		static_assert(sizeof(PsoCacheHeader) == 32);

		std::wstring Utf8ToWide(std::string_view a_text)
		{
			if (a_text.empty()) {
				return {};
			}
			const int size = MultiByteToWideChar(
				CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0);
			if (size <= 0) {
				return {};
			}
			std::wstring out(static_cast<std::size_t>(size), L'\0');
			(void)MultiByteToWideChar(
				CP_UTF8, 0, a_text.data(), static_cast<int>(a_text.size()), out.data(), size);
			return out;
		}

		bool ReadFileBytes(const std::filesystem::path& a_path, std::vector<std::uint8_t>& a_out) noexcept
		{
			try {
				std::ifstream in(a_path, std::ios::binary | std::ios::ate);
				if (!in.is_open()) {
					return false;
				}
				const auto endPos = in.tellg();
				if (endPos <= 0) {
					return false;
				}
				a_out.resize(static_cast<std::size_t>(endPos));
				in.seekg(0, std::ios::beg);
				return static_cast<bool>(in.read(reinterpret_cast<char*>(a_out.data()), endPos));
			} catch (...) {
				return false;
			}
		}

		// Minimal COM interfaces for optional runtime dxcompiler.dll hot-reload without linking dxcompiler.lib.
		constexpr GUID kClsidDxcUtils{ 0x6245d6af, 0x66e0, 0x48fd, { 0x80, 0xb4, 0x4d, 0x27, 0x17, 0x96, 0x74, 0x8c } };
		constexpr GUID kClsidDxcCompiler{ 0x73e22d93, 0xe6ce, 0x47f3, { 0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0 } };
		constexpr GUID kIidDxcBlob{ 0x8ba5fb08, 0x5195, 0x40e2, { 0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02 } };
		constexpr GUID kIidDxcBlobUtf8{ 0x3da636c9, 0xba71, 0x4024, { 0xa3, 0x01, 0x30, 0xcb, 0xf1, 0x25, 0x30, 0x5b } };
		constexpr GUID kIidDxcCompiler3{ 0x228b4687, 0x5a6a, 0x4730, { 0x90, 0x0c, 0x97, 0x02, 0xb2, 0x20, 0x3f, 0x54 } };
		constexpr GUID kIidDxcUtils{ 0x4605c4cb, 0x2019, 0x492a, { 0xad, 0xa4, 0x65, 0xf2, 0x0b, 0xb7, 0xd6, 0x7f } };
		constexpr GUID kIidDxcIncludeHandler{ 0x7f61fc7d, 0x950d, 0x467f, { 0xb3, 0xe3, 0x3c, 0x02, 0xbc, 0x1c, 0x5d, 0x80 } };

		struct MinDxcBuffer
		{
			const void* ptr;
			SIZE_T size;
			UINT encoding;
		};

		enum MinDxcOutKind : UINT
		{
			kDxcOutObject = 1,
			kDxcOutErrors = 2
		};

		struct DECLSPEC_NOVTABLE IMinDxcBlob : IUnknown
		{
			virtual void* STDMETHODCALLTYPE GetBufferPointer() = 0;
			virtual SIZE_T STDMETHODCALLTYPE GetBufferSize() = 0;
		};

		struct DECLSPEC_NOVTABLE IMinDxcResult : IUnknown
		{
			virtual HRESULT STDMETHODCALLTYPE GetStatus(HRESULT* a_pStatus) = 0;
			virtual HRESULT STDMETHODCALLTYPE GetResult(IMinDxcBlob** a_ppResult) = 0;
			virtual HRESULT STDMETHODCALLTYPE GetErrorBuffer(IMinDxcBlob** a_ppErrors) = 0;
			virtual BOOL STDMETHODCALLTYPE HasOutput(MinDxcOutKind a_kind) = 0;
			virtual HRESULT STDMETHODCALLTYPE GetOutput(
				MinDxcOutKind a_kind, REFIID a_iid, void** a_ppvObject, IMinDxcBlob** a_ppOutputName) = 0;
		};

		struct DECLSPEC_NOVTABLE IMinDxcIncludeHandler : IUnknown
		{
			virtual HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR a_filename, IMinDxcBlob** a_ppIncludeSource) = 0;
		};

		struct DECLSPEC_NOVTABLE IMinDxcUtils : IUnknown
		{
			virtual HRESULT STDMETHODCALLTYPE CreateBlobFromBlob(IMinDxcBlob*, UINT32, UINT32, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE CreateBlobFromPinned(const void*, UINT32, UINT32, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE MoveToBlob(const void*, IUnknown*, UINT32, UINT32, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE CreateBlob(const void*, UINT32, UINT32, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE LoadFile(LPCWSTR, UINT32*, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE LoadFileFromResource(HMODULE, LPCWSTR, LPCWSTR, UINT32*, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE GetDxilContainerPart(const MinDxcBuffer*, UINT32, void**, UINT32*) = 0;
			virtual HRESULT STDMETHODCALLTYPE CreateReflection(const MinDxcBuffer*, REFIID, void**) = 0;
			virtual HRESULT STDMETHODCALLTYPE BuildArguments(
				LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, UINT32, const void*, UINT32, IUnknown**) = 0;
			virtual HRESULT STDMETHODCALLTYPE GetPDBContents(IMinDxcBlob*, IMinDxcBlob**, IMinDxcBlob**) = 0;
			virtual HRESULT STDMETHODCALLTYPE CreateDefaultIncludeHandler(IMinDxcIncludeHandler** a_ppResult) = 0;
		};

		struct DECLSPEC_NOVTABLE IMinDxcCompiler3 : IUnknown
		{
			virtual HRESULT STDMETHODCALLTYPE Compile(
				const MinDxcBuffer* a_source,
				LPCWSTR* a_arguments,
				UINT32 a_argCount,
				IMinDxcIncludeHandler* a_includeHandler,
				REFIID a_riid,
				void** a_ppResult) = 0;
		};

		using PFN_DxcCreateInstance = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);

		// USVFS-safe IDxcIncludeHandler: dxcompiler.dll's CreateDefaultIncludeHandler fails to resolve relative
		// #include headers inside MO2 virtualized Data\Shaders\ directories; std::ifstream reads them reliably.
		class LocalFileIncludeHandler final : public IMinDxcIncludeHandler
		{
		public:
			LocalFileIncludeHandler(
				IMinDxcUtils* a_utils,
				std::filesystem::path a_parentDir,
				std::filesystem::path a_shaderRoot) noexcept :
				_parentDir(std::move(a_parentDir)),
				_shaderRoot(std::move(a_shaderRoot))
			{
				_utils.copy_from(a_utils);
			}

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID a_riid, void** a_ppvObject) override
			{
				if (!a_ppvObject) {
					return E_POINTER;
				}
				if (IsEqualGUID(a_riid, IID_IUnknown) || IsEqualGUID(a_riid, kIidDxcIncludeHandler)) {
					*a_ppvObject = static_cast<IMinDxcIncludeHandler*>(this);
					AddRef();
					return S_OK;
				}
				*a_ppvObject = nullptr;
				return E_NOINTERFACE;
			}

			ULONG STDMETHODCALLTYPE AddRef() override
			{
				return ++_refs;
			}

			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG remaining = --_refs;
				if (remaining == 0) {
					delete this;
				}
				return remaining;
			}

			HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR a_filename, IMinDxcBlob** a_ppIncludeSource) override
			{
				if (!a_filename || !a_ppIncludeSource || !_utils) {
					return E_INVALIDARG;
				}
				*a_ppIncludeSource = nullptr;
				std::wstring rel(a_filename);
				while (rel.starts_with(L"./") || rel.starts_with(L".\\")) {
					rel.erase(0, 2);
				}
				const std::filesystem::path inc(rel);
				const std::filesystem::path candidates[] = {
					inc,
					_parentDir / inc,
					_shaderRoot / inc,
					_parentDir / inc.filename()
				};
				std::vector<std::uint8_t> bytes;
				for (const auto& candidate : candidates) {
					if (!candidate.empty() && ReadFileBytes(candidate, bytes)) {
						return _utils->CreateBlob(
							bytes.data(), static_cast<UINT32>(bytes.size()), CP_UTF8, a_ppIncludeSource);
					}
				}
				return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
			}

		private:
			std::atomic<ULONG> _refs{ 1 };
			winrt::com_ptr<IMinDxcUtils> _utils;
			std::filesystem::path _parentDir;
			std::filesystem::path _shaderRoot;
		};

		HMODULE TryLoadOptionalDxcompiler() noexcept
		{
			if (HMODULE existing = GetModuleHandleW(L"dxcompiler.dll")) {
				return existing;
			}
			const wchar_t* candidates[] = {
				L"Data\\F4SE\\Plugins\\CommonwealthShaders\\dxcompiler.dll",
				L"dxcompiler.dll",
				L"C:\\Program Files (x86)\\Windows Kits\\10\\bin\\10.0.26100.0\\x64\\dxcompiler.dll"
			};
			for (const wchar_t* path : candidates) {
				if (HMODULE mod = LoadLibraryW(path)) {
					return mod;
				}
			}
			return nullptr;
		}
	}  // namespace

	D3D12ShaderPipeline::~D3D12ShaderPipeline()
	{
		Shutdown(false);
	}

	void D3D12ShaderPipeline::EmitLog(LogLevel a_level, std::string_view a_msg) const noexcept
	{
		if (_log) {
			_log(a_level, a_msg);
		}
	}

	HRESULT D3D12ShaderPipeline::CreateStandardRootSignature(bool a_bindlessTier3) noexcept
	{
		D3D12_ROOT_PARAMETER1 params[4]{};
		// b0, space0: 16 x uint32 root constants (bindless indices + dispatch dims)
		params[kRootConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[kRootConstants].Constants.ShaderRegister = 0;
		params[kRootConstants].Constants.RegisterSpace = 0;
		params[kRootConstants].Constants.Num32BitValues = kRootConstantCount;
		params[kRootConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		// b1, space0: per-frame CBV
		params[kFrameCbv].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[kFrameCbv].Descriptor.ShaderRegister = 1;
		params[kFrameCbv].Descriptor.RegisterSpace = 0;
		params[kFrameCbv].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
		params[kFrameCbv].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		// b2, space0: per-pass CBV
		params[kPassCbv].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[kPassCbv].Descriptor.ShaderRegister = 2;
		params[kPassCbv].Descriptor.RegisterSpace = 0;
		params[kPassCbv].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
		params[kPassCbv].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		// t0, space0: DXR 1.1 scene TLAS root SRV (unused by non-RT shaders)
		params[kSceneTlasSrv].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[kSceneTlasSrv].Descriptor.ShaderRegister = 0;
		params[kSceneTlasSrv].Descriptor.RegisterSpace = 0;
		params[kSceneTlasSrv].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
		params[kSceneTlasSrv].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
		rootDesc.Desc_1_1.NumParameters = static_cast<UINT>(std::size(params));
		rootDesc.Desc_1_1.pParameters = params;
		rootDesc.Desc_1_1.NumStaticSamplers = 0;
		rootDesc.Desc_1_1.pStaticSamplers = nullptr;
		rootDesc.Desc_1_1.Flags = a_bindlessTier3 ?
		                              (D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
										  D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED) :
		                              D3D12_ROOT_SIGNATURE_FLAG_NONE;

		winrt::com_ptr<ID3DBlob> serialized;
		winrt::com_ptr<ID3DBlob> errors;
		HRESULT hr = D3D12SerializeVersionedRootSignature(&rootDesc, serialized.put(), errors.put());
		if (FAILED(hr)) {
			const std::string detail = errors ?
			                               std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) :
			                               std::string{};
			EmitLog(LogLevel::kError, std::format(
										  "D3D12SerializeVersionedRootSignature failed (bindless={}, hr={:#010x}): {}",
										  a_bindlessTier3, static_cast<std::uint32_t>(hr), detail));
			return hr;
		}

		hr = _device->CreateRootSignature(
			0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
			IID_PPV_ARGS(_bindlessRootSig.put()));
		if (SUCCEEDED(hr)) {
			_bindlessEnabled = a_bindlessTier3;
			SetD3D12ObjectName(_bindlessRootSig.get(), "D3D12/StandardBindlessComputeRootSig");
		}
		return hr;
	}

	void D3D12ShaderPipeline::LoadPipelineCache() noexcept
	{
		if (!_device1 || _psoCacheFile.empty()) {
			return;
		}
		std::vector<std::uint8_t> raw;
		if (ReadFileBytes(_psoCacheFile, raw) && raw.size() > sizeof(PsoCacheHeader)) {
			PsoCacheHeader hdr{};
			std::memcpy(&hdr, raw.data(), sizeof(hdr));
			if (hdr.magic == kPsoCacheMagic &&
				hdr.schemaVersion == kPsoCacheSchemaVersion &&
				hdr.vendorId == _caps.vendorId &&
				hdr.deviceId == _caps.deviceId &&
				hdr.agilityMajor == _caps.agilityVersion.major &&
				hdr.agilityMinor == _caps.agilityVersion.minor &&
				sizeof(PsoCacheHeader) + hdr.payloadBytes == raw.size()) {
				_psoLibraryBacking.assign(raw.begin() + sizeof(PsoCacheHeader), raw.end());
				const HRESULT hr = _device1->CreatePipelineLibrary(
					_psoLibraryBacking.data(), _psoLibraryBacking.size(),
					IID_PPV_ARGS(_psoLibrary.put()));
				if (SUCCEEDED(hr) && _psoLibrary) {
					_psoLibraryLoadedFromDisk = true;
					EmitLog(LogLevel::kInfo, std::format(
												 "Loaded D3D12 PSO cache ({} bytes) from {}",
												 _psoLibraryBacking.size(), _psoCacheFile.string()));
					return;
				}
				EmitLog(LogLevel::kWarn, std::format(
											 "Stale/incompatible D3D12 PSO cache rejected (hr={:#010x}); starting fresh library",
											 static_cast<std::uint32_t>(hr)));
				_psoLibraryBacking.clear();
			}
		}

		// Create empty in-memory pipeline library so newly built PSOs can be persisted on clean shutdown.
		(void)_device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(_psoLibrary.put()));
	}

	bool D3D12ShaderPipeline::SavePipelineCache() noexcept
	{
		std::scoped_lock lock(_mutex);
		if (!_psoLibrary || !_psoLibraryDirty.load(std::memory_order_acquire) || _psoCacheFile.empty()) {
			return true;
		}
		try {
			const SIZE_T payloadSize = _psoLibrary->GetSerializedSize();
			if (payloadSize == 0) {
				_psoLibraryDirty.store(false, std::memory_order_release);
				return true;
			}
			std::vector<std::uint8_t> payload(payloadSize);
			if (FAILED(_psoLibrary->Serialize(payload.data(), payload.size()))) {
				return false;
			}
			std::error_code ec;
			if (_psoCacheFile.has_parent_path()) {
				std::filesystem::create_directories(_psoCacheFile.parent_path(), ec);
			}
			const auto tmpPath = _psoCacheFile.wstring() + L".tmp";
			{
				std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
				if (!out.is_open()) {
					return false;
				}
				const PsoCacheHeader hdr{
					.magic = kPsoCacheMagic,
					.schemaVersion = kPsoCacheSchemaVersion,
					.vendorId = _caps.vendorId,
					.deviceId = _caps.deviceId,
					.agilityMajor = _caps.agilityVersion.major,
					.agilityMinor = _caps.agilityVersion.minor,
					.payloadBytes = payload.size()
				};
				out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
				out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
				if (!out.good()) {
					return false;
				}
			}
			std::filesystem::rename(tmpPath, _psoCacheFile, ec);
			if (!ec) {
				_psoLibraryDirty.store(false, std::memory_order_release);
				EmitLog(LogLevel::kInfo, std::format(
											 "Saved D3D12 PSO cache ({} bytes) to {}",
											 payload.size(), _psoCacheFile.string()));
				return true;
			}
			return false;
		} catch (...) {
			return false;
		}
	}

	bool D3D12ShaderPipeline::SavePipelineCacheIfDirty() noexcept
	{
		if (!_psoLibraryDirty.load(std::memory_order_acquire)) {
			return true;
		}
		return SavePipelineCache();
	}

	HRESULT D3D12ShaderPipeline::Initialize(
		ID3D12Device* a_device,
		const D3D12Capabilities& a_caps,
		std::filesystem::path a_shaderRoot,
		std::filesystem::path a_psoCacheFile,
		LogSink a_log) noexcept
	{
		Shutdown(false);
		if (!a_device) {
			return E_INVALIDARG;
		}
		_device.copy_from(a_device);
		(void)_device->QueryInterface(IID_PPV_ARGS(_device1.put()));
		_caps = a_caps;
		_shaderRoot = std::move(a_shaderRoot);
		_psoCacheFile = std::move(a_psoCacheFile);
		_log = a_log;

		HRESULT hr = CreateStandardRootSignature(_caps.bindlessTier3);
		if (FAILED(hr) && _caps.bindlessTier3) {
			EmitLog(LogLevel::kWarn, "Bindless SM6.6 root signature rejected; falling back to non-bindless root signature");
			hr = CreateStandardRootSignature(false);
		}
		if (FAILED(hr)) {
			Shutdown(false);
			return hr;
		}

		LoadPipelineCache();
		return S_OK;
	}

	void D3D12ShaderPipeline::Shutdown(bool a_abandonOnFault) noexcept
	{
		if (!a_abandonOnFault) {
			(void)SavePipelineCache();
		}
		std::scoped_lock lock(_mutex);
		if (a_abandonOnFault) {
			for (auto& [key, pso] : _psos) {
				(void)pso.detach();
			}
			_psos.clear();
			(void)_psoLibrary.detach();
			(void)_bindlessRootSig.detach();
			(void)_device1.detach();
			(void)_device.detach();
		} else {
			_psos.clear();
			_psoLibrary = nullptr;
			_psoLibraryBacking.clear();
			_bindlessRootSig = nullptr;
			_device1 = nullptr;
			_device = nullptr;
		}
		_bindlessEnabled = false;
		_psoLibraryLoadedFromDisk = false;
		_psoLibraryDirty.store(false, std::memory_order_release);
	}

	void D3D12ShaderPipeline::ClearCachedPipelines() noexcept
	{
		std::scoped_lock lock(_mutex);
		_psos.clear();
	}

	bool D3D12ShaderPipeline::TryCompileWithRuntimeDxc(
		const std::filesystem::path& a_hlslPath,
		std::string_view a_entryPoint,
		std::string_view a_targetProfile,
		std::vector<std::uint8_t>& a_outBytecode) const noexcept
	{
		std::vector<std::uint8_t> sourceBytes;
		if (!ReadFileBytes(a_hlslPath, sourceBytes)) {
			return false;
		}
		HMODULE mod = TryLoadOptionalDxcompiler();
		if (!mod) {
			return false;
		}
		const auto createInstance = reinterpret_cast<PFN_DxcCreateInstance>(
			GetProcAddress(mod, "DxcCreateInstance"));
		if (!createInstance) {
			return false;
		}

		winrt::com_ptr<IMinDxcCompiler3> compiler;
		winrt::com_ptr<IMinDxcUtils> utils;
		if (FAILED(createInstance(kClsidDxcCompiler, kIidDxcCompiler3, reinterpret_cast<void**>(compiler.put()))) ||
			FAILED(createInstance(kClsidDxcUtils, kIidDxcUtils, reinterpret_cast<void**>(utils.put()))) ||
			!compiler || !utils) {
			return false;
		}
		winrt::com_ptr<IMinDxcIncludeHandler> includeHandler;
		includeHandler.attach(new LocalFileIncludeHandler(utils.get(), a_hlslPath.parent_path(), _shaderRoot));

		const std::wstring entryW = Utf8ToWide(a_entryPoint);
		const std::wstring targetW = Utf8ToWide(a_targetProfile);
		const std::wstring includeW = _shaderRoot.wstring();
		const std::wstring parentIncludeW = a_hlslPath.parent_path().wstring();
		const std::wstring fileW = a_hlslPath.wstring();
		std::vector<LPCWSTR> args{
			fileW.c_str(),
			L"-E", entryW.c_str(),
			L"-T", targetW.c_str(),
			L"-O3",
			L"-HV", L"2021",
			L"-enable-16bit-types",
			L"-I", includeW.c_str(),
			L"-I", parentIncludeW.c_str()
		};

		const MinDxcBuffer srcBuf{
			.ptr = sourceBytes.data(),
			.size = sourceBytes.size(),
			.encoding = CP_UTF8
		};
		constexpr GUID kIidDxcResult{ 0x58346cda, 0xdde7, 0x4497, { 0x94, 0x61, 0x6f, 0x87, 0xaf, 0x5e, 0x06, 0x59 } };
		winrt::com_ptr<IMinDxcResult> result;
		if (FAILED(compiler->Compile(
				&srcBuf, args.data(), static_cast<UINT32>(args.size()),
				includeHandler.get(), kIidDxcResult, reinterpret_cast<void**>(result.put()))) ||
			!result) {
			return false;
		}

		HRESULT status = E_FAIL;
		(void)result->GetStatus(&status);
		if (FAILED(status)) {
			winrt::com_ptr<IMinDxcBlob> errBlob;
			if (SUCCEEDED(result->GetOutput(kDxcOutErrors, kIidDxcBlobUtf8, reinterpret_cast<void**>(errBlob.put()), nullptr)) &&
				errBlob && errBlob->GetBufferPointer() && errBlob->GetBufferSize() > 0) {
				EmitLog(LogLevel::kError, std::format(
											  "Runtime DXC compile failed for '{}': {}",
											  a_hlslPath.string(),
											  std::string_view(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize())));
			}
			return false;
		}

		winrt::com_ptr<IMinDxcBlob> objBlob;
		if (FAILED(result->GetOutput(kDxcOutObject, kIidDxcBlob, reinterpret_cast<void**>(objBlob.put()), nullptr)) ||
			!objBlob || !objBlob->GetBufferPointer() || objBlob->GetBufferSize() == 0) {
			return false;
		}
		const auto* bytes = static_cast<const std::uint8_t*>(objBlob->GetBufferPointer());
		a_outBytecode.assign(bytes, bytes + objBlob->GetBufferSize());
		return true;
	}

	bool D3D12ShaderPipeline::LoadShaderBytecode(
		std::string_view a_relativeBaseName,
		std::vector<std::uint8_t>& a_outBytecode,
		bool a_preferRuntimeDxc,
		std::string_view a_entryPoint,
		std::string_view a_targetProfile) const noexcept
	{
		a_outBytecode.clear();
		if (_shaderRoot.empty() || a_relativeBaseName.empty()) {
			return false;
		}
		const auto dxilPath = _shaderRoot / (std::string(a_relativeBaseName) + ".dxil");
		const auto hlslPath = _shaderRoot / (std::string(a_relativeBaseName) + ".hlsl");

		if (a_preferRuntimeDxc && TryCompileWithRuntimeDxc(hlslPath, a_entryPoint, a_targetProfile, a_outBytecode)) {
			return true;
		}
		if (ReadFileBytes(dxilPath, a_outBytecode)) {
			return true;
		}
		if (!a_preferRuntimeDxc && TryCompileWithRuntimeDxc(hlslPath, a_entryPoint, a_targetProfile, a_outBytecode)) {
			return true;
		}
		EmitLog(LogLevel::kError, std::format(
									  "D3D12 shader '{}' not found (checked '{}' and runtime DXC on '{}')",
									  a_relativeBaseName, dxilPath.string(), hlslPath.string()));
		return false;
	}

	ID3D12PipelineState* D3D12ShaderPipeline::GetOrCreateComputePSO(
		std::string_view a_cacheKey,
		std::span<const std::uint8_t> a_dxilBytecode,
		ID3D12RootSignature* a_rootSignature) noexcept
	{
		if (!_device || a_dxilBytecode.empty()) {
			return nullptr;
		}
		ID3D12RootSignature* rootSig = a_rootSignature ? a_rootSignature : _bindlessRootSig.get();
		if (!rootSig) {
			return nullptr;
		}

		std::scoped_lock lock(_mutex);
		const std::string key(a_cacheKey);
		if (const auto it = _psos.find(key); it != _psos.end()) {
			return it->second.get();
		}

		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = rootSig;
		desc.CS = {
			.pShaderBytecode = a_dxilBytecode.data(),
			.BytecodeLength = a_dxilBytecode.size()
		};

		winrt::com_ptr<ID3D12PipelineState> pso;
		const std::wstring wideKey = Utf8ToWide(a_cacheKey);
		if (_psoLibrary && _psoLibraryLoadedFromDisk && !wideKey.empty()) {
			(void)_psoLibrary->LoadComputePipeline(wideKey.c_str(), &desc, IID_PPV_ARGS(pso.put()));
		}
		if (!pso) {
			const HRESULT hr = _device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pso.put()));
			if (FAILED(hr) || !pso) {
				EmitLog(LogLevel::kError, std::format(
											  "CreateComputePipelineState '{}' failed (hr={:#010x})",
											  a_cacheKey, static_cast<std::uint32_t>(hr)));
				return nullptr;
			}
			if (_psoLibrary && !wideKey.empty()) {
				if (SUCCEEDED(_psoLibrary->StorePipeline(wideKey.c_str(), pso.get()))) {
					_psoLibraryDirty.store(true, std::memory_order_release);
				}
			}
		}

		SetD3D12ObjectName(pso.get(), std::string("D3D12/PSO.") + key);
		auto* raw = pso.get();
		_psos.emplace(key, std::move(pso));
		return raw;
	}

	ID3D12PipelineState* D3D12ShaderPipeline::LoadComputePSO(
		std::string_view a_relativeBaseName,
		bool a_preferRuntimeDxc,
		std::string_view a_entryPoint,
		std::string_view a_targetProfile) noexcept
	{
		std::vector<std::uint8_t> bytecode;
		if (!LoadShaderBytecode(a_relativeBaseName, bytecode, a_preferRuntimeDxc, a_entryPoint, a_targetProfile)) {
			return nullptr;
		}
		return GetOrCreateComputePSO(a_relativeBaseName, bytecode);
	}
}  // namespace cs::render::d3d12
