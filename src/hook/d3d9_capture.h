#pragma once
// Direct3D 9 and 9Ex capture. Part of capture_hook.cpp, included inside its namespace.
//
// Direct3D 9 has no fences and no NT handles, so its frames go through a small D3D11 device of
// our own in the same process, which feeds the same FastSender as a D3D11 application:
//   9Ex:   back buffer -StretchRect-> shared texture, opened by our D3D11 device -> slot
//   plain: back buffer -StretchRect-> render target -GetRenderTargetData (after Present)-> system memory
//          -worker thread-> D3D11 texture -> slot. Plain devices cannot share textures.
// An event query tells when the GPU has finished a copy. It is only ever polled. The D3D9 device
// belongs to the application's render thread: the worker thread touches D3D11 objects and the
// memory of locked surfaces, nothing else.

#include "opaque_alpha_ps.h"
#include "opaque_alpha_vs.h"

struct D3d9Sender {
	static constexpr int kCopies = 4; // three frames queued on the GPU and one with the worker
	static constexpr DWORD kStreamTimeoutMs = 500;
	static constexpr DWORD kRetryMs = 1000;

	enum State { kFree, kCopying, kHanded, kUsed };
	struct Copy {
		std::atomic<int> state{ kFree };
		unsigned long long order = 0;
		IDirect3DTexture9 *texture = nullptr;
		IDirect3DSurface9 *surface = nullptr; // level 0 of the texture, or a system memory surface
		IDirect3DQuery9 *query = nullptr;
		HANDLE shared = nullptr;
		D3DLOCKED_RECT bits = {};
		bool locked = false;
		ID3D11Texture2D *opened = nullptr;
		ID3D11RenderTargetView *opened_view = nullptr;
		UINT64 done_value = 0;
	};

	// Everything that lives on one D3D9 device. Only calls made on that device may release it.
	struct Objects {
		IDirect3DDevice9 *device = nullptr;
		ULONG own_refs = 0; // references these objects hold on the device
		IDirect3DTexture9 *resolve_texture = nullptr;
		IDirect3DSurface9 *resolve = nullptr;
		Copy copies[kCopies];
		Copy *readback = nullptr; // to be filled from `resolve` after this Present
		bool shared = false;
		UINT width = 0, height = 0;
	};

	// ---- application's render thread, guarded by g_in_send ----
	Objects *objects = nullptr;
	std::vector<Objects *> orphans; // of devices that are no longer captured
	std::atomic<IDirect3DDevice9 *> device{ nullptr }; // of `objects`
	std::atomic<int> orphan_count{ 0 };
	std::atomic<bool> share_failed{ false };
	std::atomic<bool> bridge_failed{ false };
	unsigned long long order = 0;
	bool failed_before = false;
	DWORD failed_tick = 0;
	const void *stream_chain = nullptr;
	HWND stream_window = nullptr;
	UINT64 stream_area = 0;
	std::atomic<DWORD> stream_tick{ 0 };
	LUID luid = {};
	HMONITOR monitor = nullptr;
	double before_us = 0.0;
	std::atomic<LONG64> game_ns{ 0 };

	// ---- worker thread, or any thread that holds the lock ----
	CRITICAL_SECTION lock;
	HANDLE wake = nullptr;
	HANDLE worker = nullptr;
	HANDLE copied = nullptr;
	ID3D11Device *bridge = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	ID3D11DeviceContext4 *ctx4 = nullptr;
	ID3D11Fence *done = nullptr;
	UINT64 done_next = 0;
	ID3D11VertexShader *vs = nullptr;
	ID3D11PixelShader *ps = nullptr;
	ID3D11BlendState *alpha_only = nullptr;
	ID3D11Texture2D *upload = nullptr;
	ID3D11Texture2D *uploaded = nullptr;
	ID3D11RenderTargetView *uploaded_view = nullptr;
	LUID bridge_luid = {};
	HMONITOR bridge_monitor = nullptr;
	spoutDX *spout = nullptr;
	FastSender sender;
	bool logged_first = false;

	D3d9Sender() {
		InitializeCriticalSection(&lock);
		sender.skip_unread = true;
	}

	template <typename T>
	static void drop(T *&object) {
		if (object) object->Release();
		object = nullptr;
	}

	bool is_streaming() const { return stream_area && GetTickCount() - stream_tick.load() < kStreamTimeoutMs * 2; }

	// ---- D3D11 side ------------------------------------------------------------------------

	IDXGIAdapter1 *find_adapter() const {
		IDXGIFactory1 *factory = nullptr;
		if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory))) return nullptr;
		IDXGIAdapter1 *adapter = nullptr, *found = nullptr;
		for (UINT i = 0; !found && factory->EnumAdapters1(i, &adapter) == S_OK; i++) {
			DXGI_ADAPTER_DESC1 desc;
			adapter->GetDesc1(&desc);
			bool match = false;
			if (luid.LowPart || luid.HighPart) {
				match = desc.AdapterLuid.LowPart == luid.LowPart && desc.AdapterLuid.HighPart == luid.HighPart;
			} else {
				IDXGIOutput *output = nullptr;
				for (UINT k = 0; !match && adapter->EnumOutputs(k, &output) == S_OK; k++) {
					DXGI_OUTPUT_DESC od;
					match = SUCCEEDED(output->GetDesc(&od)) && od.Monitor == monitor;
					output->Release();
				}
			}
			if (match) found = adapter;
			else adapter->Release();
		}
		factory->Release();
		return found;
	}

	bool open_bridge() {
		if (bridge) return true;
		IDXGIAdapter1 *adapter = find_adapter();
		HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
				D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &bridge, nullptr, &ctx);
		if (adapter) adapter->Release();
		ID3D11Device5 *dev5 = nullptr;
		if (SUCCEEDED(hr)) hr = bridge->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5);
		if (SUCCEEDED(hr)) hr = ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4);
		if (SUCCEEDED(hr)) hr = dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&done);
		drop(dev5);
		if (SUCCEEDED(hr)) hr = bridge->CreateVertexShader(g_opaque_alpha_vs, sizeof(g_opaque_alpha_vs), nullptr, &vs);
		if (SUCCEEDED(hr)) hr = bridge->CreatePixelShader(g_opaque_alpha_ps, sizeof(g_opaque_alpha_ps), nullptr, &ps);
		D3D11_BLEND_DESC blend = {};
		blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
		if (SUCCEEDED(hr)) hr = bridge->CreateBlendState(&blend, &alpha_only);
		if (FAILED(hr)) {
			log_line("Direct3D 9: no D3D11 device to share the frames with, hr=0x%08lx", (unsigned long)hr);
			close_bridge();
			return false;
		}
		done_next = 0;
		bridge_luid = luid;
		bridge_monitor = monitor;
		ctx->VSSetShader(vs, nullptr, 0);
		ctx->PSSetShader(ps, nullptr, 0);
		ctx->OMSetBlendState(alpha_only, nullptr, 0xFFFFFFFF);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		if (g_transport & kSendSpout) {
			spout = new spoutDX();
			if (spout->OpenDirectX11(bridge)) {
				spout->SetSenderName(g_sender_name.c_str());
			} else {
				log_line("spoutDX::OpenDirectX11 failed - Spout transport off");
				delete spout;
				spout = nullptr;
			}
		}
		return true;
	}

	void close_bridge() {
		close_opened();
		sender.close();
		if (spout) {
			spout->ReleaseSender();
			spout->CloseDirectX11();
			delete spout;
			spout = nullptr;
		}
		drop(alpha_only);
		drop(ps);
		drop(vs);
		drop(done);
		drop(ctx4);
		drop(ctx);
		drop(bridge);
	}

	void close_opened() {
		if (objects) {
			for (Copy &c : objects->copies) {
				drop(c.opened_view);
				drop(c.opened);
			}
		}
		drop(uploaded_view);
		drop(uploaded);
		drop(upload);
	}

	bool open_shared(Copy &c) {
		if (c.opened) return true;
		HRESULT hr = bridge->OpenSharedResource(c.shared, __uuidof(ID3D11Texture2D), (void **)&c.opened);
		if (SUCCEEDED(hr)) hr = bridge->CreateRenderTargetView(c.opened, nullptr, &c.opened_view);
		if (SUCCEEDED(hr)) return true;
		log_line("Direct3D 9Ex: opening the shared texture in D3D11 failed hr=0x%08lx, using system memory", (unsigned long)hr);
		share_failed = true;
		return false;
	}

	bool upload_bits(const Objects &o, const Copy &c) {
		if (!uploaded_view) {
			D3D11_TEXTURE2D_DESC d = {};
			d.Width = o.width;
			d.Height = o.height;
			d.MipLevels = d.ArraySize = 1;
			d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			d.SampleDesc.Count = 1;
			d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			HRESULT hr = bridge->CreateTexture2D(&d, nullptr, &uploaded);
			if (SUCCEEDED(hr)) hr = bridge->CreateRenderTargetView(uploaded, nullptr, &uploaded_view);
			d.Usage = D3D11_USAGE_DYNAMIC;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (SUCCEEDED(hr)) hr = bridge->CreateTexture2D(&d, nullptr, &upload);
			if (FAILED(hr)) {
				log_line("Direct3D 9: upload textures failed hr=0x%08lx", (unsigned long)hr);
				close_opened();
				return false;
			}
		}
		D3D11_MAPPED_SUBRESOURCE m;
		if (FAILED(ctx->Map(upload, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
		for (UINT y = 0; y < o.height; y++)
			memcpy((uint8_t *)m.pData + (size_t)y * m.RowPitch, (const uint8_t *)c.bits.pBits + (ptrdiff_t)y * c.bits.Pitch, (size_t)o.width * 4);
		ctx->Unmap(upload, 0);
		ctx->CopyResource(uploaded, upload);
		return true;
	}

	// For receivers that sync on the CPU, which would otherwise see the frame with the next one.
	void complete_now() {
		if (done->GetCompletedValue() < done_next) {
			if (FAILED(done->SetEventOnCompletion(done_next, copied)) || WaitForSingleObject(copied, 20) != WAIT_OBJECT_0) return;
		}
		if (done->GetCompletedValue() >= done_next && sender.hdr->latest_slot >= 0)
			InterlockedExchange(&sender.hdr->complete_slot, sender.hdr->latest_slot);
	}

	void publish(const Objects &o, Copy &c) {
		if (!open_bridge()) {
			bridge_failed = true;
			return;
		}
		if (o.shared ? !open_shared(c) : !upload_bits(o, c)) return;
		ID3D11Texture2D *source = o.shared ? c.opened : uploaded;
		ID3D11RenderTargetView *view = o.shared ? c.opened_view : uploaded_view;
		// Windows ignores the alpha of a D3D9 back buffer, and games leave anything in it.
		D3D11_VIEWPORT vp = { 0, 0, (float)o.width, (float)o.height, 0, 1 };
		ctx->RSSetViewports(1, &vp);
		ctx->OMSetRenderTargets(1, &view, nullptr);
		ctx->Draw(3, 0);
		ID3D11RenderTargetView *none = nullptr;
		ctx->OMSetRenderTargets(1, &none, nullptr);

		D3D11_TEXTURE2D_DESC desc;
		source->GetDesc(&desc);
		bool sent = true;
		if (g_transport & kSendFast) {
			sent = sender.copy(bridge, ctx, g_sender_name, source, desc);
			sender.game_ns = game_ns.load();
			sender.publish();
		}
		if (spout) sent = spout->SendTexture(source) && sent;
		ctx4->Signal(done, ++done_next);
		ctx->Flush();
		c.done_value = done_next;
		if (sender.hdr && sender.hdr->reader_cpu_sync) complete_now();
		if (!sent && !logged_first) log_line("Direct3D 9: sending the frame failed");
		if (!logged_first) {
			log_line("Direct3D 9: first frame sent as \"%s\" via%s%s, %s", g_sender_name.c_str(), (g_transport & kSendFast) ? " shared textures" : "",
					spout ? " spout" : "", o.shared ? "GPU copies only" : "through system memory");
			logged_first = true;
		}
	}

	static DWORD WINAPI worker_main(LPVOID self) {
		((D3d9Sender *)self)->work();
		return 0;
	}

	void work() {
		for (;;) {
			WaitForSingleObject(wake, INFINITE);
			EnterCriticalSection(&lock);
			while (objects) {
				Copy *newest = nullptr;
				for (Copy &c : objects->copies)
					if (c.state == kHanded && (!newest || c.order > newest->order)) newest = &c;
				if (!newest) break;
				publish(*objects, *newest);
				for (Copy &c : objects->copies)
					if (c.state == kHanded && c.order <= newest->order) c.state = kUsed;
			}
			LeaveCriticalSection(&lock);
		}
	}

	// ---- D3D9 side, on the application's render thread ----------------------------------------

	void destroy(Objects *o) {
		for (Copy &c : o->copies) {
			if (c.locked) c.surface->UnlockRect();
			drop(c.query);
			drop(c.surface);
		}
		drop(o->resolve);
		// The last of these can be the final reference to the device.
		for (Copy &c : o->copies) drop(c.texture);
		drop(o->resolve_texture);
		delete o;
	}

	// Takes `objects` away from the worker thread.
	Objects *detach() {
		EnterCriticalSection(&lock);
		close_opened();
		Objects *o = objects;
		objects = nullptr;
		device = nullptr;
		LeaveCriticalSection(&lock);
		return o;
	}

	void release_objects() {
		if (Objects *o = detach()) destroy(o);
	}

	void release_orphans_of(IDirect3DDevice9 *dev) {
		for (size_t i = orphans.size(); i-- > 0;) {
			Objects *o = orphans[i];
			if (o->device != dev) continue;
			orphans.erase(orphans.begin() + i);
			orphan_count--;
			destroy(o);
		}
	}

	ULONG refs_held_on(IDirect3DDevice9 *dev) const {
		ULONG refs = objects && objects->device == dev ? objects->own_refs : 0;
		for (Objects *o : orphans)
			if (o->device == dev) refs += o->own_refs;
		return refs;
	}

	// For threads that must not touch the D3D9 device.
	void abandon() {
		if (Objects *o = detach()) {
			orphans.push_back(o);
			orphan_count++;
		}
		EnterCriticalSection(&lock);
		close_bridge();
		LeaveCriticalSection(&lock);
		stream_area = 0;
		logged_first = false;
	}

	void read_adapter(IDirect3DDevice9 *dev) {
		luid = {};
		monitor = nullptr;
		D3DDEVICE_CREATION_PARAMETERS cp = {};
		IDirect3D9 *d3d = nullptr;
		if (FAILED(dev->GetCreationParameters(&cp)) || FAILED(dev->GetDirect3D(&d3d))) return;
		monitor = d3d->GetAdapterMonitor(cp.AdapterOrdinal);
		IDirect3D9Ex *ex = nullptr;
		if (SUCCEEDED(d3d->QueryInterface(__uuidof(IDirect3D9Ex), (void **)&ex))) {
			ex->GetAdapterLUID(cp.AdapterOrdinal, &luid);
			ex->Release();
		}
		d3d->Release();
	}

	bool create_objects(IDirect3DDevice9 *dev, const D3DSURFACE_DESC &back) {
		read_adapter(dev);
		EnterCriticalSection(&lock);
		if (bridge && (memcmp(&luid, &bridge_luid, sizeof(luid)) != 0 || monitor != bridge_monitor)) close_bridge();
		LeaveCriticalSection(&lock);

		IDirect3DDevice9Ex *ex = nullptr;
		bool is_ex = SUCCEEDED(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), (void **)&ex));
		if (ex) ex->Release();
		dev->AddRef();
		ULONG refs = dev->Release();

		Objects *o = new Objects;
		o->device = dev;
		o->width = back.Width;
		o->height = back.Height;
		o->shared = is_ex && !share_failed.load();
		const UINT width = o->width, height = o->height;
		HRESULT hr = S_OK;
		if (o->shared) {
			for (Copy &c : o->copies) {
				hr = dev->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &c.texture, &c.shared);
				if (SUCCEEDED(hr)) hr = c.texture->GetSurfaceLevel(0, &c.surface);
				if (FAILED(hr) || !c.shared) {
					log_line("Direct3D 9Ex: shared texture failed hr=0x%08lx, using system memory", (unsigned long)hr);
					share_failed = true;
					destroy(o);
					return false;
				}
			}
		} else {
			hr = dev->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &o->resolve_texture, nullptr);
			if (SUCCEEDED(hr)) hr = o->resolve_texture->GetSurfaceLevel(0, &o->resolve);
			for (Copy &c : o->copies)
				if (SUCCEEDED(hr)) hr = dev->CreateOffscreenPlainSurface(width, height, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &c.surface, nullptr);
		}
		for (Copy &c : o->copies)
			if (SUCCEEDED(hr)) hr = dev->CreateQuery(D3DQUERYTYPE_EVENT, &c.query);
		if (FAILED(hr)) {
			log_failure("creating the copy surfaces", hr);
			destroy(o);
			return false;
		}
		dev->AddRef();
		o->own_refs = dev->Release() - refs;
		EnterCriticalSection(&lock);
		objects = o;
		device = dev;
		LeaveCriticalSection(&lock);
		log_line("Direct3D 9%s device %p: back buffer %ux%u fmt=%d samples=%d, %s", is_ex ? "Ex" : "", dev, width, height, (int)back.Format,
				(int)back.MultiSampleType, o->shared ? "shared textures" : "copies through system memory");
		return true;
	}

	void log_failure(const char *what, HRESULT hr) {
		if (!failed_before) log_line("Direct3D 9: %s failed hr=0x%08lx, trying again every second", what, (unsigned long)hr);
		failed_before = true;
		failed_tick = GetTickCount();
	}

	// Takes the newest finished copy to the worker and frees the ones it is done with.
	// Returns true while a copy is still running on the GPU.
	bool poll() {
		if (!objects) return false;
		const bool shared = objects->shared;
		for (Copy &c : objects->copies) {
			if (c.state != kUsed) continue;
			if (c.locked) {
				c.surface->UnlockRect();
				c.locked = false;
			}
			if (!shared || !done || done->GetCompletedValue() >= c.done_value) c.state = kFree;
		}
		Copy *newest = nullptr;
		bool running = false;
		for (Copy &c : objects->copies) {
			if (c.state != kCopying || (newest && c.order < newest->order)) continue;
			HRESULT hr = c.query->GetData(nullptr, 0, 0);
			if (hr == S_OK) {
				newest = &c;
			} else if (hr == S_FALSE) {
				running = true;
			} else {
				release_objects(); // device lost
				return false;
			}
		}
		if (!newest) return running;
		for (Copy &c : objects->copies)
			if (c.state == kCopying && c.order < newest->order) c.state = kFree;
		if (!shared) {
			if (FAILED(newest->surface->LockRect(&newest->bits, nullptr, D3DLOCK_READONLY))) {
				newest->state = kFree;
				return running;
			}
			newest->locked = true;
		}
		newest->state = kHanded;
		SetEvent(wake);
		return running;
	}

	// With several swap chains or windows, the one with the largest picture is captured.
	bool choose_stream(const void *chain, HWND window, UINT64 area) {
		DWORD now = GetTickCount();
		bool same = chain == stream_chain && window == stream_window;
		if (!same && stream_area && now - stream_tick.load() < kStreamTimeoutMs && area <= stream_area) return false;
		if (!same) log_line("Direct3D 9: capturing swap chain %p, window %p", chain, window);
		stream_chain = chain;
		stream_window = window;
		stream_area = area;
		stream_tick = now;
		return true;
	}

	// Returns true when this Present belongs to the captured stream.
	bool capture(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain, HWND window) {
		IDirect3DSurface9 *back = nullptr;
		if (FAILED(chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back) return false;
		D3DSURFACE_DESC desc = {};
		back->GetDesc(&desc);
		bool ours = choose_stream(chain, window, (UINT64)desc.Width * desc.Height);
		if (ours && !bridge_failed.load()) copy_back_buffer(dev, back, desc);
		back->Release();
		return ours;
	}

	void copy_back_buffer(IDirect3DDevice9 *dev, IDirect3DSurface9 *back, const D3DSURFACE_DESC &desc) {
		if (objects && (desc.Width != objects->width || desc.Height != objects->height || (objects->shared && share_failed.load()))) release_objects();
		if (!objects) {
			if (failed_before && GetTickCount() - failed_tick < kRetryMs) return;
			if (!create_objects(dev, desc)) return;
		}
		if (!worker) {
			wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			copied = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			worker = CreateThread(nullptr, 0, worker_main, this, 0, nullptr);
		}
		poll();
		if (!objects) return;
		Copy *free_copy = nullptr;
		for (Copy &c : objects->copies)
			if (c.state == kFree) free_copy = &c;
		if (!free_copy) {
			if (sender.hdr) InterlockedIncrement64(&sender.hdr->skipped_frames);
			return;
		}
		HRESULT hr = dev->StretchRect(back, nullptr, objects->shared ? free_copy->surface : objects->resolve, nullptr, D3DTEXF_NONE);
		if (SUCCEEDED(hr) && objects->shared) hr = free_copy->query->Issue(D3DISSUE_END);
		if (FAILED(hr)) {
			log_failure("copying the back buffer", hr);
			release_objects();
			return;
		}
		failed_before = false;
		free_copy->order = ++order;
		if (objects->shared) free_copy->state = kCopying;
		else objects->readback = free_copy;
	}

	// GetRenderTargetData in front of Present makes Present wait for it: 5 ms instead of 0.4 ms.
	// Behind it, flushed on its own, it costs the application nothing but the calls.
	void start_readback() {
		if (!objects || !objects->readback) return;
		Copy *c = objects->readback;
		objects->readback = nullptr;
		if (FAILED(objects->device->GetRenderTargetData(objects->resolve, c->surface)) || FAILED(c->query->Issue(D3DISSUE_END))) return;
		c->query->GetData(nullptr, 0, D3DGETDATA_FLUSH);
		c->state = kCopying;
	}
};
D3d9Sender g_d3d9;

// Present calls PresentEx or the swap chain's Present in some versions of the runtime.
thread_local int t_d3d9_depth = 0;

using D3d9PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
using D3d9PresentExFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9Ex *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
using D3d9ChainPresentFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DSwapChain9 *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
using D3d9ResetFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
using D3d9ResetExFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9Ex *, D3DPRESENT_PARAMETERS *, D3DDISPLAYMODEEX *);
using D3d9ReleaseFn = ULONG(STDMETHODCALLTYPE *)(IDirect3DDevice9 *);

D3d9PresentFn g_d3d9_present = nullptr;
D3d9PresentExFn g_d3d9_present_ex = nullptr;
D3d9ChainPresentFn g_d3d9_chain_present = nullptr;
D3d9ResetFn g_d3d9_reset = nullptr;
D3d9ResetExFn g_d3d9_reset_ex = nullptr;
D3d9ReleaseFn g_d3d9_release = nullptr;

void d3d9_lock_sender() {
	while (g_in_send.exchange(true)) Sleep(0);
}

void d3d9_release_orphans(IDirect3DDevice9 *dev) {
	if (!g_d3d9.orphan_count.load()) return;
	d3d9_lock_sender();
	g_d3d9.release_orphans_of(dev);
	g_in_send = false;
}

bool d3d9_before_present(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain, HWND window) {
	d3d9_release_orphans(dev);
	if (g_released.load() || g_in_send.exchange(true)) return false;
	if (g_release_requested.load()) {
		if (dev == g_d3d9.device) g_d3d9.release_objects();
		g_d3d9.abandon();
		release_sender();
		log_line("Sender released on render thread (shutdown requested)");
		g_released = true;
		g_in_send = false;
		return false;
	}
	bool other_device = g_d3d9.objects && dev != g_d3d9.device;
	if (g_disabled.load() || (g_device && GetTickCount() - g_d3d11_tick.load() < 1000) || (other_device && g_d3d9.is_streaming())) {
		g_in_send = false;
		return false;
	}
	if (other_device) g_d3d9.abandon();
	if (g_device) release_sender();

	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter(&t0);
	IDirect3DSwapChain9 *implicit = nullptr;
	if (!chain && SUCCEEDED(dev->GetSwapChain(0, &implicit))) chain = implicit;
	bool ours = chain && g_d3d9.capture(dev, chain, window);
	if (implicit) implicit->Release();
	QueryPerformanceCounter(&t1);
	g_d3d9.before_us = double(t1.QuadPart - t0.QuadPart) * 1e6 / double(g_qpf.QuadPart);
	g_in_send = false;
	return ours;
}

bool d3d9_poll() {
	if (g_released.load() || g_in_send.exchange(true)) return false;
	g_d3d9.start_readback();
	bool running = g_d3d9.poll();
	g_in_send = false;
	return running;
}

void d3d9_after_present() {
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter(&t0);
	d3d9_poll();
	QueryPerformanceCounter(&t1);
	double us = g_d3d9.before_us + double(t1.QuadPart - t0.QuadPart) * 1e6 / double(g_qpf.QuadPart);
	g_d3d9.game_ns = (LONG64)(us * 1000.0);
	count_frame(us / 1000.0);
	frame_limiter(&d3d9_poll);
}

template <typename Call>
HRESULT d3d9_present(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain, HWND window, Call call) {
	if (t_d3d9_depth > 0) return call();
	t_d3d9_depth++;
	bool ours = d3d9_before_present(dev, chain, window);
	HRESULT hr = call();
	if (ours) d3d9_after_present();
	t_d3d9_depth--;
	return hr;
}

// Reset fails while anyone holds a default-pool resource or an additional reference to one.
template <typename Call>
HRESULT d3d9_reset(IDirect3DDevice9 *dev, Call call) {
	t_d3d9_depth++;
	d3d9_release_orphans(dev);
	if (dev == g_d3d9.device) {
		d3d9_lock_sender();
		if (dev == g_d3d9.device) g_d3d9.release_objects();
		g_d3d9.failed_before = false;
		g_d3d9.stream_area = 0; // the swap chains change: choose again
		g_in_send = false;
	}
	HRESULT hr = call();
	t_d3d9_depth--;
	return hr;
}

HRESULT STDMETHODCALLTYPE hook_d3d9_present(IDirect3DDevice9 *dev, const RECT *src, const RECT *dst, HWND window, const RGNDATA *dirty) {
	return d3d9_present(dev, nullptr, window, [&] { return g_d3d9_present(dev, src, dst, window, dirty); });
}

HRESULT STDMETHODCALLTYPE hook_d3d9_present_ex(IDirect3DDevice9Ex *dev, const RECT *src, const RECT *dst, HWND window, const RGNDATA *dirty, DWORD flags) {
	return d3d9_present(dev, nullptr, window, [&] { return g_d3d9_present_ex(dev, src, dst, window, dirty, flags); });
}

HRESULT STDMETHODCALLTYPE hook_d3d9_chain_present(IDirect3DSwapChain9 *chain, const RECT *src, const RECT *dst, HWND window, const RGNDATA *dirty, DWORD flags) {
	auto call = [&] { return g_d3d9_chain_present(chain, src, dst, window, dirty, flags); };
	IDirect3DDevice9 *dev = nullptr;
	if (t_d3d9_depth > 0 || FAILED(chain->GetDevice(&dev))) return call();
	HRESULT hr = d3d9_present(dev, chain, window, call);
	dev->Release();
	return hr;
}

HRESULT STDMETHODCALLTYPE hook_d3d9_reset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp) {
	return d3d9_reset(dev, [&] { return g_d3d9_reset(dev, pp); });
}

HRESULT STDMETHODCALLTYPE hook_d3d9_reset_ex(IDirect3DDevice9Ex *dev, D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *mode) {
	return d3d9_reset(dev, [&] { return g_d3d9_reset_ex(dev, pp, mode); });
}

// Our surfaces hold references to the device. Without this it would outlive the application's
// last Release, and creating the next device in exclusive fullscreen would fail.
ULONG STDMETHODCALLTYPE hook_d3d9_release(IDirect3DDevice9 *dev) {
	ULONG left = g_d3d9_release(dev);
	if (t_d3d9_depth > 0 || !left || (dev != g_d3d9.device && !g_d3d9.orphan_count.load())) return left;
	t_d3d9_depth++;
	d3d9_lock_sender();
	if (left == g_d3d9.refs_held_on(dev)) {
		if (dev == g_d3d9.device) {
			g_d3d9.release_objects();
			g_d3d9.stream_area = 0;
		}
		g_d3d9.release_orphans_of(dev);
		left = 0;
	}
	g_in_send = false;
	t_d3d9_depth--;
	return left;
}

// Every device has its own copy of the method table, so the functions themselves are hooked.
void install_d3d9_hooks(HMODULE d3d9) {
	using CreateExFn = HRESULT(WINAPI *)(UINT, IDirect3D9Ex **);
	auto create = (CreateExFn)GetProcAddress(d3d9, "Direct3DCreate9Ex");
	IDirect3D9Ex *d3d = nullptr;
	if (!create || FAILED(create(D3D_SDK_VERSION, &d3d))) {
		log_line("Direct3DCreate9Ex failed - no Direct3D 9 hook");
		return;
	}
	HWND hwnd = CreateWindowExA(0, "gpu_capture_dummy", "", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, g_module, nullptr);
	D3DPRESENT_PARAMETERS pp = {};
	pp.Windowed = TRUE;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.hDeviceWindow = hwnd;
	pp.BackBufferWidth = pp.BackBufferHeight = 16;
	IDirect3DDevice9Ex *dev = nullptr;
	const DWORD flags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES | D3DCREATE_FPU_PRESERVE;
	HRESULT hr = d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, flags, &pp, nullptr, &dev);
	// While the application is in exclusive fullscreen only the null device can be created.
	if (FAILED(hr)) hr = d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, hwnd, flags, &pp, nullptr, &dev);
	if (FAILED(hr)) {
		log_line("Dummy Direct3D 9 device failed hr=0x%08lx - no Direct3D 9 hook", (unsigned long)hr);
	} else {
		void **vt = *reinterpret_cast<void ***>(dev);
		g_d3d9_release = (D3d9ReleaseFn)vt[2];
		g_d3d9_reset = (D3d9ResetFn)vt[16];
		g_d3d9_present = (D3d9PresentFn)vt[17];
		g_d3d9_present_ex = (D3d9PresentExFn)vt[121];
		g_d3d9_reset_ex = (D3d9ResetExFn)vt[132];
		IDirect3DSwapChain9 *chain = nullptr;
		if (SUCCEEDED(dev->GetSwapChain(0, &chain)) && chain) {
			g_d3d9_chain_present = (D3d9ChainPresentFn)(*reinterpret_cast<void ***>(chain))[3];
			chain->Release();
		}
		dev->Release();

		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		LONG e = DetourAttach((void **)&g_d3d9_release, (void *)&hook_d3d9_release);
		if (!e) e = DetourAttach((void **)&g_d3d9_reset, (void *)&hook_d3d9_reset);
		if (!e) e = DetourAttach((void **)&g_d3d9_reset_ex, (void *)&hook_d3d9_reset_ex);
		if (!e) e = DetourAttach((void **)&g_d3d9_present, (void *)&hook_d3d9_present);
		if (!e) e = DetourAttach((void **)&g_d3d9_present_ex, (void *)&hook_d3d9_present_ex);
		if (!e && g_d3d9_chain_present) e = DetourAttach((void **)&g_d3d9_chain_present, (void *)&hook_d3d9_chain_present);
		if (e) DetourTransactionAbort();
		else e = DetourTransactionCommit();
		log_line("Hooked Direct3D 9 Present, PresentEx, Reset, ResetEx%s: %s (%ld)", g_d3d9_chain_present ? ", swap chain Present" : "", e ? "failed" : "ok", e);
	}
	DestroyWindow(hwnd);
	d3d->Release();
}
