// gpu_capture_test_app_d3d9.exe - small Direct3D 9 and 9Ex app with a picture that a test can check.
// Every frame carries its number and the time of its Present as black and white cells, at the top
// and again at the bottom, so stale, torn or late frames can be told apart. See draw_picture().
//
//   --ex                 Direct3D 9Ex device (default: plain Direct3D 9)
//   --size=1280x720      back buffer size
//   --format=x8          back buffer format: x8, a8 (alpha is left at 0), r5 (16 bit), a2 (10 bit)
//   --msaa=4             multisampled back buffer
//   --fps=60             own frame rate limit; 0 = none
//   --vsync              Present waits for the display
//   --load=20            additional full-screen fills per frame, to keep the GPU busy
//   --resize-every=2     every n seconds: Reset with the next of three sizes
//   --recreate-every=2   every n seconds: release the device and create a new one
//   --chains=2           a second swap chain in a second, smaller window
//   --chain-present      present through the swap chain in place of the device
//   --load-after=3       load d3d9.dll only after n seconds
//   --fullscreen-every=4 every n seconds: switch between window and exclusive fullscreen
//   --seconds=30         quit after n seconds
//   --report=file.txt    write the measurements there when quitting
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

constexpr int kCell = 20;
constexpr int kBits = 24;

std::wstring g_cmd;
bool g_quit = false;

const wchar_t *option(const wchar_t *name) {
	size_t at = (g_cmd + L" ").find(std::wstring(L"--") + name);
	return at == std::wstring::npos ? nullptr : g_cmd.c_str() + at + 2 + wcslen(name);
}
bool has(const wchar_t *name) { return option(name) != nullptr; }
double number(const wchar_t *name, double fallback) {
	const wchar_t *v = option((std::wstring(name) + L"=").c_str());
	return v ? _wtof(v) : fallback;
}
std::wstring text(const wchar_t *name) {
	const wchar_t *v = option((std::wstring(name) + L"=").c_str());
	return v ? std::wstring(v, wcscspn(v, L" \"")) : L"";
}

double now_us() {
	static LARGE_INTEGER f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return q; }();
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return double(t.QuadPart) * 1e6 / double(f.QuadPart);
}

uint32_t unix_ms() {
	FILETIME ft;
	GetSystemTimePreciseAsFileTime(&ft);
	uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
	return (uint32_t)((t / 10000 - 11644473600000ull) & ((1u << kBits) - 1));
}

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
	if (m == WM_CLOSE || m == WM_DESTROY) g_quit = true;
	return DefWindowProcW(h, m, w, l);
}

HWND make_window(const wchar_t *title, int x, int y, int w, int h) {
	RECT r = { 0, 0, w, h };
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND hwnd = CreateWindowExW(WS_EX_NOACTIVATE, L"gpu_capture_test_app_d3d9", title, WS_OVERLAPPEDWINDOW, x, y,
			r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	return hwnd;
}

void fill(IDirect3DDevice9 *dev, D3DCOLOR color, LONG x, LONG y, LONG w, LONG h) {
	D3DRECT r = { x, y, x + w, y + h };
	dev->Clear(1, &r, D3DCLEAR_TARGET, color, 1.0f, 0);
}

void draw_number(IDirect3DDevice9 *dev, uint32_t value, int y) {
	for (int i = 0; i < kBits; i++) fill(dev, (value >> i) & 1 ? 0x00FFFFFF : 0, i * kCell, y, kCell, kCell);
}

// Rows of cells from the top: frame number, time in ms. The same two rows end the picture.
// Corners of the middle part: red, green / blue, white. Background 0x4080C0. A yellow bar stands
// at x = frame * 8 modulo the width.
void draw_picture(IDirect3DDevice9 *dev, int w, int h, uint32_t frame) {
	fill(dev, 0x004080C0, 0, 0, w, h);
	fill(dev, 0x00FFFF00, (LONG)((uint64_t)frame * 8 % w), 4 * kCell, 16, h - 8 * kCell);
	fill(dev, 0x00FF0000, 0, 2 * kCell, 2 * kCell, 2 * kCell);
	fill(dev, 0x0000FF00, w - 2 * kCell, 2 * kCell, 2 * kCell, 2 * kCell);
	fill(dev, 0x000000FF, 0, h - 4 * kCell, 2 * kCell, 2 * kCell);
	fill(dev, 0x00FFFFFF, w - 2 * kCell, h - 4 * kCell, 2 * kCell, 2 * kCell);
	uint32_t ms = unix_ms();
	for (int y : { 0, h - 2 * kCell }) {
		draw_number(dev, frame, y);
		draw_number(dev, ms, y + kCell);
	}
}

struct Times {
	std::vector<float> us;
	void print(FILE *f, const char *name) {
		if (us.empty()) return;
		std::sort(us.begin(), us.end());
		double sum = 0;
		for (float v : us) sum += v;
		fprintf(f, "%s: frames=%zu mean=%.1f median=%.1f p95=%.1f p99=%.1f max=%.1f us\n", name, us.size(), sum / us.size(),
				us[us.size() / 2], us[us.size() * 95 / 100], us[us.size() * 99 / 100], us.back());
	}
};

struct App {
	HWND window = nullptr, second_window = nullptr;
	IDirect3D9 *d3d = nullptr;
	IDirect3D9Ex *d3d_ex = nullptr;
	IDirect3DDevice9 *dev = nullptr;
	IDirect3DSwapChain9 *second = nullptr;
	D3DPRESENT_PARAMETERS pp = {};
	int resets = 0, failed_resets = 0, lost = 0, leaked = 0, failed_devices = 0;
	HRESULT last_error = S_OK;

	bool load() {
		HMODULE dll = LoadLibraryW(L"d3d9.dll");
		if (!dll) return false;
		if (!has(L"ex")) {
			using Fn = IDirect3D9 *(WINAPI *)(UINT);
			d3d = ((Fn)GetProcAddress(dll, "Direct3DCreate9"))(D3D_SDK_VERSION);
		} else {
			using Fn = HRESULT(WINAPI *)(UINT, IDirect3D9Ex **);
			((Fn)GetProcAddress(dll, "Direct3DCreate9Ex"))(D3D_SDK_VERSION, &d3d_ex);
			d3d = d3d_ex;
		}
		return d3d != nullptr;
	}

	D3DDISPLAYMODEEX fullscreen_mode() const {
		return { sizeof(D3DDISPLAYMODEEX), pp.BackBufferWidth, pp.BackBufferHeight, 0, pp.BackBufferFormat, D3DSCANLINEORDERING_PROGRESSIVE };
	}

	bool create() {
		const DWORD flags = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_NOWINDOWCHANGES;
		D3DDISPLAYMODEEX mode = fullscreen_mode();
		HRESULT hr;
		if (d3d_ex) {
			IDirect3DDevice9Ex *ex = nullptr;
			hr = d3d_ex->CreateDeviceEx(0, D3DDEVTYPE_HAL, window, flags, &pp, pp.Windowed ? nullptr : &mode, &ex);
			dev = ex;
		} else {
			hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, window, flags, &pp, &dev);
		}
		if (FAILED(hr)) {
			failed_devices++;
			last_error = hr;
			return false;
		}
		create_second();
		return true;
	}

	void create_second() {
		if (!second_window) return;
		D3DPRESENT_PARAMETERS p = pp;
		p.BackBufferWidth = 640;
		p.BackBufferHeight = 360;
		p.hDeviceWindow = second_window;
		dev->CreateAdditionalSwapChain(&p, &second);
	}

	void drop_second() {
		if (second) second->Release();
		second = nullptr;
	}

	bool reset() {
		drop_second();
		D3DDISPLAYMODEEX mode = fullscreen_mode();
		HRESULT hr = d3d_ex ? ((IDirect3DDevice9Ex *)dev)->ResetEx(&pp, pp.Windowed ? nullptr : &mode) : dev->Reset(&pp);
		resets++;
		if (FAILED(hr)) {
			failed_resets++;
			last_error = hr;
			return false;
		}
		create_second();
		return true;
	}

	void recreate() {
		drop_second();
		if (dev->Release() != 0) leaked++;
		dev = nullptr;
		create();
	}
};

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int) {
	g_cmd = cmd;
	WNDCLASSW wc = {};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = inst;
	wc.lpszClassName = L"gpu_capture_test_app_d3d9";
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&wc);

	App app;
	app.window = make_window(L"GPU Capture test app (Direct3D 9)", 40, 40, 480, 270);
	if (number(L"chains", 1) > 1) app.second_window = make_window(L"GPU Capture test app (second swap chain)", 40, 360, 320, 180);

	int w = 1280, h = 720;
	swscanf_s(text(L"size").c_str(), L"%dx%d", &w, &h);
	std::wstring format = text(L"format");
	D3DPRESENT_PARAMETERS &pp = app.pp;
	pp.BackBufferWidth = w;
	pp.BackBufferHeight = h;
	pp.BackBufferFormat = format == L"a8" ? D3DFMT_A8R8G8B8 : format == L"r5" ? D3DFMT_R5G6B5 : format == L"a2" ? D3DFMT_A2R10G10B10 : D3DFMT_X8R8G8B8;
	pp.BackBufferCount = 1;
	pp.MultiSampleType = (D3DMULTISAMPLE_TYPE)(int)number(L"msaa", 0);
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.hDeviceWindow = app.window;
	pp.Windowed = TRUE;
	pp.PresentationInterval = has(L"vsync") ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;

	const double start = now_us();
	const double seconds = number(L"seconds", 0), fps = number(L"fps", 0), load_after = number(L"load-after", 0);
	const double resize_every = number(L"resize-every", 0), recreate_every = number(L"recreate-every", 0), fullscreen_every = number(L"fullscreen-every", 0);
	const int load = (int)number(L"load", 0);
	const bool chain_present = has(L"chain-present");
	double next_change = start + 1e6 * std::max({ resize_every, recreate_every, fullscreen_every });
	double next_frame = start;
	uint32_t frame = 0;
	int step = 0;
	bool ready = false, must_reset = false;
	Times before_hook, hooked;
	HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

	while (!g_quit) {
		MSG msg;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		double now = now_us();
		if (seconds > 0 && now - start > seconds * 1e6) break;
		if (!ready) {
			if (now - start < load_after * 1e6) {
				Sleep(20);
				continue;
			}
			if (!app.load() || !app.create()) break;
			ready = true;
		}
		if (resize_every + recreate_every + fullscreen_every > 0 && now > next_change) {
			next_change = now + 1e6 * std::max({ resize_every, recreate_every, fullscreen_every });
			step++;
			if (resize_every > 0) {
				const int sizes[3][2] = { { w, h }, { 1024, 768 }, { 800, 450 } };
				pp.BackBufferWidth = sizes[step % 3][0];
				pp.BackBufferHeight = sizes[step % 3][1];
				must_reset = true;
			}
			if (fullscreen_every > 0) {
				pp.Windowed = !pp.Windowed;
				must_reset = true;
			}
			if (recreate_every > 0) app.recreate();
		}
		if (!app.dev && !app.create()) {
			Sleep(100);
			continue;
		}
		HRESULT level = app.d3d_ex ? S_OK : app.dev->TestCooperativeLevel();
		if (level == D3DERR_DEVICELOST) {
			Sleep(50);
			continue;
		}
		if (level == D3DERR_DEVICENOTRESET || must_reset) {
			must_reset = !app.reset();
			if (must_reset) Sleep(100);
			if (must_reset) continue;
		}

		app.dev->BeginScene();
		for (int i = 0; i < load; i++) fill(app.dev, 0x00102030 + i, 0, 0, pp.BackBufferWidth, pp.BackBufferHeight);
		draw_picture(app.dev, pp.BackBufferWidth, pp.BackBufferHeight, frame);
		app.dev->EndScene();

		IDirect3DSwapChain9 *chain = nullptr;
		if (chain_present) app.dev->GetSwapChain(0, &chain);
		double t0 = now_us();
		HRESULT hr = chain ? chain->Present(nullptr, nullptr, nullptr, nullptr, 0) : app.dev->Present(nullptr, nullptr, nullptr, nullptr);
		double t1 = now_us();
		if (chain) chain->Release();
		if (hr == D3DERR_DEVICELOST) app.lost++;
		if (frame > 100) {
			bool is_hooked = GetModuleHandleW(sizeof(void *) == 8 ? L"gpu_capture_hook.windows.x86_64.dll" : L"gpu_capture_hook.windows.x86_32.dll") != nullptr;
			(is_hooked ? hooked : before_hook).us.push_back((float)(t1 - t0));
		}
		if (app.second) {
			IDirect3DSurface9 *back = nullptr, *previous = nullptr;
			app.second->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &back);
			app.dev->GetRenderTarget(0, &previous);
			app.dev->SetRenderTarget(0, back);
			fill(app.dev, 0x00FF00FF, 0, 0, 640, 360);
			app.dev->SetRenderTarget(0, previous);
			previous->Release();
			back->Release();
			app.second->Present(nullptr, nullptr, nullptr, nullptr, 0);
		}
		frame++;
		if (fps > 0) {
			next_frame = std::max(next_frame + 1e6 / fps, now_us() - 1e6 / fps);
			double wait = next_frame - now_us();
			if (wait > 0) {
				LARGE_INTEGER due;
				due.QuadPart = -(LONGLONG)(wait * 10);
				SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
				WaitForSingleObject(timer, 1000);
			}
		}
	}

	app.drop_second();
	if (app.dev && app.dev->Release() != 0) app.leaked++;
	std::wstring report = text(L"report");
	FILE *f = nullptr;
	if (!report.empty() && _wfopen_s(&f, report.c_str(), L"w") == 0) {
		fprintf(f, "frames=%u seconds=%.1f resets=%d failed_resets=%d lost=%d leaked_devices=%d failed_devices=%d last_error=0x%08lx\n", frame,
				(now_us() - start) / 1e6, app.resets, app.failed_resets, app.lost, app.leaked, app.failed_devices, (unsigned long)app.last_error);
		before_hook.print(f, "Present before the hook");
		hooked.print(f, "Present with the hook");
		fclose(f);
	}
	return 0;
}
