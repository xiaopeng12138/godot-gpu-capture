// gpu_capture_hook.dll - hooks a running Direct3D 11 or 9 application and shares every frame it
// presents through GPU textures (GPU Capture protocol, optionally also as a Spout sender).
//
// Hooks IDXGISwapChain::Present / IDXGISwapChain1::Present1 and publishes the
// back buffer. The copy back buffer -> shared texture is a
// single GPU CopyResource on the application's own device; no pixels touch system RAM.
// Direct3D 9: see d3d9_capture.h.
//
// Normally loaded at runtime by GpuCaptureInjector (Godot side) through CreateRemoteThread +
// LoadLibraryW. gpu_capture_hook_shutdown puts it to sleep and gpu_capture_hook_resume wakes it
// up again; it stays loaded until the application exits. Nothing in the application's folder has to change. Loading it at process start
// with any DLL loader also works (configure it through the environment variables below).
//
// Config, first match wins:
//   1. Named shared memory "Local\gpu_capture_cfg_<pid>" (HookConfig) created by the injector
//   2. Environment: GPU_CAPTURE_NAME (sender name), GPU_CAPTURE_LOG (log file path),
//      GPU_CAPTURE_TRANSPORT (shared | spout | both)
//   3. Defaults: sender "GpuCapture", gpu_capture_hook.log next to this DLL

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <climits>
#include <atomic>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <share.h>

#include "SpoutDX.h"
#include "detours.h"
#include "gpu_capture_protocol.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace {

HMODULE g_module = nullptr;
FILE *g_log = nullptr;
CRITICAL_SECTION g_log_cs;

// Some applications hook or spoof the system clock, so log timestamps are the real local
// time captured at DLL load plus a QPC delta.
FILETIME g_base_ft = {};
LARGE_INTEGER g_base_qpc = {};
LARGE_INTEGER g_qpf_log = {};

void log_line(const char *fmt, ...) {
	EnterCriticalSection(&g_log_cs);
	if (!g_log) {
		LeaveCriticalSection(&g_log_cs);
		return;
	}
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	ULARGE_INTEGER t;
	t.LowPart = g_base_ft.dwLowDateTime;
	t.HighPart = g_base_ft.dwHighDateTime;
	t.QuadPart += (ULONGLONG)((now.QuadPart - g_base_qpc.QuadPart) * 10000000.0 / (double)g_qpf_log.QuadPart);
	FILETIME ft = { t.LowPart, t.HighPart };
	SYSTEMTIME st;
	FileTimeToSystemTime(&ft, &st);
	fprintf(g_log, "%04d-%02d-%02d %02d:%02d:%02d.%03d  ", st.wYear, st.wMonth, st.wDay,
			st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(g_log, fmt, ap);
	va_end(ap);
	fputc('\n', g_log);
	fflush(g_log);
	LeaveCriticalSection(&g_log_cs);
}

using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);

PresentFn g_orig_present = nullptr;
Present1Fn g_orig_present1 = nullptr;

spoutDX *g_spout = nullptr;
ID3D11Device *g_device = nullptr;
IDXGISwapChain *g_swapchain = nullptr;
std::string g_sender_name = "GpuCapture";
std::atomic<bool> g_disabled{ false };
std::atomic<bool> g_in_send{ false };

// Transports (bit flags, from injector config or GPU_CAPTURE_TRANSPORT=fast|spout|both)
constexpr unsigned kSendSpout = 1;
constexpr unsigned kSendFast = 2;
constexpr unsigned kSignalBeforePresent = 4; // shared textures: signal right after the copy (one submission with Present)
unsigned g_transport = kSendFast;
unsigned g_fps_limit = 0; // 0 = leave the target's frame rate alone

// Optional frame cap, applied right after the target's Present returns: the frame already
// went to the screen, so the cap only delays the start of the next frame (no added display
// latency) and stops the GPU from rendering frames nobody can see.
// `poll` runs about once a millisecond during the wait, until it returns false.
void frame_limiter(bool (*poll)() = nullptr) {
	unsigned limit = g_fps_limit;
	if (!limit) return;
	static LARGE_INTEGER qpf = {}, next = {};
	static HANDLE timer = nullptr;
	if (!qpf.QuadPart) {
		QueryPerformanceFrequency(&qpf);
		timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
	}
	LONGLONG period = qpf.QuadPart / limit;
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	if (!next.QuadPart || now.QuadPart - next.QuadPart > period) next.QuadPart = now.QuadPart; // first frame or fell behind
	next.QuadPart += period;
	LONGLONG remain = next.QuadPart - now.QuadPart;
	LONGLONG coarse = remain - qpf.QuadPart / 2000; // sleep all but the last 0.5 ms
	while (coarse > 0 && timer) {
		bool polling = poll && poll();
		LONGLONG part = polling ? std::min(coarse, qpf.QuadPart / 1000) : coarse;
		LARGE_INTEGER due;
		due.QuadPart = -(LONGLONG)(part * 10000000.0 / qpf.QuadPart);
		SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
		WaitForSingleObject(timer, 100);
		if (!polling) break;
		QueryPerformanceCounter(&now);
		coarse = next.QuadPart - now.QuadPart - qpf.QuadPart / 2000;
	}
	do { QueryPerformanceCounter(&now); YieldProcessor(); } while (now.QuadPart < next.QuadPart);
}

// ---- GPU Capture shared-texture sender -------------------------------------------------------
struct FastSender {
	HANDLE map = nullptr;
	gpucap::Header *hdr = nullptr;
	ID3D11Texture2D *tex[gpucap::kSlots] = {};
	HANDLE slot_nt[gpucap::kSlots] = {};
	UINT w = 0, h = 0;
	DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
	static inline LONG generation = 0; // shared, so receivers also notice when another sender takes over
	LARGE_INTEGER qpf = {};
	ID3D11Device5 *dev5 = nullptr;
	ID3D11DeviceContext4 *ctx4 = nullptr;
	ID3D11Fence *wfence = nullptr;
	ID3D11Fence *rfence = nullptr;
	HANDLE wfence_handle = nullptr;
	HANDLE rfence_handle = nullptr;
	UINT64 wvalue = 0;
	// Copy done in send(), signal + publish deferred until after the target's own Present has
	// flushed the frame (signalling a shared fence forces a full flush of the context).
	int pending_slot = -1;
	unsigned long long gpu_waits = 0;
	LONG64 copy_ns = 0;
	LONG64 game_ns = -1; // cost for the target when another thread sends; -1 = this thread's own time
	// Leave slots alone whose reads are not finished, in place of a GPU wait: a receiver that was
	// killed never signals them.
	bool skip_unread = false;
	double prof[3] = {};
	long prof_n = 0;

	static bool make_fence(ID3D11Device5 *d, ID3D11Fence **f, HANDLE *h) {
		HRESULT hr = d->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void **)f);
		if (SUCCEEDED(hr)) hr = (*f)->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, h);
		return SUCCEEDED(hr);
	}

	bool open(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::string &name) {
		if (hdr) return true;
		QueryPerformanceFrequency(&qpf);
		if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5)) ||
				FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4))) {
			log_line("shared textures: needs ID3D11Device5 (Windows 10 1703+)");
			return false;
		}
		if (!make_fence(dev5, &wfence, &wfence_handle) || !make_fence(dev5, &rfence, &rfence_handle)) {
			log_line("shared textures: shared fence creation failed");
			return false;
		}
		wchar_t n[256];
		gpucap::header_name(n, 256, name.c_str());
		map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(gpucap::Header), n);
		if (!map) return false;
		hdr = (gpucap::Header *)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(gpucap::Header));
		if (!hdr) return false;
		// Keep generation monotonic across hook reloads so receivers notice the new textures.
		if (hdr->magic == gpucap::kMagic && hdr->generation > generation) generation = hdr->generation;
		hdr->generation = 0;
		hdr->magic = gpucap::kMagic;
		hdr->version = gpucap::kVersion;
		hdr->slot_count = gpucap::kSlots;
		hdr->sender_pid = GetCurrentProcessId();
		hdr->write_fence_handle = (uint64_t)(uintptr_t)wfence_handle;
		hdr->read_fence_handle = (uint64_t)(uintptr_t)rfence_handle;
		hdr->read_fence_next = 0;
		hdr->latest_slot = -1;
		hdr->reader_mask = 0;
		IDXGIDevice *dxgi = nullptr;
		if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi))) {
			IDXGIAdapter *ad = nullptr;
			if (SUCCEEDED(dxgi->GetAdapter(&ad))) {
				DXGI_ADAPTER_DESC d;
				ad->GetDesc(&d);
				hdr->adapter_luid = d.AdapterLuid;
				ad->Release();
			}
			dxgi->Release();
		}
		return true;
	}

	void release_slots() {
		if (hdr) {
			InterlockedExchange(&hdr->generation, 0);
			InterlockedExchange(&hdr->latest_slot, -1);
		}
		for (int i = 0; i < gpucap::kSlots; i++) {
			if (tex[i]) { tex[i]->Release(); tex[i] = nullptr; }
			if (slot_nt[i]) { CloseHandle(slot_nt[i]); slot_nt[i] = nullptr; }
		}
		pending_slot = -1;
		w = h = 0;
	}

	void close() {
		release_slots();
		if (rfence) { rfence->Release(); rfence = nullptr; }
		if (wfence) { wfence->Release(); wfence = nullptr; }
		if (rfence_handle) { CloseHandle(rfence_handle); rfence_handle = nullptr; }
		if (wfence_handle) { CloseHandle(wfence_handle); wfence_handle = nullptr; }
		if (ctx4) { ctx4->Release(); ctx4 = nullptr; }
		if (dev5) { dev5->Release(); dev5 = nullptr; }
		if (hdr) { UnmapViewOfFile(hdr); hdr = nullptr; }
		if (map) { CloseHandle(map); map = nullptr; }
	}

	bool create_slots(const D3D11_TEXTURE2D_DESC &src) {
		release_slots();
		generation++;
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = src.Width;
		d.Height = src.Height;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = src.Format;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		// Shader resource only: no render-target compression, so every API reads the same bytes.
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		for (int i = 0; i < gpucap::kSlots; i++) {
			HRESULT hr = dev5->CreateTexture2D(&d, nullptr, &tex[i]);
			HANDLE sh = nullptr;
			IDXGIResource1 *r = nullptr;
			if (SUCCEEDED(hr)) hr = tex[i]->QueryInterface(__uuidof(IDXGIResource1), (void **)&r);
			if (SUCCEEDED(hr)) hr = r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sh);
			if (r) r->Release();
			slot_nt[i] = sh;
			if (FAILED(hr) || !sh) {
				log_line("shared textures: slot %d create/share failed hr=0x%08lx", i, (unsigned long)hr);
				release_slots();
				return false;
			}
			hdr->slot_handle[i] = (uint64_t)(uintptr_t)sh;
			hdr->slot_write_value[i] = 0;
			hdr->slot_read_value[i] = 0;
		}
		w = src.Width;
		h = src.Height;
		fmt = src.Format;
		hdr->width = w;
		hdr->height = h;
		hdr->dxgi_format = (uint32_t)fmt;
		hdr->latest_slot = -1;
		hdr->complete_slot = -1;
		MemoryBarrier();
		InterlockedExchange(&hdr->generation, generation);
		log_line("shared textures: %d slots %ux%u fmt=%d generation %ld", gpucap::kSlots, w, h, (int)fmt, generation);
		return true;
	}

	// Before Present: GPU copy of the back buffer into a free slot.
	bool copy(ID3D11Device *dev, ID3D11DeviceContext *ctx, const std::string &name, ID3D11Texture2D *src, const D3D11_TEXTURE2D_DESC &sd) {
		LARGE_INTEGER t0, t1, t2;
		QueryPerformanceCounter(&t0);
		// When a receiver is killed, Windows sets the fences it had open to the highest value. Every
		// later wait passes at once and shows slots before they are written: start over with new ones.
		if (hdr && (wfence->GetCompletedValue() == UINT64_MAX || rfence->GetCompletedValue() == UINT64_MAX)) {
			log_line("shared textures: the receiver ended without closing its fences, replacing them");
			close();
			wvalue = 0;
		}
		if (!open(dev, ctx, name)) return false;
		if (!tex[0] || sd.Width != w || sd.Height != h || sd.Format != fmt) {
			if (!create_slots(sd)) return false;
		}
		// Newest slot whose copy the GPU has finished: what CPU-synced receivers show.
		UINT64 done = wfence->GetCompletedValue();
		LONG complete = hdr->complete_slot;
		LONG64 best = complete >= 0 ? hdr->slot_write_value[complete] : 0;
		for (int i = 0; i < gpucap::kSlots; i++) {
			LONG64 v = hdr->slot_write_value[i];
			if (v > best && (UINT64)v <= done) { best = v; complete = i; }
		}
		if (complete != hdr->complete_slot) InterlockedExchange(&hdr->complete_slot, complete);

		int slot = -1;
		for (int attempt = 0; attempt < 2 && slot < 0; attempt++) {
			LONG latest = hdr->latest_slot, mask = hdr->reader_mask;
			LONG64 oldest = LLONG_MAX;
			for (int i = 0; i < gpucap::kSlots; i++) {
				if (i == latest || i == complete || (mask & (1 << i))) continue;
				if (skip_unread && (UINT64)hdr->slot_read_value[i] > rfence->GetCompletedValue()) continue;
				if (hdr->slot_write_value[i] < oldest) { oldest = hdr->slot_write_value[i]; slot = i; }
			}
			if (slot < 0) break;
			// Claim it (write value 0 = being written), then re-check the reader's mask. The
			// receiver sets its mask bit and then re-reads the write value, so with full
			// barriers on both sides at least one of us sees the other (Dekker).
			LONG64 prev = InterlockedExchange64(&hdr->slot_write_value[slot], 0);
			if (hdr->reader_mask & (1 << slot)) {
				InterlockedExchange64(&hdr->slot_write_value[slot], prev);
				slot = -1;
			}
		}
		if (slot < 0) {
			InterlockedIncrement64(&hdr->skipped_frames);
			return true;
		}
		// GPU-side wait until the receiver's GL reads of this slot are done (normally long ago).
		// GPU-side wait until the receiver's GL reads of this slot are done. Normally they
		// finished long ago: check on the CPU (cheap) and only queue a GPU wait if not, because
		// a cross-process wait is a scheduling sync point for the target's GPU queue.
		LONG64 rv = hdr->slot_read_value[slot];
		if (rv > 0 && rfence->GetCompletedValue() < (UINT64)rv) {
			ctx4->Wait(rfence, (UINT64)rv);
			gpu_waits++;
		}
		QueryPerformanceCounter(&t1);
		ctx->CopyResource(tex[slot], src);
		QueryPerformanceCounter(&t2);
		pending_slot = slot;
		prof[0] += double(t1.QuadPart - t0.QuadPart);
		prof[1] += double(t2.QuadPart - t1.QuadPart);
		copy_ns = (LONG64)((t2.QuadPart - t0.QuadPart) * 1e9 / (double)qpf.QuadPart);
		return true;
	}

	// After the target's Present returned: its flush already carried the copy to the GPU.
	void publish() {
		if (pending_slot < 0 || !hdr) return;
		LARGE_INTEGER t0, t1;
		QueryPerformanceCounter(&t0);
		int slot = pending_slot;
		pending_slot = -1;
		ctx4->Signal(wfence, ++wvalue);
		// GPU-synced receivers wait on the fence on the GPU, so the signal can ride along
		// with the target's next submission. A CPU-synced receiver (Vulkan) polls the fence,
		// so submit the signal now or it would only complete a frame later.
		if (hdr->reader_cpu_sync) ctx4->Flush();
		hdr->slot_write_value[slot] = (LONG64)wvalue;
		QueryPerformanceCounter(&t1);
		MemoryBarrier();
		InterlockedExchange(&hdr->latest_slot, slot);
		InterlockedExchange64(&hdr->publish_qpc, t1.QuadPart);
		InterlockedIncrement64(&hdr->frame);
		LONG64 ns = game_ns >= 0 ? game_ns : copy_ns + (LONG64)((t1.QuadPart - t0.QuadPart) * 1e9 / (double)qpf.QuadPart);
		LONG64 avg = hdr->sender_hook_ns_avg;
		hdr->sender_hook_ns_avg = avg ? (avg * 31 + ns) / 32 : ns;
		prof[2] += double(t1.QuadPart - t0.QuadPart);
		if (++prof_n % 5000 == 0 && game_ns < 0) {
			double k = 1e6 / qpf.QuadPart / 5000;
			log_line("shared textures us/frame: slot pick + gpu wait %.2f, copy %.2f, signal after Present %.2f (moves the flush out of Present); GPU waits queued so far %llu",
					prof[0] * k, prof[1] * k, prof[2] * k, gpu_waits);
			prof[0] = prof[1] = prof[2] = 0;
		}
	}
};
FastSender g_fast;

// The DLL is never unloaded: another hook in the process may have saved the address of
// hook_present* and would call into unmapped memory. Stopping releases everything and leaves
// a pass-through behind (g_released), which gpu_capture_hook_resume wakes up again.
std::atomic<bool> g_release_requested{ false };
std::atomic<bool> g_released{ false };

// Resolve target for MSAA back buffers.
ID3D11Texture2D *g_resolve = nullptr;
D3D11_TEXTURE2D_DESC g_resolve_desc = {};

unsigned long long g_frames = 0;
unsigned long long g_stat_frames = 0; // g_frames at the last stats line
LARGE_INTEGER g_qpf;
double g_send_ms_accum = 0.0;
DWORD g_last_stat_tick = 0;
std::atomic<DWORD> g_d3d11_tick{ 0 }; // last frame of a D3D11 swap chain

void release_sender() {
	g_fast.close();
	if (g_spout) {
		g_spout->ReleaseSender();
		g_spout->CloseDirectX11();
		delete g_spout;
		g_spout = nullptr;
	}
	if (g_resolve) { g_resolve->Release(); g_resolve = nullptr; }
	if (g_device) { g_device->Release(); g_device = nullptr; }
	g_swapchain = nullptr;
}

void count_frame(double hook_ms) {
	g_frames++;
	g_send_ms_accum += hook_ms;
	DWORD now = GetTickCount();
	if (g_frames == 1) {
		g_last_stat_tick = now;
	} else if (now - g_last_stat_tick >= 10000) {
		unsigned long long n = g_frames - g_stat_frames;
		log_line("stats: %llu frames in %.1fs (%.1f fps), avg CPU time in hook %.3f ms",
				n, (now - g_last_stat_tick) / 1000.0, n * 1000.0 / (now - g_last_stat_tick),
				n ? g_send_ms_accum / n : 0.0);
		g_stat_frames = g_frames;
		g_send_ms_accum = 0.0;
		g_last_stat_tick = now;
	}
}

#include "d3d9_capture.h"

void send_frame(IDXGISwapChain *swap) {
	if (g_released.load()) return;
	if (g_in_send.exchange(true)) return;
	if (g_release_requested.load()) {
		// Release on the target's render thread, which owns the immediate context.
		release_sender();
		g_d3d9.abandon();
		log_line("Sender released on render thread (shutdown requested)");
		g_released = true;
		g_in_send = false;
		return;
	}
	if (g_disabled.load() || g_d3d9.is_streaming()) { g_in_send = false; return; }

	if (swap != g_swapchain) {
		// First frame, or the game recreated its swap chain.
		ID3D11Device *dev = nullptr;
		if (FAILED(swap->GetDevice(__uuidof(ID3D11Device), (void **)&dev)) || !dev) {
			log_line("Present from a non-D3D11 swap chain %p - ignored", swap);
			g_in_send = false;
			return;
		}
		if (dev != g_device) {
			if (g_spout) {
				g_spout->ReleaseSender();
				g_spout->CloseDirectX11();
				delete g_spout;
				g_spout = nullptr;
			}
			if (g_resolve) { g_resolve->Release(); g_resolve = nullptr; }
			if (g_device) g_device->Release();
			g_device = dev;
			g_fast.close();
			if (g_transport & kSendSpout) {
				g_spout = new spoutDX();
				if (!g_spout->OpenDirectX11(g_device)) {
					log_line("spoutDX::OpenDirectX11 failed - Spout transport off");
					delete g_spout;
					g_spout = nullptr;
				} else {
					g_spout->SetSenderName(g_sender_name.c_str());
				}
			}
			g_d3d9.abandon();
			log_line("Attached to target D3D11 device %p, feature level 0x%x", dev, dev->GetFeatureLevel());
		} else {
			dev->Release();
		}
		g_swapchain = swap;
		DXGI_SWAP_CHAIN_DESC sd = {};
		swap->GetDesc(&sd);
		log_line("Swap chain %p: %ux%u fmt=%d samples=%u buffers=%u swapeffect=%d windowed=%d",
				swap, sd.BufferDesc.Width, sd.BufferDesc.Height, (int)sd.BufferDesc.Format,
				sd.SampleDesc.Count, sd.BufferCount, (int)sd.SwapEffect, sd.Windowed);
	}

	g_d3d11_tick = GetTickCount();
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter(&t0);

	bool sent = false;
	ID3D11Texture2D *back = nullptr;
	if (SUCCEEDED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back)) && back) {
		D3D11_TEXTURE2D_DESC desc;
		back->GetDesc(&desc);
		static UINT last_w = 0, last_h = 0;
		if (desc.Width != last_w || desc.Height != last_h) {
			log_line("Back buffer size %ux%u fmt=%d samples=%u", desc.Width, desc.Height, (int)desc.Format, desc.SampleDesc.Count);
			last_w = desc.Width;
			last_h = desc.Height;
		}
		ID3D11Texture2D *src = back;
		if (desc.SampleDesc.Count > 1) {
			if (!g_resolve || g_resolve_desc.Width != desc.Width || g_resolve_desc.Height != desc.Height ||
					g_resolve_desc.Format != desc.Format) {
				if (g_resolve) g_resolve->Release();
				g_resolve_desc = desc;
				g_resolve_desc.SampleDesc.Count = 1;
				g_resolve_desc.SampleDesc.Quality = 0;
				g_resolve_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				g_resolve_desc.MiscFlags = 0;
				g_resolve_desc.CPUAccessFlags = 0;
				g_resolve_desc.Usage = D3D11_USAGE_DEFAULT;
				g_device->CreateTexture2D(&g_resolve_desc, nullptr, &g_resolve);
				log_line("Back buffer is MSAA x%u - resolving on GPU", desc.SampleDesc.Count);
			}
			ID3D11DeviceContext *ctx = nullptr;
			g_device->GetImmediateContext(&ctx);
			ctx->ResolveSubresource(g_resolve, 0, back, 0, desc.Format);
			ctx->Release();
			src = g_resolve;
		}
		if (g_transport & kSendFast) {
			ID3D11DeviceContext *ctx = nullptr;
			g_device->GetImmediateContext(&ctx);
			D3D11_TEXTURE2D_DESC sdesc;
			src->GetDesc(&sdesc);
			if (!g_fast.copy(g_device, ctx, g_sender_name, src, sdesc) && g_frames < 5)
				log_line("shared textures send failed");
			if (g_transport & kSignalBeforePresent) g_fast.publish();
			ctx->Release();
		}
		if (g_spout && !g_spout->SendTexture(src) && g_frames < 5) {
			log_line("SendTexture failed (fmt=%d %ux%u)", (int)desc.Format, desc.Width, desc.Height);
		}
		back->Release();
		sent = true;
	}

	QueryPerformanceCounter(&t1);
	if (sent) count_frame(double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart));
	if (sent && g_frames == 1) {
		log_line("First frame sent as \"%s\" via%s%s", g_sender_name.c_str(),
				(g_transport & kSendFast) ? " fast-share" : "", g_spout ? " spout" : "");
	}
	g_in_send = false;
}

void publish_after_present() {
	if (g_fast.pending_slot < 0 || g_released.load() || g_in_send.exchange(true)) return;
	g_fast.publish();
	g_in_send = false;
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *swap, UINT sync, UINT flags) {
	if (g_released.load()) return g_orig_present(swap, sync, flags);
	if (!(flags & DXGI_PRESENT_TEST)) send_frame(swap);
	HRESULT hr = g_orig_present(swap, sync, flags);
	publish_after_present();
	if (!(flags & DXGI_PRESENT_TEST)) frame_limiter();
	return hr;
}

HRESULT STDMETHODCALLTYPE hook_present1(IDXGISwapChain1 *swap, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *p) {
	if (g_released.load()) return g_orig_present1(swap, sync, flags, p);
	if (!(flags & DXGI_PRESENT_TEST)) send_frame(swap);
	HRESULT hr = g_orig_present1(swap, sync, flags, p);
	publish_after_present();
	if (!(flags & DXGI_PRESENT_TEST)) frame_limiter();
	return hr;
}

bool patch_vtable(void **vtable, int index, void *hook, void **orig) {
	DWORD old;
	if (!VirtualProtect(&vtable[index], sizeof(void *), PAGE_EXECUTE_READWRITE, &old)) return false;
	*orig = vtable[index];
	vtable[index] = hook;
	VirtualProtect(&vtable[index], sizeof(void *), old, &old);
	FlushInstructionCache(GetCurrentProcess(), &vtable[index], sizeof(void *));
	return true;
}

void install_d3d11_hooks() {
	HWND hwnd = CreateWindowExA(0, "gpu_capture_dummy", "", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, g_module, nullptr);

	DXGI_SWAP_CHAIN_DESC sd = {};
	sd.BufferCount = 1;
	sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.OutputWindow = hwnd;
	sd.SampleDesc.Count = 1;
	sd.Windowed = TRUE;
	sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

	IDXGISwapChain *swap = nullptr;
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
			D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &ctx);
	if (FAILED(hr)) {
		log_line("Dummy D3D11CreateDeviceAndSwapChain failed hr=0x%08lx - no hook", (unsigned long)hr);
		DestroyWindow(hwnd);
		return;
	}

	void **vt = *reinterpret_cast<void ***>(swap);
	bool ok = patch_vtable(vt, 8, (void *)&hook_present, (void **)&g_orig_present);
	IDXGISwapChain1 *swap1 = nullptr;
	bool ok1 = false;
	if (SUCCEEDED(swap->QueryInterface(__uuidof(IDXGISwapChain1), (void **)&swap1)) && swap1) {
		void **vt1 = *reinterpret_cast<void ***>(swap1);
		ok1 = patch_vtable(vt1, 22, (void *)&hook_present1, (void **)&g_orig_present1);
		swap1->Release();
	}
	log_line("Hooked IDXGISwapChain::Present=%d Present1=%d (vtable %p)", ok, ok1, vt);

	ctx->Release();
	dev->Release();
	swap->Release();
	DestroyWindow(hwnd);
}

DWORD WINAPI install_hooks(LPVOID) {
	// Pinned: FreeLibrary, also from an older injector, no longer unmaps the code.
	HMODULE pinned = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&hook_present, &pinned);

	WNDCLASSEXA wc = { sizeof(wc) };
	wc.lpfnWndProc = DefWindowProcA;
	wc.hInstance = g_module;
	wc.lpszClassName = "gpu_capture_dummy";
	RegisterClassExA(&wc);

	HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
	if (d3d9) install_d3d9_hooks(d3d9);
	install_d3d11_hooks();
	// Some applications load Direct3D 9 only when they open their window.
	while (!d3d9 && !g_d3d11_tick.load()) {
		Sleep(250);
		d3d9 = GetModuleHandleW(L"d3d9.dll");
		if (d3d9) install_d3d9_hooks(d3d9);
	}
	return 0;
}

// Settings from the injector if there are any, else from the environment. Also called from
// DllMain: only kernel32 calls here (loader lock).
void read_config(const char *event) {
	gpucap::HookConfig cfg = {};
	char map_name[64];
	sprintf_s(map_name, "Local\\gpu_capture_cfg_%lu", GetCurrentProcessId());
	HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, map_name);
	if (h) {
		void *v = MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(cfg));
		if (v) {
			memcpy(&cfg, v, sizeof(cfg));
			UnmapViewOfFile(v);
		}
		CloseHandle(h);
		if (cfg.magic != gpucap::kHookConfigMagic) cfg = {};
		cfg.sender_name[255] = 0;
		cfg.log_path[519] = 0;
	}

	char path[MAX_PATH];
	DWORD n = 0;
	if (cfg.log_path[0]) {
		strcpy_s(path, cfg.log_path);
		n = 1;
	} else {
		n = GetEnvironmentVariableA("GPU_CAPTURE_LOG", path, MAX_PATH);
	}
	if (n == 0 || n >= MAX_PATH) {
		GetModuleFileNameA(g_module, path, MAX_PATH);
		char *slash = strrchr(path, '\\');
		if (slash) strcpy_s(slash + 1, MAX_PATH - (slash + 1 - path), "gpu_capture_hook.log");
	}
	EnterCriticalSection(&g_log_cs);
	if (g_log) fclose(g_log);
	g_log = _fsopen(path, "a", _SH_DENYNO); // readable while the target runs
	LeaveCriticalSection(&g_log_cs);

	char name[256];
	n = GetEnvironmentVariableA("GPU_CAPTURE_NAME", name, sizeof(name));
	if (n > 0 && n < sizeof(name)) g_sender_name = name;
	if (cfg.sender_name[0]) g_sender_name = cfg.sender_name;
	char tr[16];
	n = GetEnvironmentVariableA("GPU_CAPTURE_TRANSPORT", tr, sizeof(tr));
	if (n > 0 && n < sizeof(tr)) g_transport = !_stricmp(tr, "spout") ? kSendSpout : !_stricmp(tr, "both") ? (kSendSpout | kSendFast) : kSendFast;
	if (cfg.transport) g_transport = cfg.transport;
	g_fps_limit = cfg.fps_limit;

	char exe[MAX_PATH];
	GetModuleFileNameA(nullptr, exe, MAX_PATH);
	log_line("gpu_capture_hook %s %s (pid %lu), sender name \"%s\", transport%s%s, fps cap %u, config from %s", event, exe, GetCurrentProcessId(),
			g_sender_name.c_str(), (g_transport & kSendFast) ? " fast" : "", (g_transport & kSendSpout) ? " spout" : "", g_fps_limit,
			cfg.magic ? "injector" : "environment/defaults");
}

} // namespace

#ifdef _M_IX86 // undecorated, so the injector finds the same names as in the 64-bit DLL
#pragma comment(linker, "/EXPORT:gpu_capture_hook_shutdown=_gpu_capture_hook_shutdown@4")
#pragma comment(linker, "/EXPORT:gpu_capture_hook_resume=_gpu_capture_hook_resume@4")
#endif

// Called by the injector in its own remote thread. Releases the sender on the render thread
// and leaves the hooks as a pass-through. Returns 1 when everything is released.
extern "C" __declspec(dllexport) DWORD WINAPI gpu_capture_hook_shutdown(LPVOID) {
	if (g_released.load()) return 1;
	log_line("Shutdown requested");
	g_release_requested = true;
	for (int i = 0; i < 100 && !g_released.load(); i++) Sleep(10); // target presents at >= 10 fps
	if (!g_released.load()) {
		// Target is not presenting (minimised/paused); release from here instead.
		while (g_in_send.exchange(true)) Sleep(1);
		if (!g_released.load()) {
			release_sender();
			g_d3d9.abandon();
			g_released = true;
			log_line("Sender released from shutdown thread (no Present seen)");
		}
		g_in_send = false;
	}
	log_line("Capture stopped after %llu frames; the hook sleeps until it is needed again", g_frames);
	EnterCriticalSection(&g_log_cs);
	if (g_log) { fclose(g_log); g_log = nullptr; }
	LeaveCriticalSection(&g_log_cs);
	return 1;
}

// Called by the injector when the DLL is already in the process. Returns 1 when a sleeping
// hook was woken up with new settings, 2 when it was still sending (nothing changed).
extern "C" __declspec(dllexport) DWORD WINAPI gpu_capture_hook_resume(LPVOID) {
	if (!g_released.load()) return 2;
	while (g_in_send.exchange(true)) Sleep(1); // the render thread reads the settings under this flag
	read_config("woken up in");
	g_frames = g_stat_frames = 0;
	g_send_ms_accum = 0.0;
	g_d3d9.bridge_failed = false;
	g_d3d9.failed_before = false;
	g_release_requested = false;
	g_released = false;
	g_in_send = false;
	return 1;
}


BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) {
		g_module = mod;
		DisableThreadLibraryCalls(mod);
		InitializeCriticalSection(&g_log_cs);
		{
			SYSTEMTIME lt;
			GetLocalTime(&lt);
			SystemTimeToFileTime(&lt, &g_base_ft);
			QueryPerformanceFrequency(&g_qpf_log);
			QueryPerformanceCounter(&g_base_qpc);
		}
		QueryPerformanceFrequency(&g_qpf);

		read_config("loaded into");

		HANDLE th = CreateThread(nullptr, 0, install_hooks, nullptr, 0, nullptr);
		if (th) CloseHandle(th);
	}
	return TRUE;
}
