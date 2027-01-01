#include "Render/D3D12/D3D12Backend.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include "Log.h"
#include "Profiler.h"
#include "Render/Annotation.h"
#include "Render/Engine.h"
#include "Render/FrameProfiler.h"
#include "Render/TemporalPipeline.h"

namespace cs::render
{
	namespace
	{
		auto* L = cs::log::Get("cs.render.d3d12");

		bool EnvFlagEnabled(const char* a_name) noexcept
		{
			char buf[16]{};
			std::size_t len = 0;
			if (getenv_s(&len, buf, a_name) != 0 || len <= 1) {
				return false;
			}
			return buf[0] == '1' || buf[0] == 't' || buf[0] == 'T' || buf[0] == 'y' || buf[0] == 'Y';
		}

		bool ProfilerActiveCallback(void* a_user) noexcept
		{
			auto* profiler = static_cast<Profiler*>(a_user);
			return profiler && profiler->IsActive();
		}

		void ProfilerReportCallback(void* a_user, std::string_view a_name, float a_milliseconds) noexcept
		{
			auto* profiler = static_cast<Profiler*>(a_user);
			if (profiler) {
				profiler->RecordExternalSample(a_name, a_milliseconds);
			}
		}

		D3D12_RESOURCE_BARRIER MakeTransition(
			ID3D12Resource* a_resource,
			D3D12_RESOURCE_STATES a_before,
			D3D12_RESOURCE_STATES a_after) noexcept
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = a_resource;
			b.Transition.StateBefore = a_before;
			b.Transition.StateAfter = a_after;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			return b;
		}
	}  // namespace

	D3D12Backend& D3D12Backend::Get() noexcept
	{
		// Process-lifetime GPU backend (NoDestructor pattern): never run D3D12 fence waits or COM
		// Release() under Windows LdrpLoaderLock during DLL_PROCESS_DETACH (prevents exit deadlock
		// on vanilla / OG runtimes without Addictol Safe Exit). Runtime Rollback() still runs explicitly.
		static D3D12Backend* instance = new D3D12Backend();
		return *instance;
	}

	void D3D12Backend::BackendLogSink(d3d12::LogLevel a_level, std::string_view a_message) noexcept
	{
		try {
			switch (a_level) {
			case d3d12::LogLevel::kDebug:
				L->debug("{}", a_message);
				break;
			case d3d12::LogLevel::kInfo:
				L->info("{}", a_message);
				break;
			case d3d12::LogLevel::kWarn:
				L->warn("{}", a_message);
				break;
			case d3d12::LogLevel::kError:
				L->error("{}", a_message);
				break;
			case d3d12::LogLevel::kCritical:
				L->critical("{}", a_message);
				break;
			}
		} catch (...) {
		}
	}

	void D3D12Backend::AbandonOnFault(IUnknown* a_object) noexcept
	{
		if (a_object) {
			a_object->AddRef();
		}
	}

	void D3D12Backend::AbandonOnFault(const std::unique_ptr<d3d12::SharedChannelTexture>& a_texture) noexcept
	{
		if (a_texture) {
			a_texture->AbandonOnFault();
		}
	}

	D3D12Backend::~D3D12Backend()
	{
		(void)Rollback();
	}

	void D3D12Backend::OnFrameEnd() noexcept
	{
		if (!IsReady()) {
			return;
		}
		_queues.ReclaimDeferred();
		// When all D3D12 workloads (RT / DistantNaniteD3D12) turn off, nothing submits to DirectQueue,
		// so items retired at Latest + kFramesInFlight + 1 would otherwise stay pinned forever (300-800 MiB leak).
		// Advance DirectQueue's internal fence once per frame while deferred items remain pending (zero CPU stall).
		if (_queues.DeferredRelease().PendingCount() > 0u) {
			std::uint64_t advanced = 0;
			(void)_queues.SignalInternal(d3d12::QueueType::kDirect, advanced);
		}
		// Persist newly compiled D3D12 PSOs once after a short settle window so NoDestructor
		// process exit still enjoys warm ID3D12PipelineLibrary1 startup on subsequent runs.
		if (_shaderPipeline.IsPipelineCacheDirty()) {
			if (++_psoSaveCooldownFrames >= 120u) {
				_psoSaveCooldownFrames = 0;
				(void)_shaderPipeline.SavePipelineCacheIfDirty();
			}
		} else {
			_psoSaveCooldownFrames = 0;
		}
	}

	HRESULT D3D12Backend::Initialize(
		IDXGIAdapter* a_adapter,
		ID3D11Device* a_device11,
		ID3D11DeviceContext* a_context11,
		d3d12::ID3D12RuntimeHook* a_runtimeHook,
		std::function<void()> a_onFault)
	{
		if (IsFaulted() || !a_device11 || !a_context11) {
			return E_INVALIDARG;
		}
		const HRESULT rollbackHr = Rollback();
		if (FAILED(rollbackHr)) {
			return rollbackHr;
		}
		_onFault = std::move(a_onFault);

		HRESULT result = S_OK;
		try {
			DX::ThrowIfFailed(a_device11->QueryInterface(IID_PPV_ARGS(_device11.put())));
			DX::ThrowIfFailed(a_context11->QueryInterface(IID_PPV_ARGS(_context11.put())));

			winrt::com_ptr<IDXGIAdapter> actualAdapter;
			if (a_adapter) {
				actualAdapter.copy_from(a_adapter);
			} else {
				winrt::com_ptr<IDXGIDevice> dxgiDevice;
				DX::ThrowIfFailed(a_device11->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())));
				DX::ThrowIfFailed(dxgiDevice->GetAdapter(actualAdapter.put()));
			}

			d3d12::AgilityBootstrapOptions bootOpts{};
			bootOpts.enableDebugLayer = EnvFlagEnabled("CW_D3D12_DEBUG");
			bootOpts.enableGpuBasedValidation = EnvFlagEnabled("CW_D3D12_GBV");
			// Keep DRED opt-in so production gameplay (and external D3D12 FG proxies) avoid global command-list breadcrumb overhead.
			bootOpts.enableDred = EnvFlagEnabled("CW_D3D12_DRED");

			const d3d12::D3D12DeviceCreateParams devParams{
				.adapter = actualAdapter.get(),
				.sdkDirectory = a_runtimeHook ? a_runtimeHook->D3D12SdkDirectory() :
				                                std::filesystem::path(L"Data\\Shaders\\Upscaling\\Streamline\\D3D12"),
				.runtimeHook = a_runtimeHook,
				.bootstrapOptions = bootOpts,
				.log = &BackendLogSink
			};
			DX::ThrowIfFailed(_device.Initialize(devParams));

			auto& profiler = profiling::GetProfiler();
			DX::ThrowIfFailed(_queues.Initialize(
				_device,
				_device11.get(),
				_context11.get(),
				&profiler,
				&ProfilerActiveCallback,
				&ProfilerReportCallback,
				&BackendLogSink));

			DX::ThrowIfFailed(_descriptors.Initialize(_device.Get()));

			const auto psoCacheFile = std::filesystem::path(
				L"Data\\CommonwealthShadersCache\\d3d12_pso.bin");
			DX::ThrowIfFailed(_shaderPipeline.Initialize(
				_device.Get(),
				_device.Capabilities(),
				std::filesystem::path(L"Data\\Shaders\\FO4\\DX12"),
				psoCacheFile,
				&BackendLogSink));

			DX::ThrowIfFailed(_queues.CreateSubmissions(_srSubmissions, "SuperResolution", d3d12::QueueType::kDirect));

			if (a_runtimeHook && a_runtimeHook->SharpensSuperResolution() &&
				!_rcas.InitializeD3D12(_device.Get())) {
				L->warn("Native D3D12 RCAS initialization failed; DLSS sharpening requests will fail closed");
			}
		} catch (const winrt::hresult_error& e) {
			result = static_cast<HRESULT>(e.code());
			L->error("D3D12Backend initialization failed (hr={:#010x}): {}",
				static_cast<std::uint32_t>(result), winrt::to_string(e.message()));
		} catch (const std::exception& e) {
			result = E_FAIL;
			L->error("D3D12Backend initialization failed: {}", e.what());
		} catch (...) {
			result = E_FAIL;
			L->error("D3D12Backend initialization raised an unknown exception");
		}

		if (FAILED(result)) {
			const HRESULT cleanupHr = Rollback();
			return FAILED(cleanupHr) ? cleanupHr : result;
		}

		L->info("Unified D3D12Backend ready (3 queues, 3-frame ring, directional fences, bindless={})",
			_shaderPipeline.HasBindlessRootSignature());
		return S_OK;
	}

	HRESULT D3D12Backend::EnsureStandaloneInitialized(
		IDXGIAdapter* a_adapter,
		ID3D11Device* a_device11,
		ID3D11DeviceContext* a_context11)
	{
		if (IsReady()) {
			return S_OK;
		}
		if (IsFaulted()) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		return Initialize(a_adapter, a_device11, a_context11, nullptr, nullptr);
	}

	HRESULT D3D12Backend::Rollback() noexcept
	{
		if (IsFaulted()) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		const bool hadDevice = _device.IsReady();
		if (hadDevice && FAILED(Drain())) {
			MarkQuarantined();
			L->critical("D3D12Backend drain failed during Rollback; abandoning GPU resources safely");
			for (auto& tex : _adoptedGBuffer) {
				AbandonOnFault(tex);
				tex.reset();
			}
			_adoptedGBufferSrc.fill(nullptr);
			for (auto& rec : _srSubmissions) {
				(void)rec.allocator.detach();
				(void)rec.commandList.detach();
				(void)rec.commandList4.detach();
				(void)rec.postProcessDescriptors.detach();
				rec.timing.Discard();
			}
			_shaderPipeline.Shutdown(true);
			_descriptors.Shutdown(true);
			(void)_queues.Shutdown(0, true);
			_device.Shutdown(true);
			(void)_context11.detach();
			(void)_device11.detach();
			return E_FAIL;
		}

		for (auto& tex : _adoptedGBuffer) {
			tex.reset();
		}
		_adoptedGBufferSrc.fill(nullptr);
		for (auto& rec : _srSubmissions) {
			rec = {};
		}
		_rcas.ResetD3D12();
		_shaderPipeline.Shutdown(false);
		_descriptors.Shutdown(false);
		(void)_queues.Shutdown();
		_device.Shutdown(false);
		_context11 = nullptr;
		_device11 = nullptr;
		_onFault = nullptr;
		_superResolution.Retry();
		_nextSrSubmission = 0;
		_benchmarkDone = false;
		_benchmarks = {};
		return S_OK;
	}

	HRESULT D3D12Backend::Drain(std::uint32_t a_timeoutMs) noexcept
	{
		if (IsFaulted()) {
			return DXGI_ERROR_DEVICE_REMOVED;
		}
		const HRESULT hr = _queues.Drain(a_timeoutMs);
		if (FAILED(hr)) {
			Quarantine(std::format(
				"D3D12Backend::Drain failed (hr={:#010x}); falling back cleanly to D3D11.",
				static_cast<std::uint32_t>(hr)));
		}
		return hr;
	}

	void D3D12Backend::NotifyHostFramePresented(std::uint32_t a_presentFlags) noexcept
	{
		if (auto* hook = _device.RuntimeHook()) {
			hook->OnHostFramePresented(a_presentFlags);
		}
	}

	void D3D12Backend::NotifyHostResize() noexcept
	{
		if (auto* hook = _device.RuntimeHook()) {
			hook->OnHostResize();
		}
	}

	bool D3D12Backend::IsReady() const noexcept
	{
		return !IsFaulted() && _device.IsReady() && _queues.IsReady() &&
		       _descriptors.IsReady() && _shaderPipeline.IsReady();
	}

	void D3D12Backend::MarkQuarantined() noexcept
	{
		if (!_faulted.exchange(true, std::memory_order_acq_rel)) {
			_device.LogDeviceRemovedDiagnostics("D3D12Backend::MarkQuarantined");
			try {
				L->error("D3D11 device removed reason: {:#010x}",
					_device11 ? static_cast<std::uint32_t>(_device11->GetDeviceRemovedReason()) : 0u);
			} catch (...) {
			}
		}
		if (_onFault) {
			try {
				_onFault();
			} catch (...) {
			}
		}
	}

	void D3D12Backend::Quarantine(std::string_view a_reason) noexcept
	{
		const bool firstFailure = !IsFaulted();
		MarkQuarantined();
		if (firstFailure) {
			try {
				render::TemporalPipeline::Get().Quarantine(
					render::temporal::FailureDomain::kTransport,
					std::string(a_reason));
			} catch (...) {
			}
		}
	}

	void D3D12Backend::CreateSubmissions(
		d3d12::SubmissionRing& a_ring, std::string_view a_phase, d3d12::QueueType a_queue)
	{
		DX::ThrowIfFailed(_queues.CreateSubmissions(a_ring, a_phase, a_queue));
	}

	HRESULT D3D12Backend::AcquireSubmission(
		d3d12::SubmissionRing& a_ring, std::uint32_t& a_cursor, d3d12::SubmissionRecord*& a_record) noexcept
	{
		const HRESULT hr = _queues.AcquireSubmission(a_ring, a_cursor, a_record);
		if (FAILED(hr)) {
			Quarantine(std::format(
				"D3D12 submission slot could not retire safely (hr={:#010x}).",
				static_cast<std::uint32_t>(hr)));
		}
		return hr;
	}

	HRESULT D3D12Backend::JoinD3D11(d3d12::QueueType a_queue) noexcept
	{
		return _queues.JoinD3D11On(a_queue);
	}

	std::uint64_t D3D12Backend::SignalQueue12To11(
		std::uint64_t* a_outInternalFence, d3d12::QueueType a_queue)
	{
		std::uint64_t fence12To11 = 0;
		DX::ThrowIfFailed(_queues.Signal12To11(a_queue, fence12To11));
		std::uint64_t internalFence = 0;
		DX::ThrowIfFailed(_queues.SignalInternal(a_queue, internalFence));
		if (a_outInternalFence) {
			*a_outInternalFence = internalFence;
		}
		return fence12To11;
	}

	HRESULT D3D12Backend::TrySignalQueue12To11(
		std::uint64_t& a_outFence12To11,
		std::uint64_t* a_outInternalFence,
		d3d12::QueueType a_queue) noexcept
	{
		a_outFence12To11 = 0;
		if (a_outInternalFence) {
			*a_outInternalFence = 0;
		}
		HRESULT hr = _queues.Signal12To11(a_queue, a_outFence12To11);
		if (FAILED(hr)) {
			char msg[96]{};
			std::snprintf(msg, sizeof(msg), "D3D12 Signal12To11 failed (hr=0x%08X).", static_cast<unsigned>(hr));
			Quarantine(msg);
			return hr;
		}
		std::uint64_t internalFence = 0;
		hr = _queues.SignalInternal(a_queue, internalFence);
		if (FAILED(hr)) {
			char msg[96]{};
			std::snprintf(msg, sizeof(msg), "D3D12 SignalInternal failed (hr=0x%08X).", static_cast<unsigned>(hr));
			Quarantine(msg);
			return hr;
		}
		if (a_outInternalFence) {
			*a_outInternalFence = internalFence;
		}
		return S_OK;
	}

	HRESULT D3D12Backend::D3D11WaitsForQueue(
		std::uint64_t a_fence12To11Value, d3d12::QueueType a_queue) noexcept
	{
		return _queues.D3D11WaitFor12(a_fence12To11Value, a_queue);
	}

	std::unique_ptr<d3d12::SharedChannelTexture> D3D12Backend::CreateSharedChannelTexture(
		const D3D11_TEXTURE2D_DESC& a_desc,
		std::string_view a_name,
		d3d12::SharedOrigin a_origin,
		bool a_allocateBindlessDescriptors) const noexcept
	{
		if (!IsReady()) {
			return nullptr;
		}
		return d3d12::SharedChannelTexture::Create(
			_device11.get(),
			_device.Get(),
			a_desc,
			a_name,
			a_origin,
			a_allocateBindlessDescriptors ? const_cast<d3d12::D3D12Descriptors*>(&_descriptors) : nullptr,
			&BackendLogSink);
	}

	std::unique_ptr<cs::buffer::Texture2D> D3D12Backend::CreateSharedTexture2D(
		const D3D11_TEXTURE2D_DESC& a_desc,
		std::string_view a_name,
		d3d12::SharedOrigin a_origin) const noexcept
	{
		auto shared = CreateSharedChannelTexture(a_desc, a_name, a_origin, false);
		if (!shared || !shared->texture11) {
			return nullptr;
		}
		auto result = std::make_unique<cs::buffer::Texture2D>(shared->texture11.detach());
		result->srv = std::move(shared->srv11);
		result->uav = std::move(shared->uav11);
		result->rtv = std::move(shared->rtv11);
		result->resource12 = std::move(shared->resource12);
		return result;
	}

	std::uint32_t D3D12Backend::RefreshAdoptedGBufferTargets() noexcept
	{
		if (!IsReady()) {
			return 0;
		}
		using RT = RE::BSGraphics::RenderTargetID;
		constexpr std::array<std::pair<RT, std::string_view>, 5> kTargets{ { { RT::kGBufferAlbedoSpecular, "GBuffer/AlbedoSpecular" },
			{ RT::kGBufferNormal, "GBuffer/Normal" },
			{ RT::kGBufferEnvironment, "GBuffer/Environment" },
			{ RT::kGBufferMotionVectors, "GBuffer/MotionVectors" },
			{ RT::kGBufferAmbient, "GBuffer/AmbientMaterial" } } };

		std::uint32_t mask = 0;
		std::uint32_t count = 0;
		for (std::uint32_t i = 0; i < kTargets.size(); ++i) {
			auto* rawTex = engine::GetRenderTargetTexture(kTargets[i].first);
			if (!rawTex) {
				continue;
			}
			if (_adoptedGBufferSrc[i] != rawTex) {
				D3D11_TEXTURE2D_DESC gdesc{};
				rawTex->GetDesc(&gdesc);
				if (_adoptedGBuffer[i]) {
					_adoptedGBuffer[i]->RetireDeferred(
						_queues.DeferredRelease(), &_descriptors, NextRetireFenceValue());
					_adoptedGBuffer[i].reset();
				}
				_adoptedGBufferSrc[i] = rawTex;
				_adoptedGBuffer[i] = d3d12::SharedChannelTexture::AdoptD3D11(
					_device11.get(), _device.Get(), rawTex, kTargets[i].second, &_descriptors, &BackendLogSink);
				L->info("G-Buffer adopt [{}] '{}': tex={:p} {}x{} fmt={} bind={:#x} misc={:#x} adopted={}",
					i, kTargets[i].second, static_cast<const void*>(rawTex),
					gdesc.Width, gdesc.Height, static_cast<unsigned>(gdesc.Format),
					gdesc.BindFlags, gdesc.MiscFlags,
					_adoptedGBuffer[i] != nullptr && _adoptedGBuffer[i]->resource12 != nullptr);
			}
			if (_adoptedGBuffer[i] && _adoptedGBuffer[i]->resource12) {
				mask |= (1u << i);
				++count;
			}
		}
		_benchmarks.zeroCopyGbufferRtMask = mask;
		_benchmarks.zeroCopyGbufferRtCount = count;
		return count;
	}

	d3d12::SharedChannelTexture* D3D12Backend::GetAdoptedGBufferTarget(std::uint32_t a_index) const noexcept
	{
		return a_index < _adoptedGBuffer.size() ? _adoptedGBuffer[a_index].get() : nullptr;
	}

	temporal::ProviderResult D3D12Backend::EvaluateD3D12SuperResolution(
		temporal::ISuperResolutionProvider& a_provider,
		const temporal::SuperResolutionRequest& a_request)
	{
		bool submissionMayBeInFlight = false;
		const auto* recording = std::get_if<temporal::D3D11RecordingContext>(&a_request.recording);
		const auto alias = [](const temporal::GpuView& a_view) {
			const auto* view = std::get_if<temporal::D3D11GpuView>(&a_view);
			return view && view->resource && view->alias12 ?
			           temporal::D3D12GpuView{
						   .resource = view->alias12,
						   .state = view->alias12State
					   } :
			           temporal::D3D12GpuView{};
		};
		const auto color = alias(a_request.colorInput);
		const auto output = alias(a_request.privateOutput);
		const auto publication = alias(a_request.publicationOutput);
		const auto depth = alias(a_request.depth);
		const auto motion = alias(a_request.motionVectors);
		const auto reactive = alias(a_request.reactiveMask);
		const auto transparency = alias(a_request.transparencyCompositionMask);

		if (!IsReady() || !recording || !recording->context ||
			!color.resource || !output.resource || !depth.resource ||
			!motion.resource || !reactive.resource || !transparency.resource ||
			(a_request.postProcessSharpening && (!publication.resource || publication.resource == output.resource))) {
			return {
				.code = temporal::ProviderResultCode::kFailure,
				.hresult = E_INVALIDARG,
				.message = "D3D12 super resolution requires shared producer resources.",
				.failureDomain = temporal::FailureDomain::kSuperResolution
			};
		}

		try {
			d3d12::SubmissionRecord* submission = nullptr;
			DX::ThrowIfFailed(AcquireSubmission(_srSubmissions, _nextSrSubmission, submission));
			DX::ThrowIfFailed(JoinD3D11(d3d12::QueueType::kDirect));
			DX::ThrowIfFailed(submission->allocator->Reset());
			DX::ThrowIfFailed(submission->commandList->Reset(submission->allocator.get(), nullptr));

			auto* commandList = submission->commandList.get();
			auto* queue = _queues.DirectQueue();
			auto& timer = _queues.GpuTimer();
			timer.Begin(submission->timing);
			timer.BeginScope(commandList, submission->timing, "D3D12::SuperResolution");

			auto request = a_request;
			request.recording = temporal::D3D12RecordingContext{
				.commandList = commandList,
				.queue = queue,
				.slot = 0
			};
			request.colorInput = color;
			request.privateOutput = output;
			request.depth = depth;
			request.motionVectors = motion;
			request.reactiveMask = reactive;
			request.transparencyCompositionMask = transparency;

			timer.BeginScope(commandList, submission->timing, "D3D12::SuperResolution/Provider");
			auto providerResult = a_provider.Record(request);
			timer.EndScope(commandList, submission->timing, "D3D12::SuperResolution/Provider");

			if (!providerResult.Succeeded()) {
				DX::ThrowIfFailed(commandList->Close());
				if (providerResult.code == temporal::ProviderResultCode::kFailure &&
					providerResult.failureDomain == temporal::FailureDomain::kNone) {
					providerResult.failureDomain = temporal::FailureDomain::kSuperResolution;
				}
				return providerResult;
			}
			if (providerResult.workState != temporal::ProviderWorkState::kRecorded) {
				DX::ThrowIfFailed(commandList->Close());
				return {
					.code = temporal::ProviderResultCode::kFailure,
					.message = "The D3D12 super-resolution provider did not report recorded work.",
					.failureDomain = temporal::FailureDomain::kSuperResolution
				};
			}

			if (a_request.postProcessSharpening) {
				timer.BeginScope(commandList, submission->timing, "D3D12::SuperResolution/Sharpen");
				const bool sharpened = _rcas.RecordSharpen(
					commandList,
					submission->postProcessDescriptors,
					output.resource, output.state,
					publication.resource, publication.state,
					a_request.outputWidth, a_request.outputHeight,
					a_request.postProcessSharpness);
				timer.EndScope(commandList, submission->timing, "D3D12::SuperResolution/Sharpen");
				if (!sharpened) {
					DX::ThrowIfFailed(commandList->Close());
					return {
						.code = temporal::ProviderResultCode::kFailure,
						.message = "Native D3D12 RCAS recording failed.",
						.failureDomain = temporal::FailureDomain::kSuperResolution
					};
				}
				providerResult.publicationOutputReady = true;
			}

			// Enforce explicit COMMON state before D3D11 reads the shared output.
			const auto& finalOut = providerResult.publicationOutputReady ? publication : output;
			if (finalOut.resource && finalOut.state != D3D12_RESOURCE_STATE_COMMON) {
				const auto toCommon = MakeTransition(finalOut.resource, finalOut.state, D3D12_RESOURCE_STATE_COMMON);
				commandList->ResourceBarrier(1, &toCommon);
			}

			timer.EndScope(commandList, submission->timing, "D3D12::SuperResolution");
			timer.Resolve(commandList, submission->timing);
			DX::ThrowIfFailed(commandList->Close());

			ID3D12CommandList* lists[]{ commandList };
			queue->ExecuteCommandLists(1, lists);
			submissionMayBeInFlight = true;

			std::uint64_t internalFence = 0;
			const std::uint64_t d3d12To11 = SignalQueue12To11(&internalFence);
			submission->completionInternalFence = internalFence;
			timer.Commit(submission->timing);

			providerResult.workState = temporal::ProviderWorkState::kSubmitted;
			providerResult.outputFence = d3d12To11;
			return providerResult;
		} catch (const winrt::hresult_error& e) {
			const auto error = static_cast<HRESULT>(e.code());
			MarkQuarantined();
			L->error("D3D12 super-resolution submission failed: {}", winrt::to_string(e.message()));
			return {
				.code = temporal::ProviderResultCode::kFailure,
				.hresult = error,
				.message = "D3D12 super-resolution submission failed.",
				.failureDomain = temporal::FailureDomain::kTransport,
				.workState = submissionMayBeInFlight ? temporal::ProviderWorkState::kSubmitted : temporal::ProviderWorkState::kNone
			};
		} catch (const std::exception& e) {
			MarkQuarantined();
			L->error("D3D12 super-resolution submission failed: {}", e.what());
			return {
				.code = temporal::ProviderResultCode::kFailure,
				.message = e.what(),
				.failureDomain = temporal::FailureDomain::kTransport,
				.workState = submissionMayBeInFlight ? temporal::ProviderWorkState::kSubmitted : temporal::ProviderWorkState::kNone
			};
		}
	}

	bool D3D12Backend::RunChannelMicroBenchmark() noexcept
	{
		try {
			if (_benchmarkDone || !IsReady()) {
				return _benchmarks.smokeVerified;
			}
			_benchmarkDone = true;
			_benchmarks.executed = true;
			_benchmarks.streamlineDevice5Verified =
				_device.Capabilities().device5Available && _device.Capabilities().commandList4Available;
			(void)RefreshAdoptedGBufferTargets();

			auto* pso = _shaderPipeline.LoadComputePSO("ChannelSmokeCS");
			if (!pso || !_shaderPipeline.HasBindlessRootSignature()) {
				L->warn("D3D12 Phase D0 smoke shader unavailable (bindless={}); skipping live micro-benchmark",
					_shaderPipeline.HasBindlessRootSignature());
				return false;
			}

			// 1. Small 64x64 bit-accurate 11 -> 12 SM6.6 Bindless -> 11 verification + Fence round-trip timing.
			D3D11_TEXTURE2D_DESC smokeDesc{};
			smokeDesc.Width = 64;
			smokeDesc.Height = 64;
			smokeDesc.MipLevels = 1;
			smokeDesc.ArraySize = 1;
			smokeDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			smokeDesc.SampleDesc.Count = 1;
			smokeDesc.Usage = D3D11_USAGE_DEFAULT;
			smokeDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;

			auto src11 = CreateSharedChannelTexture(smokeDesc, "D3D12Bench/SmokeSrc", d3d12::SharedOrigin::kD3D11, true);
			auto dst12 = CreateSharedChannelTexture(smokeDesc, "D3D12Bench/SmokeDst", d3d12::SharedOrigin::kD3D12, true);
			_benchmarks.d3d12OriginSupported = (dst12 != nullptr);
			if (!dst12) {
				dst12 = CreateSharedChannelTexture(smokeDesc, "D3D12Bench/SmokeDst11", d3d12::SharedOrigin::kD3D11, true);
			}
			if (!src11 || !dst12 || src11->srvIndex12 == d3d12::kInvalidDescriptorIndex ||
				dst12->uavIndex12 == d3d12::kInvalidDescriptorIndex) {
				L->error("D3D12 Phase D0 smoke benchmark failed to allocate shared textures");
				return false;
			}

			const float clearVal[4]{ 0.5f, 0.25f, 0.75f, 1.0f };
			constexpr int kWarmup = 2;
			constexpr int kMeasure = 5;
			std::vector<double> cpuSamples;
			std::vector<double> gpuSamples;

			for (int iter = 0; iter < kWarmup + kMeasure; ++iter) {
				d3d12::FrameCommandContext* frame = nullptr;
				if (FAILED(_queues.BeginFrameSlot(frame)) || !frame) {
					break;
				}
				_descriptors.BeginFrameSlot(frame->slot);
				_context11->ClearRenderTargetView(src11->rtv11.get(), clearVal);

				const auto t0 = std::chrono::steady_clock::now();
				if (FAILED(JoinD3D11(d3d12::QueueType::kDirect)) ||
					FAILED(frame->directAllocator->Reset()) ||
					FAILED(frame->directList->Reset(frame->directAllocator.get(), pso))) {
					break;
				}

				auto* list = frame->directList.get();
				auto& timer = _queues.GpuTimer();
				timer.Begin(frame->directTiming, true);
				timer.BeginScope(list, frame->directTiming, "D3D12::D0Smoke");

				{
					d3d12::InteropBatchScope batch(list);
					batch.Use(*src11, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					batch.Use(*dst12, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

					_descriptors.BindGlobalHeaps(list);
					list->SetComputeRootSignature(_shaderPipeline.BindlessComputeRootSignature());
					const std::uint32_t rootConsts[4]{ src11->srvIndex12, dst12->uavIndex12, smokeDesc.Width, smokeDesc.Height };
					list->SetComputeRoot32BitConstants(d3d12::D3D12ShaderPipeline::kRootConstants, 4, rootConsts, 0);
					list->Dispatch((smokeDesc.Width + 7) / 8, (smokeDesc.Height + 7) / 8, 1);
					batch.End();
				}

				timer.EndScope(list, frame->directTiming, "D3D12::D0Smoke");
				timer.Resolve(list, frame->directTiming);
				if (FAILED(list->Close())) {
					break;
				}

				ID3D12CommandList* lists[]{ list };
				_queues.DirectQueue()->ExecuteCommandLists(1, lists);
				std::uint64_t internalFence = 0;
				std::uint64_t fence12To11 = 0;
				if (FAILED(TrySignalQueue12To11(fence12To11, &internalFence))) {
					break;
				}
				frame->completionInternalFence = internalFence;
				timer.Commit(frame->directTiming);
				(void)D3D11WaitsForQueue(fence12To11);
				const auto t1 = std::chrono::steady_clock::now();

				if (FAILED(_queues.WaitInternalBounded(internalFence))) {
					break;
				}
				std::vector<d3d12::GpuTimingSample> samples;
				timer.Collect(frame->directTiming, &samples);
				if (iter >= kWarmup) {
					cpuSamples.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
					for (const auto& s : samples) {
						if (s.name == "D3D12::D0Smoke") {
							gpuSamples.push_back(s.milliseconds);
						}
					}
				}
			}

			// Read back pixel (0,0) via D3D11 staging to verify exact SM6.6 output:
			// expected = (0.5*0.5+0.25=0.5, 0.25*0.25+0.5=0.5625, 0.75+0.125=0.875, 1.0)
			D3D11_TEXTURE2D_DESC stageDesc = smokeDesc;
			stageDesc.Usage = D3D11_USAGE_STAGING;
			stageDesc.BindFlags = 0;
			stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			stageDesc.MiscFlags = 0;
			winrt::com_ptr<ID3D11Texture2D> staging;
			if (SUCCEEDED(_device11->CreateTexture2D(&stageDesc, nullptr, staging.put())) && staging) {
				_context11->CopyResource(staging.get(), dst12->texture11.get());
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(_context11->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
					const auto* px = static_cast<const std::uint16_t*>(mapped.pData);
					// IEEE 754 binary16 bit patterns: 0.5=0x3800, 0.5625=0x3880, 0.875=0x3B00, 1.0=0x3C00
					_benchmarks.smokeVerified =
						(px[0] == 0x3800u && px[1] == 0x3880u && px[2] == 0x3B00u && px[3] == 0x3C00u);
					_context11->Unmap(staging.get(), 0);
				}
			}

			// 2. Compare D3D11-created vs D3D12-created 1920x1080 copy bandwidth on D3D12.
			auto benchCopyOrigin = [&](d3d12::SharedOrigin a_origin) -> double {
				D3D11_TEXTURE2D_DESC hdDesc = smokeDesc;
				hdDesc.Width = 1920;
				hdDesc.Height = 1080;
				hdDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				auto a = CreateSharedChannelTexture(hdDesc, "D3D12Bench/CopyA", a_origin, false);
				auto b = CreateSharedChannelTexture(hdDesc, "D3D12Bench/CopyB", a_origin, false);
				if (!a || !b) {
					return -1.0;
				}
				double bestMs = -1.0;
				for (int i = 0; i < 3; ++i) {
					d3d12::FrameCommandContext* frame = nullptr;
					if (FAILED(_queues.BeginFrameSlot(frame)) || !frame ||
						FAILED(frame->directAllocator->Reset()) ||
						FAILED(frame->directList->Reset(frame->directAllocator.get(), nullptr))) {
						break;
					}
					auto* list = frame->directList.get();
					auto& timer = _queues.GpuTimer();
					timer.Begin(frame->directTiming, true);
					timer.BeginScope(list, frame->directTiming, "D3D12::D0CopyBench");
					{
						d3d12::InteropBatchScope batch(list);
						batch.Use(*a, D3D12_RESOURCE_STATE_COPY_SOURCE);
						batch.Use(*b, D3D12_RESOURCE_STATE_COPY_DEST);
						list->CopyResource(b->resource12.get(), a->resource12.get());
						batch.End();
					}
					timer.EndScope(list, frame->directTiming, "D3D12::D0CopyBench");
					timer.Resolve(list, frame->directTiming);
					(void)list->Close();
					ID3D12CommandList* lists[]{ list };
					_queues.DirectQueue()->ExecuteCommandLists(1, lists);
					std::uint64_t fence = 0;
					(void)_queues.SignalInternal(d3d12::QueueType::kDirect, fence);
					frame->completionInternalFence = fence;
					timer.Commit(frame->directTiming);
					(void)_queues.WaitInternalBounded(fence);
					std::vector<d3d12::GpuTimingSample> samples;
					timer.Collect(frame->directTiming, &samples);
					for (const auto& s : samples) {
						if (s.name == "D3D12::D0CopyBench" && (bestMs < 0.0 || s.milliseconds < bestMs)) {
							bestMs = s.milliseconds;
						}
					}
				}
				a->RetireDeferred(_queues.DeferredRelease(), &_descriptors, _queues.LatestInternalFence());
				b->RetireDeferred(_queues.DeferredRelease(), &_descriptors, _queues.LatestInternalFence());
				return bestMs;
			};

			_benchmarks.d3d11CreatedCopyGpuMs = benchCopyOrigin(d3d12::SharedOrigin::kD3D11);
			_benchmarks.d3d12CreatedCopyGpuMs = benchCopyOrigin(d3d12::SharedOrigin::kD3D12);

			src11->RetireDeferred(_queues.DeferredRelease(), &_descriptors, _queues.LatestInternalFence());
			dst12->RetireDeferred(_queues.DeferredRelease(), &_descriptors, _queues.LatestInternalFence());
			_queues.ReclaimDeferred();

			auto median = [](std::vector<double>& v) -> double {
				if (v.empty()) {
					return 0.0;
				}
				std::sort(v.begin(), v.end());
				return v[v.size() / 2];
			};
			_benchmarks.fenceRoundTripCpuMs = median(cpuSamples);
			_benchmarks.smokeComputeGpuMs = median(gpuSamples);
			_benchmarks.summary = std::format(
				"D3D12 D0 MicroBench: smokeVerified={} fenceRoundTripCpu={:.3f}ms smokeGpu={:.3f}ms "
				"copy1080p(D3D11Origin={:.3f}ms D3D12Origin={:.3f}ms) gbufferZeroCopy={}/4(mask={:#x}) "
				"canonicalDepthShared={} dev5+cl4={}",
				_benchmarks.smokeVerified,
				_benchmarks.fenceRoundTripCpuMs,
				_benchmarks.smokeComputeGpuMs,
				_benchmarks.d3d11CreatedCopyGpuMs,
				_benchmarks.d3d12CreatedCopyGpuMs,
				_benchmarks.zeroCopyGbufferRtCount,
				_benchmarks.zeroCopyGbufferRtMask,
				_benchmarks.canonicalDepthShared,
				_benchmarks.streamlineDevice5Verified);
			L->info("{}", _benchmarks.summary);
			return _benchmarks.smokeVerified;
		} catch (const std::exception& e) {
			L->error("D3D12Backend::RunChannelMicroBenchmark failed with exception: {}", e.what());
			return false;
		} catch (...) {
			L->error("D3D12Backend::RunChannelMicroBenchmark failed with unknown exception.");
			return false;
		}
	}
}  // namespace cs::render
