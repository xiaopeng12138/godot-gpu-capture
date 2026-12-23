// gpu_capture_test_app.exe - small D3D11 app for testing the hook without a real game.
// Renders moving colour bars into a 1080x1920 swap chain as fast as it can (or with vsync:
// pass --vsync). Capture it with ProcessCapture.target_process = "gpu_capture_test_app.exe".
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cstdio>

#pragma comment(lib, "d3d11.lib")

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
	if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
	return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int) {
	bool vsync = wcsstr(cmd, L"--vsync") != nullptr;
	// --overlay: act like another overlay in the process. It keeps the Present address it finds
	// once a hook is installed and calls that from then on, also after the hook was removed.
	using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
	bool overlay = wcsstr(cmd, L"--overlay") != nullptr;
	PresentFn first_present = nullptr, kept_present = nullptr;
	const UINT W = 1080, H = 1920;
	WNDCLASSW wc = {};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = inst;
	wc.lpszClassName = L"gpu_capture_test_app";
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&wc);
	RECT r = { 0, 0, 270, 480 };
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND hwnd = CreateWindowW(wc.lpszClassName, L"GPU Capture test app", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
			40, 40, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);

	DXGI_SWAP_CHAIN_DESC sd = {};
	sd.BufferCount = 2;
	sd.BufferDesc.Width = W;
	sd.BufferDesc.Height = H;
	sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.OutputWindow = hwnd;
	sd.SampleDesc.Count = 1;
	sd.Windowed = TRUE;
	sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	IDXGISwapChain *swap = nullptr;
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
				D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &ctx)))
		return 1;
	ID3D11DeviceContext1 *ctx1 = nullptr;
	ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1);

	// --bench-sync: measure the CPU cost of GPU-sync options a hook could use per frame.
	bool bench = wcsstr(cmd, L"--bench-sync") != nullptr;
	ID3D11Device5 *dev5 = nullptr;
	ID3D11DeviceContext4 *ctx4 = nullptr;
	ID3D11Fence *fence = nullptr, *lfence = nullptr;
	HANDLE fh = nullptr;
	ID3D11Texture2D *shared_plain = nullptr, *shared_km = nullptr;
	IDXGIKeyedMutex *km = nullptr;
	ID3D11Query *evq = nullptr;
	if (bench) {
		dev->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5);
		ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4);
		dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void **)&fence);
		fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fh);
		dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&lfence);
		D3D11_TEXTURE2D_DESC d = {};
		d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
		dev->CreateTexture2D(&d, nullptr, &shared_plain);
		d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
		dev->CreateTexture2D(&d, nullptr, &shared_km);
		shared_km->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **)&km);
		D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
		dev->CreateQuery(&qd, &evq);
	}
	const int kVariants = 7;
	const wchar_t *vname[kVariants] = { L"copy only (no sync)", L"copy + Flush before Present (Spout-like)",
		L"copy + shared fence Signal before Present", L"copy + shared fence Signal after Present",
		L"copy + keyed mutex acquire/release", L"copy + local (non-shared) fence Signal after Present",
		L"copy + event query End (poll later)" };
	double vsum[kVariants] = {};
	double vpresent[kVariants] = {};
	int vframe = 0, variant = 0;
	const int kPerVariant = 3000;
	UINT64 fv = 0;

	LARGE_INTEGER f, t0, t;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	MSG msg;
	long frames = 0;
	LARGE_INTEGER last_title = t0;
	for (;;) {
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) return 0;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		QueryPerformanceCounter(&t);
		float s = float(double(t.QuadPart - t0.QuadPart) / f.QuadPart);
		ID3D11Texture2D *bb = nullptr;
		swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
		ID3D11RenderTargetView *rtv = nullptr;
		dev->CreateRenderTargetView(bb, nullptr, &rtv);
		float bg[4] = { 0.05f, 0.05f, 0.1f, 1.0f };
		ctx1->ClearView(rtv, bg, nullptr, 0);
		// 8 horizontal bars sweeping down at different speeds + a moving vertical bar:
		// any tearing or stale slot shows up as a broken bar.
		for (int i = 0; i < 8; i++) {
			float c[4] = { 0.5f + 0.5f * sinf(s * 2 + i), 0.5f + 0.5f * sinf(s * 3 + i * 2), 0.5f + 0.5f * sinf(s * 5 + i * 3), 1 };
			LONG y = (LONG)(fmodf(s * (150.0f + i * 60.0f), (float)H));
			D3D11_RECT rc = { 0, y, (LONG)W, y + 60 };
			ctx1->ClearView(rtv, c, &rc, 1);
		}
		float white[4] = { 1, 1, 1, 1 };
		LONG x = (LONG)(fmodf(s * 400.0f, (float)W));
		D3D11_RECT vb = { x, 0, x + 24, (LONG)H };
		ctx1->ClearView(rtv, white, &vb, 1);
		rtv->Release();
		bb->Release();
		if (bench && variant < kVariants) {
			ID3D11Texture2D *src = nullptr;
			swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&src);
			LARGE_INTEGER a, b, c, d2;
			QueryPerformanceCounter(&a);
			switch (variant) {
				case 0: ctx->CopyResource(shared_plain, src); break;
				case 1: ctx->CopyResource(shared_plain, src); ctx->Flush(); break;
				case 2: ctx->CopyResource(shared_plain, src); ctx4->Signal(fence, ++fv); break;
				case 3: case 5: case 6: ctx->CopyResource(shared_plain, src); break;
				case 4: km->AcquireSync(0, 0); ctx->CopyResource(shared_km, src); km->ReleaseSync(0); break;
			}
			if (variant == 6) ctx->End(evq);
			QueryPerformanceCounter(&b);
			swap->Present(0, 0);
			QueryPerformanceCounter(&c);
			if (variant == 3) ctx4->Signal(fence, ++fv);
			if (variant == 5) ctx4->Signal(lfence, ++fv);
			QueryPerformanceCounter(&d2);
			src->Release();
			if (vframe >= 200) { // skip warm-up
				vsum[variant] += double((b.QuadPart - a.QuadPart) + (d2.QuadPart - c.QuadPart)) * 1e6 / f.QuadPart;
				vpresent[variant] += double(c.QuadPart - b.QuadPart) * 1e6 / f.QuadPart;
			}
			if (++vframe == kPerVariant + 200) {
				vframe = 0;
				variant++;
				if (variant == kVariants) {
					FILE *fp = nullptr;
					_wfopen_s(&fp, L"gpu_capture_sync_bench.txt", L"w");
					for (int i = 0; i < kVariants; i++) {
						fwprintf(fp, L"%-55s  sync CPU %7.2f us/frame   Present %7.2f us   total %7.2f us\n", vname[i],
								vsum[i] / kPerVariant, vpresent[i] / kPerVariant, (vsum[i] + vpresent[i]) / kPerVariant);
					}
					fclose(fp);
					PostQuitMessage(0);
				}
			}
		} else {
			if (overlay && !kept_present) {
				auto current = (PresentFn)(*reinterpret_cast<void ***>(swap))[8];
				if (!first_present) first_present = current;
				if (current != first_present) kept_present = current;
			}
			if (overlay) Sleep(8); // time spent outside Present, like a real game
			if (kept_present) kept_present(swap, vsync ? 1 : 0, 0);
			else swap->Present(vsync ? 1 : 0, 0);
		}
		frames++;
		if (double(t.QuadPart - last_title.QuadPart) / f.QuadPart >= 1.0) {
			wchar_t title[128];
			swprintf_s(title, L"GPU Capture test app - %.1f fps", frames * double(f.QuadPart) / double(t.QuadPart - last_title.QuadPart));
			SetWindowTextW(hwnd, title);
			frames = 0;
			last_title = t;
		}
	}
}
