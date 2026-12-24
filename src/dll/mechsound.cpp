#include "mechsound.h"

#include "log.h"

#include <windows.h>
#include <xaudio2.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// MECHANISM SOUNDS (2026-12-24, v0.1): see mechsound.h. One worker thread owns XAudio2 (made on the first Play, never on a game
// or animation thread); each Play is queued and played on a source voice of its own, destroyed once its buffer has played.
// No game memory is read or written here.
namespace bpvr::mechsound {
namespace {

struct Clip
{
    std::vector<unsigned char> format; // the WAV's fmt chunk, at least sizeof(WAVEFORMATEX)
    std::vector<unsigned char> data;
};
struct Request
{
    std::string kind, event;
    float volume = 1.0f;
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<Request> g_queue; // under g_mutex
bool g_started = false;      // under g_mutex
bool g_dead = false;         // under g_mutex: XAudio2 didn't start
std::atomic<int> g_found{0};

// A RIFF / WAVE file's fmt and data chunks. False: no file, or not a WAV this can play.
bool LoadWav(const std::string& path, Clip* out)
{
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f)
        return false;
    std::vector<unsigned char> b;
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && b.size() < 64u * 1024u * 1024u)
        b.insert(b.end(), buf, buf + n);
    fclose(f);
    if (b.size() < 12 || memcmp(b.data(), "RIFF", 4) != 0 || memcmp(b.data() + 8, "WAVE", 4) != 0)
        return false;
    size_t at = 12;
    while (at + 8 <= b.size())
    {
        uint32_t len = 0;
        memcpy(&len, b.data() + at + 4, 4);
        const size_t body = at + 8;
        const size_t have = std::min<size_t>(len, b.size() - body);
        if (memcmp(b.data() + at, "fmt ", 4) == 0 && have >= 16)
        {
            out->format.assign(b.data() + body, b.data() + body + have);
            if (out->format.size() < sizeof(WAVEFORMATEX))
                out->format.resize(sizeof(WAVEFORMATEX), 0); // (a 16-byte PCM fmt: cbSize 0)
        }
        else if (memcmp(b.data() + at, "data", 4) == 0)
            out->data.assign(b.data() + body, b.data() + body + have);
        at = body + len + (len & 1);
    }
    if (out->format.empty() || out->data.empty())
        return false;
    const WAVEFORMATEX* w = reinterpret_cast<const WAVEFORMATEX*>(out->format.data());
    return (w->wFormatTag == WAVE_FORMAT_PCM || w->wFormatTag == 3 /* IEEE float */ || w->wFormatTag == 0xFFFE /* extensible */) &&
           w->nChannels >= 1 && w->nChannels <= 2 && w->nSamplesPerSec >= 8000 && w->nBlockAlign > 0;
}

void Worker()
{
    // COM for XAudio2 (ole32 loaded at run time: no import added to the proxy).
    if (HMODULE ole = LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto co = reinterpret_cast<HRESULT(WINAPI*)(LPVOID, DWORD)>(GetProcAddress(ole, "CoInitializeEx")))
            co(nullptr, COINIT_MULTITHREADED);
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    HMODULE dll = LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using CreateFn = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
    CreateFn create = dll ? reinterpret_cast<CreateFn>(GetProcAddress(dll, "XAudio2Create")) : nullptr;
    HRESULT hr = create ? create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR) : E_FAIL;
    if (SUCCEEDED(hr) && xa)
        hr = xa->CreateMasteringVoice(&master);
    if (FAILED(hr) || !master)
    {
        BPVR_LOG("mechanism sounds: XAudio2 didn't start (xaudio2_9.dll %s, hr %08lX): no mechanism sounds this session", dll ? "loaded" : "missing",
                 static_cast<unsigned long>(hr));
        if (xa)
            xa->Release();
        std::lock_guard<std::mutex> lock(g_mutex);
        g_queue.clear();
        g_dead = true; // (Play queues nothing more)
        return;
    }
    const std::string folder = ModuleFolder() + "bpvr_sounds\\";
    {
        int count = 0;
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((folder + "*.wav").c_str(), &fd);
        std::string names;
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                ++count;
                if (names.size() < 400)
                    names += std::string(names.empty() ? "" : ", ") + fd.cFileName;
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        g_found.store(count);
        BPVR_LOG("mechanism sounds: XAudio2 started; %d WAV file(s) in %s%s%s", count, folder.c_str(), count ? ": " : " (none: nothing plays)", names.c_str());
    }
    std::map<std::string, std::unique_ptr<Clip>> cache; // name -> clip (nullptr: no such file / not playable)
    auto clipFor = [&](const std::string& name) -> const Clip* {
        auto it = cache.find(name);
        if (it == cache.end())
        {
            auto c = std::make_unique<Clip>();
            const bool ok = LoadWav(folder + name + ".wav", c.get());
            it = cache.emplace(name, ok ? std::move(c) : nullptr).first;
        }
        return it->second.get();
    };
    std::vector<IXAudio2SourceVoice*> voices;
    int playLogs = 0;
    for (;;)
    {
        Request q;
        bool have = false;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::milliseconds(100), [] { return !g_queue.empty(); });
            if (!g_queue.empty())
            {
                q = std::move(g_queue.front());
                g_queue.pop_front();
                have = true;
            }
        }
        // Finished voices out.
        for (size_t i = 0; i < voices.size();)
        {
            XAUDIO2_VOICE_STATE st{};
            voices[i]->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
            if (st.BuffersQueued == 0)
            {
                voices[i]->DestroyVoice();
                voices[i] = voices.back();
                voices.pop_back();
            }
            else
                ++i;
        }
        if (!have)
            continue;
        const Clip* c = nullptr;
        std::string used;
        if (!q.kind.empty())
        {
            used = q.kind + "_" + q.event;
            c = clipFor(used);
        }
        if (!c)
        {
            used = q.event;
            c = clipFor(used);
        }
        if (!c || voices.size() >= 16)
        {
            if (playLogs < 60)
            {
                ++playLogs;
                BPVR_LOG("mechanism sounds: %s%s%s -- %s", q.kind.c_str(), q.kind.empty() ? "" : "_", q.event.c_str(),
                         !c ? "no WAV for it (nothing played)" : "16 already playing (skipped)");
            }
            continue;
        }
        IXAudio2SourceVoice* v = nullptr;
        if (FAILED(xa->CreateSourceVoice(&v, reinterpret_cast<const WAVEFORMATEX*>(c->format.data()))) || !v)
            continue;
        XAUDIO2_BUFFER xb{};
        xb.AudioBytes = static_cast<UINT32>(c->data.size());
        xb.pAudioData = c->data.data();
        xb.Flags = XAUDIO2_END_OF_STREAM;
        v->SetVolume(q.volume);
        if (FAILED(v->SubmitSourceBuffer(&xb)) || FAILED(v->Start(0)))
        {
            v->DestroyVoice();
            continue;
        }
        voices.push_back(v);
        if (playLogs < 60)
        {
            ++playLogs;
            BPVR_LOG("mechanism sounds: played %s.wav (volume %.0f%%)", used.c_str(), q.volume * 100.0f);
        }
    }
}

} // namespace

void Play(const char* kind, const char* event, float volume)
{
    if (!event || !*event || volume <= 0.0f)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_started)
    {
        g_started = true;
        std::thread(Worker).detach();
    }
    if (!g_dead && g_queue.size() < 32)
        g_queue.push_back({kind ? kind : "", event, volume > 2.0f ? 2.0f : volume});
    g_cv.notify_one();
}

int FilesFound() { return g_found.load(); }

} // namespace bpvr::mechsound
