#include "vkscope.h"

#include "log.h"
#include "settings.h"

#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

// SCOPE RENDER IN THE VULKAN HOST (vkscope.h; feature/vulkan, 2026-12-30). How verified: built; untested in game.

namespace bpvr::vr {
// (vr_runtime.cpp: the slot device and the KMT import the hand-off uses, and its VkFormat -> DXGI map)
ID3D11Device* SlotDeviceForVk(const vkhost::DeviceInfo& dev);
bool ImportSharedTextureVk(const vkhost::DeviceInfo& dev, HANDLE handle, VkFormat format, VkExtent2D extent, VkImage* image, VkDeviceMemory* memory,
                           char* why, size_t whySize);
DXGI_FORMAT DxgiFormatForVk(VkFormat format);
} // namespace bpvr::vr

namespace bpvr::vkscope {
namespace {

template <typename T>
void SafeRelease(T*& p)
{
    if (p)
        p->Release();
    p = nullptr;
}

// ---- the hidden window ----
std::mutex g_winMutex;
std::atomic<HWND> g_hwnd{nullptr};
std::atomic<int> g_winSize{0};
bool g_winTried = false;

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    // (never shown, never activated: the defaults; WM_CLOSE ignored -- the window lives as long as the game)
    if (msg == WM_CLOSE)
        return 0;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void WindowThread(int size, HANDLE ready)
{
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"BreakpointVRScopeView";
    RegisterClassExW(&wc); // (fails harmlessly if registered already)
    // WS_POPUP: no frame, so the client area is the whole N x N. Tool window + no-activate: never in Alt-Tab, never takes focus. Not
    // WS_VISIBLE: never shown.
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Breakpoint VR scope view", WS_POPUP, 0, 0, size, size,
                                nullptr, nullptr, inst, nullptr);
    RECT client{};
    if (hwnd)
        GetClientRect(hwnd, &client);
    g_winSize.store(hwnd ? static_cast<int>(client.right - client.left) : 0);
    g_hwnd.store(hwnd);
    BPVR_LOG("scope render (Vulkan): our hidden window %p made (client %ldx%ld, asked %dx%d; error %lu)", static_cast<void*>(hwnd),
             client.right - client.left, client.bottom - client.top, size, size, hwnd ? 0ul : GetLastError());
    SetEvent(ready);
    if (!hwnd)
        return;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

thread_local bool t_creating = false;
std::atomic<VkSurfaceKHR> g_surface{VK_NULL_HANDLE};

// ---- the frame's scope camera, and the one that went with the shared image ----
std::mutex g_metaMutex;
Meta g_current;   // the last frame update's (game thread writes, present thread reads)
std::mutex g_submitMutex;
Meta g_committed; // the shared texture's (under g_submitMutex)
std::atomic<bool> g_active{false};

// ---- the shared texture (present thread; the worker reads handle / generation / format under g_shareMutex) ----
struct Share
{
    ID3D11Texture2D* tex = nullptr; // on the slot device (it owns the shared memory)
    HANDLE handle = nullptr;        // KMT
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    int generation = 0;
    bool failed = false; // this format / extent failed: not tried again until they change
};
std::mutex g_shareMutex;
Share g_share;

// ---- counts (10 s) ----
std::atomic<long long> g_presents{0}, g_copied{0}, g_notRendered{0}, g_noShare{0}, g_refused{0}, g_errors{0};
std::atomic<long long> g_taken{0}, g_drawnScope{0}, g_drawnEye{0};

// ---- the worker's side (worker thread only) ----
struct Worker
{
    ID3D11Device* device = nullptr; // (not AddRef'd: the worker's, alive while it calls)
    int generation = -1;
    ID3D11Texture2D* shared = nullptr;
    IDXGIKeyedMutex* km = nullptr;
    ID3D11Texture2D* local[2] = {};
    ID3D11ShaderResourceView* srv[2] = {};
    Meta meta[2];
    int write = 0, shown = -1;
    bool failed = false;
    unsigned long long nextLog = 0;
    int lines = 0;
};
Worker g_w;

void ReleaseWorker()
{
    for (int i = 0; i < 2; ++i)
    {
        SafeRelease(g_w.srv[i]);
        SafeRelease(g_w.local[i]);
    }
    SafeRelease(g_w.km);
    SafeRelease(g_w.shared);
    g_w.write = 0;
    g_w.shown = -1;
    g_w.failed = false;
}

// The local copy's format and its view's: the 8-bit families as their typeless twin viewed UNORM -- the encoded values as they are, the way
// the eye's pixels are sampled (scoperender.cpp Formats).
void LocalFormats(DXGI_FORMAT f, DXGI_FORMAT* tex, DXGI_FORMAT* view)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        *tex = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        *view = DXGI_FORMAT_R8G8B8A8_UNORM;
        return;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        *tex = DXGI_FORMAT_B8G8R8A8_TYPELESS;
        *view = DXGI_FORMAT_B8G8R8A8_UNORM;
        return;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        *tex = DXGI_FORMAT_R10G10B10A2_TYPELESS;
        *view = DXGI_FORMAT_R10G10B10A2_UNORM;
        return;
    default:
        *tex = f;
        *view = f;
        return;
    }
}

void Log10s()
{
    const unsigned long long now = GetTickCount64();
    if (now < g_w.nextLog)
        return;
    const bool first = g_w.nextLog == 0;
    g_w.nextLog = now + 10000;
    const long long presents = g_presents.exchange(0), copied = g_copied.exchange(0), notRendered = g_notRendered.exchange(0),
                    noShare = g_noShare.exchange(0), refused = g_refused.exchange(0), errors = g_errors.exchange(0), taken = g_taken.exchange(0),
                    drawnScope = g_drawnScope.exchange(0), drawnEye = g_drawnEye.exchange(0);
    if (first || (!presents && !drawnScope && !drawnEye))
        return;
    BPVR_LOG_AT(g_w.lines++ < 120 ? LogLevel::Event : LogLevel::Detail,
                "scope render (Vulkan, 10 s): game presents with our top-band view %lld -- copied %lld, view not rendered %lld, no shared texture %lld, refused "
                "(the worker held it, or the last copy still running) %lld, errors %lld; taken by the worker %lld; optic windows drawn from the scope image %lld, from the eye's "
                "pixels %lld",
                presents, copied, notRendered, noShare, refused, errors, taken, drawnScope, drawnEye);
}

} // namespace

HWND Window(int sizePx)
{
    if (HWND h = g_hwnd.load())
        return h;
    std::lock_guard<std::mutex> lock(g_winMutex);
    if (HWND h = g_hwnd.load())
        return h;
    if (g_winTried)
        return nullptr;
    g_winTried = true;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready)
        return nullptr;
    try
    {
        std::thread(WindowThread, sizePx, ready).detach();
    }
    catch (...)
    {
        CloseHandle(ready);
        BPVR_ERROR("scope render (Vulkan): the hidden window's thread could not be started");
        return nullptr;
    }
    const DWORD w = WaitForSingleObject(ready, 3000);
    CloseHandle(ready);
    if (w != WAIT_OBJECT_0)
        BPVR_ERROR("scope render (Vulkan): the hidden window wasn't made within 3 s");
    return g_hwnd.load();
}

int WindowSize() { return g_winSize.load(); }

bool IsScopeWindow(HWND hwnd)
{
    const HWND mine = g_hwnd.load(std::memory_order_relaxed);
    return mine && hwnd == mine;
}

void SetCreating(bool on) { t_creating = on; }
bool Creating() { return t_creating; }

void NoteSurface(VkSurfaceKHR surface)
{
    const VkSurfaceKHR before = g_surface.exchange(surface);
    if (before != surface)
        BPVR_LOG("scope render (Vulkan): our window's surface %p (before %p) -- its caps answered as they are", static_cast<void*>(surface),
                 static_cast<void*>(before));
}

VkSurfaceKHR Surface() { return g_surface.load(); }

std::atomic<long long> g_acquires{0};

void NoteAcquire(uint32_t index, int result)
{
    const long long n = ++g_acquires;
    if (n <= 12)
        BPVR_LOG("scope render (Vulkan): the engine acquires our window's image %u (result %d, thread %lu, acquire #%lld)", index, result,
                 GetCurrentThreadId(), n);
}

long long Acquires() { return g_acquires.load(); }

std::atomic<unsigned long long> g_frameUpdateMs{0}; // (GetTickCount64 of the last frame update's scope step)
std::atomic<DWORD> g_frameUpdateThread{0};

void NoteFrame(const Meta& m)
{
    {
        std::lock_guard<std::mutex> lock(g_metaMutex);
        g_current = m;
    }
    g_frameUpdateMs.store(GetTickCount64(), std::memory_order_relaxed);
    g_frameUpdateThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void LogGameAcquire(int result)
{
    // (2026-12-30, user: "Can we just do this [create the window at startup] and hide it when the setting is off?" -- where the engine
    // sets a window output up each frame: the stack of its own acquire on the game's window, vk+RVAs, and how far it lies from the frame
    // update. First 6 acquires, then one every 10 s, 16 lines a session.)
    static std::atomic<int> calls{0}, lines{0};
    static std::atomic<unsigned long long> nextAt{0};
    const int n = ++calls;
    const unsigned long long now = GetTickCount64();
    if (n > 6 && now < nextAt.load())
        return;
    if (lines.fetch_add(1) >= 16)
        return;
    nextAt.store(now + 10000);
    void* frames[28] = {};
    const USHORT got = CaptureStackBackTrace(0, 28, frames, nullptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const uintptr_t end = base + nt->OptionalHeader.SizeOfImage;
    char text[700] = "";
    size_t used = 0;
    for (USHORT i = 0; i < got && used + 16 < sizeof(text); ++i)
    {
        const uintptr_t a = reinterpret_cast<uintptr_t>(frames[i]);
        if (a >= base && a < end)
            used += static_cast<size_t>(snprintf(text + used, sizeof(text) - used, " vk+%IX", a - base));
    }
    const unsigned long long fu = g_frameUpdateMs.load();
    BPVR_LOG("scope render (Vulkan) diag: the engine acquires the GAME's window image (#%d, result %d, thread %lu; the last frame update %lld ms "
             "ago on thread %lu); stack:%s",
             n, result, GetCurrentThreadId(), fu ? static_cast<long long>(now - fu) : -1ll, g_frameUpdateThread.load(), text);
}

Meta CurrentFrame()
{
    std::lock_guard<std::mutex> lock(g_metaMutex);
    return g_current;
}

bool EnsureShareVk(const vkhost::DeviceInfo& dev, VkFormat format, VkExtent2D extent, ShareVk* out)
{
    std::lock_guard<std::mutex> lock(g_shareMutex);
    Share& s = g_share;
    const bool same = s.format == format && s.extent.width == extent.width && s.extent.height == extent.height;
    if (same && s.image)
    {
        out->image = s.image;
        out->memory = s.memory;
        return true;
    }
    if (same && s.failed)
        return false;
    // (a new format / extent: a new swapchain, whose predecessor's hook submits were waited at its destroy -- vkhost.cpp -- so the old
    // import can go; the worker reopens at the new generation and keeps its own reference to the old texture until then)
    if (s.image)
        dev.fn.vkDestroyImage(dev.device, s.image, nullptr);
    if (s.memory)
        dev.fn.vkFreeMemory(dev.device, s.memory, nullptr);
    s.image = VK_NULL_HANDLE;
    s.memory = VK_NULL_HANDLE;
    SafeRelease(s.tex);
    s.handle = nullptr;
    s.format = format;
    s.extent = extent;
    s.failed = true; // (until made below)
    ++s.generation;
    s.dxgi = vr::DxgiFormatForVk(format);
    ID3D11Device* slotDevice = vr::SlotDeviceForVk(dev);
    char why[200] = "";
    if (s.dxgi == DXGI_FORMAT_UNKNOWN)
        snprintf(why, sizeof(why), "the swapchain's VkFormat %d has no DXGI twin here", static_cast<int>(format));
    else if (!slotDevice)
        snprintf(why, sizeof(why), "no slot device (the hand-off's: see its line)");
    else
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = extent.width;
        d.Height = extent.height;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = s.dxgi;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        IDXGIResource* res = nullptr;
        HRESULT hr = slotDevice->CreateTexture2D(&d, nullptr, &s.tex);
        if (SUCCEEDED(hr))
            hr = s.tex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&res));
        if (SUCCEEDED(hr))
            hr = res->GetSharedHandle(&s.handle);
        SafeRelease(res);
        if (FAILED(hr))
            snprintf(why, sizeof(why), "the shared texture %ux%u DXGI %d could not be made (hr 0x%08lX)", extent.width, extent.height,
                     static_cast<int>(s.dxgi), static_cast<unsigned long>(hr));
        else if (vr::ImportSharedTextureVk(dev, s.handle, format, extent, &s.image, &s.memory, why, sizeof(why)))
            s.failed = false;
    }
    if (s.failed)
    {
        SafeRelease(s.tex);
        s.handle = nullptr;
        BPVR_ERROR("scope render (Vulkan): no shared texture for our window's image (%s) -- the optic keeps the eye's pixels", why);
        return false;
    }
    BPVR_LOG("scope render (Vulkan): the shared texture made, %ux%u VkFormat %d = DXGI %d (generation %d)", extent.width, extent.height,
             static_cast<int>(format), static_cast<int>(s.dxgi), s.generation);
    out->image = s.image;
    out->memory = s.memory;
    return true;
}

void BeginSubmit() { g_submitMutex.lock(); }

void EndSubmit(bool submitted, const Meta& m)
{
    if (submitted)
    {
        g_committed = m;
        g_active.store(true);
    }
    g_submitMutex.unlock();
}

std::atomic<unsigned long long> g_cornerTest{0}; // n | x << 16 | y << 32
void SetCornerTest(int n, int x, int y)
{
    g_cornerTest.store(n > 0 ? (static_cast<unsigned long long>(n & 0xFFFF) | static_cast<unsigned long long>(x & 0xFFFF) << 16 |
                                static_cast<unsigned long long>(y & 0xFFFF) << 32)
                             : 0ull);
}
bool CornerTest(int* n, int* x, int* y)
{
    const unsigned long long v = g_cornerTest.load();
    *n = static_cast<int>(v & 0xFFFF);
    *x = static_cast<int>((v >> 16) & 0xFFFF);
    *y = static_cast<int>((v >> 32) & 0xFFFF);
    return *n > 0;
}

// MEMORY RECYCLING (vkscope.h)
std::atomic<unsigned long long> g_recycleUntil{0};
void SetRecycleWanted(bool on)
{
    if (on)
        g_recycleUntil.store(GetTickCount64() + 3000);
}
bool Recycle() { return GetTickCount64() < g_recycleUntil.load(); }

// THE MAIN VIEW'S PICTURE BACK (vkscope.h)
std::atomic<bool> g_mainFix{false};
std::mutex g_mainFinalMutex;
uint64_t g_mainFinalImage = 0; // (under g_mainFinalMutex)
int g_mainFinalLayout = 0;
uint32_t g_mainFinalW = 0, g_mainFinalH = 0;
void SetMainFix(bool on) { g_mainFix.store(on); }
bool MainFix() { return g_mainFix.load(); }
void NoteMainFinal(uint64_t image, int layout, uint32_t w, uint32_t h)
{
    std::lock_guard<std::mutex> lock(g_mainFinalMutex);
    g_mainFinalImage = image;
    g_mainFinalLayout = layout;
    g_mainFinalW = w;
    g_mainFinalH = h;
}
bool MainFinal(uint64_t* image, int* layout, uint32_t* w, uint32_t* h)
{
    std::lock_guard<std::mutex> lock(g_mainFinalMutex);
    *image = g_mainFinalImage;
    *layout = g_mainFinalLayout;
    *w = g_mainFinalW;
    *h = g_mainFinalH;
    return g_mainFinalImage != 0;
}

// SCOPE CAPTURE (vkscope.h)
std::atomic<int> g_captureSize{0}, g_capturedSize{0};
std::atomic<bool> g_captureTaken{false};
void NextCaptureFrame()
{
    g_captureTaken.store(false);
}
void SetCaptureSize(int n) { g_captureSize.store(n); }
int CaptureSize() { return g_captureSize.load(); }
bool TakeCapture()
{
    bool expected = false;
    return g_captureTaken.compare_exchange_strong(expected, true);
}
void NoteCaptured(int n) { g_capturedSize.store(n); }
int CapturedSize() { return g_capturedSize.load(); }

void NotePresent(bool rendered, int outcome)
{
    ++g_presents;
    (void)rendered;
    switch (outcome)
    {
    case 0:
        ++g_copied;
        break;
    case 1:
        ++g_notRendered;
        break;
    case 2:
        ++g_noShare;
        break;
    case 3:
        ++g_refused;
        break;
    default:
        ++g_errors;
        break;
    }
}

void WorkerPoll(ID3D11Device* device)
{
    Log10s();
    if (!device || !g_active.load())
        return;
    HANDLE handle = nullptr;
    int generation = -1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lock(g_shareMutex);
        if (!g_share.failed && g_share.handle)
        {
            handle = g_share.handle;
            generation = g_share.generation;
            format = g_share.dxgi;
            w = g_share.extent.width;
            h = g_share.extent.height;
        }
    }
    if (!handle)
        return;
    if (device != g_w.device || generation != g_w.generation)
    {
        ReleaseWorker();
        g_w.device = device;
        g_w.generation = generation;
        DXGI_FORMAT texFormat = format, viewFormat = format;
        LocalFormats(format, &texFormat, &viewFormat);
        HRESULT hr = device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&g_w.shared));
        if (SUCCEEDED(hr))
            hr = g_w.shared->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&g_w.km));
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = texFormat;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = viewFormat;
        v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        v.Texture2D.MipLevels = 1;
        for (int i = 0; i < 2 && SUCCEEDED(hr); ++i)
        {
            hr = device->CreateTexture2D(&d, nullptr, &g_w.local[i]);
            if (SUCCEEDED(hr))
                hr = device->CreateShaderResourceView(g_w.local[i], &v, &g_w.srv[i]);
        }
        if (FAILED(hr))
        {
            ReleaseWorker();
            g_w.failed = true;
            BPVR_ERROR("scope render (Vulkan): the worker couldn't open the shared scope texture (hr 0x%08lX) -- the optic keeps the eye's pixels",
                       static_cast<unsigned long>(hr));
        }
        else
            BPVR_LOG("scope render (Vulkan): the worker opened the shared scope texture (generation %d, %ux%u DXGI %d viewed as %d)", generation, w, h,
                     static_cast<int>(format), static_cast<int>(viewFormat));
    }
    if (g_w.failed || !g_w.km)
        return;
    if (g_w.km->AcquireSync(1, 0) != S_OK)
        return; // (no new image since the last one taken)
    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    if (ctx)
    {
        ctx->CopyResource(g_w.local[g_w.write], g_w.shared);
        ctx->Release();
    }
    g_w.km->ReleaseSync(0);
    if (!ctx)
        return;
    {
        std::lock_guard<std::mutex> lock(g_submitMutex); // (waits for a copy's submit section in flight: this image's meta is in by then)
        g_w.meta[g_w.write] = g_committed;
    }
    g_w.shown = g_w.write;
    g_w.write ^= 1;
    ++g_taken;
}

bool ForStamp(const vr::FrameStamp& stamp, scoperender::Shown* out)
{
    const vr::ScopeStamp& s = stamp.scope;
    if (!out || !s.srLive || s.type != 2 || g_w.shown < 0 || !g_w.srv[g_w.shown])
        return false;
    const Meta& m = g_w.meta[g_w.shown];
    // (as GRB.exe's: this aiming episode's image only, from its 2nd rendered frame on -- the first after an unskip carries the last episode's
    // TAA history)
    if (m.episode != s.srEpisode || m.index < 2 || !(m.tan > 0.0f))
        return false;
    out->srv = g_w.srv[g_w.shown];
    out->srv->AddRef();
    memcpy(out->pos, m.pos, sizeof(out->pos));
    memcpy(out->axes, m.axes, sizeof(out->axes));
    out->tan = m.tan;
    return true;
}

void NoteDrawn(bool fromScopeImage)
{
    if (fromScopeImage)
        ++g_drawnScope;
    else
        ++g_drawnEye;
}

bool Active() { return g_active.load(); }

} // namespace bpvr::vkscope
