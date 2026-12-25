#include "desktop-exclude-source.hpp"

#include <obs-module.h>
#include <util/platform.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <objbase.h>
#include <propidl.h>
#include <propsys.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace obsmp {
namespace {

constexpr const char *kDesktopExcludeSourceId = "obs_music_desktop_exclude";
constexpr const char *kDesktopExcludeName = "Audio Output Capture (No Music)";
constexpr const char *kPropDeviceId = "device_id";
constexpr const char *kDeviceAll = "all";
constexpr const char *kDeviceDefault = "default";
constexpr const char *kMusicMuteSentinel = "__mute__";

constexpr uint32_t kMixSampleRate = 48000;
constexpr uint16_t kMixChannels = 2;
constexpr uint32_t kMixChunkFrames = 480; // 10 ms at 48 kHz
constexpr size_t kMaxPidBufferSamples = kMixSampleRate * kMixChannels / 4; // 250 ms cap

struct DesktopExcludeContext;

std::mutex g_stateMutex;
std::string g_musicOutputDeviceName; // "" = default, "__mute__" = off, else friendly name
std::atomic<uint64_t> g_musicOutputRev{1};
std::vector<DesktopExcludeContext *> g_activeInstances;

std::string wideToUtf8(const wchar_t *wstr)
{
    if (!wstr || !*wstr)
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1)
        return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string &str)
{
    if (str.empty())
        return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
    if (needed <= 1)
        return {};
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), needed);
    return out;
}

std::string getDeviceIdUtf8(IMMDevice *dev)
{
    if (!dev)
        return {};
    LPWSTR rawId = nullptr;
    if (FAILED(dev->GetId(&rawId)) || !rawId)
        return {};
    std::string id = wideToUtf8(rawId);
    CoTaskMemFree(rawId);
    return id;
}

std::string getDeviceFriendlyNameUtf8(IMMDevice *dev)
{
    if (!dev)
        return {};
    IPropertyStore *ps = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps)) || !ps)
        return {};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    static const PROPERTYKEY kPkeyFriendlyName = {
        {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    std::string name;
    if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR &&
        pv.pwszVal) {
        name = wideToUtf8(pv.pwszVal);
    }
    PropVariantClear(&pv);
    ps->Release();
    return name;
}

struct RenderDeviceEntry {
    std::string id;
    std::string name;
};

std::vector<RenderDeviceEntry> enumerateActiveRenderDevices()
{
    std::vector<RenderDeviceEntry> out;
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInited = SUCCEEDED(hrCom);

    IMMDeviceEnumerator *en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator),
                                   reinterpret_cast<void **>(&en))) &&
        en) {
        IMMDeviceCollection *col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
            UINT count = 0;
            if (SUCCEEDED(col->GetCount(&count))) {
                for (UINT i = 0; i < count; ++i) {
                    IMMDevice *dev = nullptr;
                    if (SUCCEEDED(col->Item(i, &dev)) && dev) {
                        RenderDeviceEntry entry;
                        entry.id = getDeviceIdUtf8(dev);
                        entry.name = getDeviceFriendlyNameUtf8(dev);
                        dev->Release();
                        if (!entry.id.empty() && !entry.name.empty()) {
                            out.push_back(std::move(entry));
                        }
                    }
                }
            }
            col->Release();
        }
        en->Release();
    }

    if (comInited) {
        CoUninitialize();
    }
    return out;
}

// Resolve a Music Player output device friendly name ("" = default, "__mute__" = none) to an
// actual Windows IMMDevice endpoint ID so we can compare reliably against the captured device.
std::string resolveMusicOutputEndpointId(IMMDeviceEnumerator *en)
{
    std::string musicName;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        musicName = g_musicOutputDeviceName;
    }

    if (musicName == kMusicMuteSentinel) {
        return {}; // Music Player local output is Off -> never collides with any device
    }

    if (musicName.empty()) {
        IMMDevice *defDev = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &defDev)) && defDev) {
            std::string id = getDeviceIdUtf8(defDev);
            defDev->Release();
            return id;
        }
        return {};
    }

    IMMDeviceCollection *col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0;
        if (SUCCEEDED(col->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) {
                IMMDevice *dev = nullptr;
                if (SUCCEEDED(col->Item(i, &dev)) && dev) {
                    const std::string name = getDeviceFriendlyNameUtf8(dev);
                    if (name == musicName) {
                        std::string id = getDeviceIdUtf8(dev);
                        dev->Release();
                        col->Release();
                        return id;
                    }
                    dev->Release();
                }
            }
        }
        col->Release();
    }
    return {};
}

IMMDevice *resolveTargetDevice(IMMDeviceEnumerator *en, const std::string &deviceId)
{
    IMMDevice *dev = nullptr;
    if (deviceId == kDeviceDefault || deviceId.empty()) {
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) {
            return dev;
        }
        return nullptr;
    }
    const std::wstring wid = utf8ToWide(deviceId);
    if (!wid.empty() && SUCCEEDED(en->GetDevice(wid.c_str(), &dev))) {
        return dev;
    }
    return nullptr;
}

enum speaker_layout channelsToSpeakerLayout(uint16_t channels)
{
    switch (channels) {
    case 1:
        return SPEAKERS_MONO;
    case 2:
        return SPEAKERS_STEREO;
    case 3:
        return SPEAKERS_2POINT1;
    case 4:
        return SPEAKERS_4POINT0;
    case 5:
        return SPEAKERS_4POINT1;
    case 6:
        return SPEAKERS_5POINT1;
    case 8:
        return SPEAKERS_7POINT1;
    default:
        return SPEAKERS_STEREO;
    }
}

class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler,
                                public IAgileObject {
public:
    explicit ActivationHandler(HANDLE doneEvent) : doneEvent_(doneEvent) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = --refCount_;
        if (n == 0) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv)
            return E_POINTER;
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler *>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE
    ActivateCompleted(IActivateAudioInterfaceAsyncOperation *op) override
    {
        if (op) {
            HRESULT hrAct = E_FAIL;
            IUnknown *unk = nullptr;
            HRESULT hr = op->GetActivateResult(&hrAct, &unk);
            if (SUCCEEDED(hr) && SUCCEEDED(hrAct) && unk) {
                hrResult_ = unk->QueryInterface(__uuidof(IAudioClient),
                                                reinterpret_cast<void **>(&audioClient_));
                unk->Release();
            } else {
                hrResult_ = FAILED(hr) ? hr : hrAct;
            }
        }
        if (doneEvent_) {
            SetEvent(doneEvent_);
        }
        return S_OK;
    }

    HRESULT resultHr() const { return hrResult_; }
    IAudioClient *takeClient()
    {
        IAudioClient *c = audioClient_;
        audioClient_ = nullptr;
        return c;
    }

private:
    ~ActivationHandler()
    {
        if (audioClient_) {
            audioClient_->Release();
            audioClient_ = nullptr;
        }
    }

    std::atomic<ULONG> refCount_{1};
    HANDLE doneEvent_ = nullptr;
    HRESULT hrResult_ = E_FAIL;
    IAudioClient *audioClient_ = nullptr;
};

struct ProcessLoopbackClient {
    IAudioClient *client = nullptr;
    IAudioCaptureClient *capture = nullptr;
    std::deque<float> fifo;

    ~ProcessLoopbackClient()
    {
        if (client) {
            client->Stop();
        }
        if (capture) {
            capture->Release();
            capture = nullptr;
        }
        if (client) {
            client->Release();
            client = nullptr;
        }
    }
};

std::unique_ptr<ProcessLoopbackClient>
openProcessLoopback(DWORD pid, PROCESS_LOOPBACK_MODE mode, HANDLE stopEvent, HANDLE packetEvent)
{
    HANDLE activateEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!activateEvent)
        return nullptr;

    AUDIOCLIENT_ACTIVATION_PARAMS actParams = {};
    actParams.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    actParams.ProcessLoopbackParams.TargetProcessId = pid;
    actParams.ProcessLoopbackParams.ProcessLoopbackMode = mode;

    PROPVARIANT prop = {};
    prop.vt = VT_BLOB;
    prop.blob.cbSize = sizeof(actParams);
    prop.blob.pBlobData = reinterpret_cast<BYTE *>(&actParams);

    auto *handler = new ActivationHandler(activateEvent);
    IActivateAudioInterfaceAsyncOperation *asyncOp = nullptr;

    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                             __uuidof(IAudioClient), &prop, handler, &asyncOp);

    IAudioClient *audioClient = nullptr;
    if (SUCCEEDED(hr)) {
        HANDLE waitHandles[2] = {stopEvent, activateEvent};
        const DWORD waited = WaitForMultipleObjects(2, waitHandles, FALSE, 3000);
        if (waited == WAIT_OBJECT_0 + 1 && SUCCEEDED(handler->resultHr())) {
            audioClient = handler->takeClient();
        }
    }

    if (asyncOp) {
        asyncOp->Release();
    }
    handler->Release();
    CloseHandle(activateEvent);

    if (!audioClient)
        return nullptr;

    WAVEFORMATEX wfx = {};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = kMixChannels;
    wfx.nSamplesPerSec = kMixSampleRate;
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = (wfx.nChannels * wfx.wBitsPerSample) / 8;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;

    DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK;
    if (packetEvent) {
        flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    }

    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &wfx, nullptr);
    if (SUCCEEDED(hr) && packetEvent) {
        hr = audioClient->SetEventHandle(packetEvent);
    }

    IAudioCaptureClient *cap = nullptr;
    if (SUCCEEDED(hr)) {
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient),
                                     reinterpret_cast<void **>(&cap));
    }
    if (SUCCEEDED(hr)) {
        hr = audioClient->Start();
    }

    if (FAILED(hr) || !cap) {
        if (cap)
            cap->Release();
        audioClient->Release();
        return nullptr;
    }

    auto out = std::make_unique<ProcessLoopbackClient>();
    out->client = audioClient;
    out->capture = cap;
    return out;
}

std::set<DWORD> listActiveNonObsPidsOnDevice(IAudioSessionManager2 *mgr, DWORD selfPid)
{
    std::set<DWORD> pids;
    if (!mgr)
        return pids;

    IAudioSessionEnumerator *se = nullptr;
    if (FAILED(mgr->GetSessionEnumerator(&se)) || !se)
        return pids;

    int count = 0;
    if (SUCCEEDED(se->GetCount(&count))) {
        for (int i = 0; i < count; ++i) {
            IAudioSessionControl *ctrl = nullptr;
            if (FAILED(se->GetSession(i, &ctrl)) || !ctrl)
                continue;

            IAudioSessionControl2 *ctrl2 = nullptr;
            if (SUCCEEDED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2),
                                               reinterpret_cast<void **>(&ctrl2))) &&
                ctrl2) {
                AudioSessionState st = AudioSessionStateInactive;
                DWORD pid = 0;
                const bool isSystem = (ctrl2->IsSystemSoundsSession() == S_OK);
                if (!isSystem && SUCCEEDED(ctrl2->GetState(&st)) &&
                    st == AudioSessionStateActive && SUCCEEDED(ctrl2->GetProcessId(&pid)) &&
                    pid != 0 && pid != selfPid) {
                    pids.insert(pid);
                }
                ctrl2->Release();
            }
            ctrl->Release();
        }
    }

    se->Release();
    return pids;
}

struct DesktopExcludeContext {
    obs_source_t *source = nullptr;
    HANDLE stopEvent = nullptr;
    HANDLE wakeEvent = nullptr;
    std::atomic<bool> running{false};
    std::mutex configMutex;
    std::string deviceId = kDeviceDefault;
    std::atomic<uint64_t> configRev{1};
    std::thread worker;
};

void pushStereoFloatToObs(obs_source_t *source, const float *samples, uint32_t frames,
                          uint32_t sampleRate, uint16_t channels)
{
    if (!source || !samples || frames == 0 || sampleRate == 0)
        return;

    const uint64_t frameDurNs = (static_cast<uint64_t>(frames) * 1000000000ULL) / sampleRate;
    const uint64_t nowNs = os_gettime_ns();
    const uint64_t tsNs = (nowNs > frameDurNs) ? (nowNs - frameDurNs) : nowNs;

    struct obs_source_audio audio = {};
    audio.data[0] = reinterpret_cast<const uint8_t *>(samples);
    audio.frames = frames;
    audio.speakers = channelsToSpeakerLayout(channels);
    audio.format = AUDIO_FORMAT_FLOAT;
    audio.samples_per_sec = sampleRate;
    audio.timestamp = tsNs;

    obs_source_output_audio(source, &audio);
}

// Mode 1: All Devices (Exclude Music) — single-stream Windows Process Loopback Exclude
void runExcludeAllMode(DesktopExcludeContext *ctx, uint64_t cfgRev)
{
    HANDLE packetEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto stream = openProcessLoopback(GetCurrentProcessId(),
                                      PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE,
                                      ctx->stopEvent, packetEvent);
    if (!stream) {
        blog(LOG_WARNING,
             "[obs_music_player] Process loopback exclude activation failed. Requires Windows 10 2004+ or Windows 11.");
        if (packetEvent)
            CloseHandle(packetEvent);
        HANDLE waitH[2] = {ctx->stopEvent, ctx->wakeEvent};
        WaitForMultipleObjects(2, waitH, FALSE, 1500);
        return;
    }

    blog(LOG_INFO,
         "[obs_music_player] Audio Output Capture (No Music): All Devices (Exclude Music, PID %lu).",
         static_cast<unsigned long>(GetCurrentProcessId()));

    std::vector<float> silenceBuf;
    HANDLE handles[3] = {ctx->stopEvent, ctx->wakeEvent, packetEvent};

    while (ctx->running.load() && ctx->configRev.load() == cfgRev) {
        const DWORD res = WaitForMultipleObjects(3, handles, FALSE, 25);
        if (res == WAIT_OBJECT_0 || res == WAIT_OBJECT_0 + 1)
            break;

        UINT32 packetFrames = 0;
        while (ctx->running.load() &&
               SUCCEEDED(stream->capture->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE *data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            UINT64 devPos = 0;
            UINT64 qpcPos = 0;
            if (FAILED(stream->capture->GetBuffer(&data, &numFrames, &flags, &devPos, &qpcPos)))
                break;

            if (numFrames > 0) {
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                    const size_t needed = static_cast<size_t>(numFrames) * kMixChannels;
                    if (silenceBuf.size() < needed)
                        silenceBuf.assign(needed, 0.0f);
                    pushStereoFloatToObs(ctx->source, silenceBuf.data(), numFrames, kMixSampleRate,
                                         kMixChannels);
                } else {
                    pushStereoFloatToObs(ctx->source, reinterpret_cast<const float *>(data),
                                         numFrames, kMixSampleRate, kMixChannels);
                }
            }
            stream->capture->ReleaseBuffer(numFrames);
        }
    }

    if (packetEvent)
        CloseHandle(packetEvent);
}

// Mode 2A: Specific device (DIFFERENT from Music Player's output) — pure direct WASAPI Device Loopback
void runDirectDeviceLoopbackMode(DesktopExcludeContext *ctx, IMMDevice *dev,
                                 const std::string &devName, uint64_t cfgRev, uint64_t musicRev)
{
    IAudioClient *audioClient = nullptr;
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void **>(&audioClient));
    if (FAILED(hr) || !audioClient) {
        blog(LOG_WARNING, "[obs_music_player] Direct loopback activate failed on '%s': 0x%08lX",
             devName.c_str(), static_cast<unsigned long>(hr));
        HANDLE waitH[2] = {ctx->stopEvent, ctx->wakeEvent};
        WaitForMultipleObjects(2, waitH, FALSE, 1000);
        return;
    }

    WAVEFORMATEX *mixFmt = nullptr;
    hr = audioClient->GetMixFormat(&mixFmt);
    if (FAILED(hr) || !mixFmt) {
        audioClient->Release();
        return;
    }

    const uint32_t sampleRate = mixFmt->nSamplesPerSec;
    const uint16_t channels = mixFmt->nChannels;
    const bool isFloat =
        (mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
        (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         reinterpret_cast<WAVEFORMATEXTENSIBLE *>(mixFmt)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    const bool isPcm16 =
        (mixFmt->wFormatTag == WAVE_FORMAT_PCM && mixFmt->wBitsPerSample == 16) ||
        (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mixFmt->wBitsPerSample == 16 &&
         reinterpret_cast<WAVEFORMATEXTENSIBLE *>(mixFmt)->SubFormat == KSDATAFORMAT_SUBTYPE_PCM);

    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0,
                                 mixFmt, nullptr);
    CoTaskMemFree(mixFmt);

    IAudioCaptureClient *captureClient = nullptr;
    if (SUCCEEDED(hr)) {
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient),
                                     reinterpret_cast<void **>(&captureClient));
    }
    if (SUCCEEDED(hr)) {
        hr = audioClient->Start();
    }

    if (FAILED(hr) || !captureClient) {
        blog(LOG_WARNING, "[obs_music_player] Direct loopback init/start failed on '%s': 0x%08lX",
             devName.c_str(), static_cast<unsigned long>(hr));
        if (captureClient)
            captureClient->Release();
        audioClient->Release();
        HANDLE waitH[2] = {ctx->stopEvent, ctx->wakeEvent};
        WaitForMultipleObjects(2, waitH, FALSE, 1000);
        return;
    }

    blog(LOG_INFO,
         "[obs_music_player] Audio Output Capture (No Music): Direct device '%s' (%u Hz, %u ch).",
         devName.c_str(), sampleRate, channels);

    std::vector<float> convBuf;
    HANDLE handles[2] = {ctx->stopEvent, ctx->wakeEvent};

    while (ctx->running.load() && ctx->configRev.load() == cfgRev &&
           g_musicOutputRev.load() == musicRev) {
        const DWORD res = WaitForMultipleObjects(2, handles, FALSE, 10);
        if (res == WAIT_OBJECT_0 || res == WAIT_OBJECT_0 + 1)
            break;

        UINT32 packetFrames = 0;
        while (ctx->running.load() &&
               SUCCEEDED(captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
            BYTE *data = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            UINT64 devPos = 0;
            UINT64 qpcPos = 0;
            const HRESULT bhr =
                captureClient->GetBuffer(&data, &numFrames, &flags, &devPos, &qpcPos);
            if (bhr == AUDCLNT_E_DEVICE_INVALIDATED) {
                goto done_direct;
            }
            if (FAILED(bhr))
                break;

            if (numFrames > 0) {
                const size_t totalSamples = static_cast<size_t>(numFrames) * channels;
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                    if (convBuf.size() < totalSamples)
                        convBuf.assign(totalSamples, 0.0f);
                    pushStereoFloatToObs(ctx->source, convBuf.data(), numFrames, sampleRate,
                                         channels);
                } else if (isFloat) {
                    pushStereoFloatToObs(ctx->source, reinterpret_cast<const float *>(data),
                                         numFrames, sampleRate, channels);
                } else if (isPcm16) {
                    convBuf.resize(totalSamples);
                    const auto *src16 = reinterpret_cast<const int16_t *>(data);
                    for (size_t i = 0; i < totalSamples; ++i) {
                        convBuf[i] = static_cast<float>(src16[i]) / 32768.0f;
                    }
                    pushStereoFloatToObs(ctx->source, convBuf.data(), numFrames, sampleRate,
                                         channels);
                }
            }
            captureClient->ReleaseBuffer(numFrames);
        }
    }

done_direct:
    audioClient->Stop();
    captureClient->Release();
    audioClient->Release();
}

// Mode 2B: Specific device (SAME device as Music Player's output) — Per-Device Session Loopback!
// Captures ONLY active non-OBS processes playing on this exact IMMDevice and mixes them cleanly.
void runPerDeviceSessionExcludeMode(DesktopExcludeContext *ctx, IMMDevice *dev,
                                    const std::string &devName, uint64_t cfgRev, uint64_t musicRev)
{
    IAudioSessionManager2 *sessionMgr = nullptr;
    HRESULT hr = dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void **>(&sessionMgr));
    if (FAILED(hr) || !sessionMgr) {
        blog(LOG_WARNING,
             "[obs_music_player] Session manager failed on '%s' (0x%08lX); falling back to Exclude All.",
             devName.c_str(), static_cast<unsigned long>(hr));
        runExcludeAllMode(ctx, cfgRev);
        return;
    }

    const DWORD selfPid = GetCurrentProcessId();
    blog(LOG_INFO,
         "[obs_music_player] Audio Output Capture (No Music): Per-device session isolation on '%s' (excluding Music Player PID %lu).",
         devName.c_str(), static_cast<unsigned long>(selfPid));

    std::map<DWORD, std::unique_ptr<ProcessLoopbackClient>> pidStreams;
    std::vector<float> mixBuf(kMixChunkFrames * kMixChannels, 0.0f);
    auto lastScan = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto nextTick = std::chrono::steady_clock::now();

    while (ctx->running.load() && ctx->configRev.load() == cfgRev &&
           g_musicOutputRev.load() == musicRev) {
        const auto now = std::chrono::steady_clock::now();

        // Rescan active audio sessions on THIS specific device every 150 ms
        if (now - lastScan >= std::chrono::milliseconds(150)) {
            lastScan = now;
            const std::set<DWORD> activePids = listActiveNonObsPidsOnDevice(sessionMgr, selfPid);

            // Remove streams for processes no longer active on this device
            for (auto it = pidStreams.begin(); it != pidStreams.end();) {
                if (activePids.find(it->first) == activePids.end()) {
                    it = pidStreams.erase(it);
                } else {
                    ++it;
                }
            }

            // Open include-loopback for newly active non-OBS processes on this device
            for (DWORD pid : activePids) {
                if (pidStreams.find(pid) == pidStreams.end()) {
                    if (auto client = openProcessLoopback(
                            pid, PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE, ctx->stopEvent,
                            nullptr)) {
                        pidStreams.emplace(pid, std::move(client));
                    }
                }
            }
        }

        // Drain available packets from every active per-PID loopback stream into its FIFO
        for (auto it = pidStreams.begin(); it != pidStreams.end();) {
            auto &st = it->second;
            bool failed = false;
            UINT32 packetFrames = 0;
            while (SUCCEEDED(st->capture->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
                BYTE *data = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;
                UINT64 devPos = 0;
                UINT64 qpcPos = 0;
                if (FAILED(st->capture->GetBuffer(&data, &numFrames, &flags, &devPos, &qpcPos))) {
                    failed = true;
                    break;
                }
                if (numFrames > 0) {
                    const size_t nSamp = static_cast<size_t>(numFrames) * kMixChannels;
                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                        st->fifo.insert(st->fifo.end(), nSamp, 0.0f);
                    } else {
                        const auto *f = reinterpret_cast<const float *>(data);
                        st->fifo.insert(st->fifo.end(), f, f + nSamp);
                    }
                    if (st->fifo.size() > kMaxPidBufferSamples) {
                        const size_t drop = st->fifo.size() - kMaxPidBufferSamples;
                        st->fifo.erase(st->fifo.begin(), st->fifo.begin() + static_cast<ptrdiff_t>(drop));
                    }
                }
                st->capture->ReleaseBuffer(numFrames);
            }
            if (failed) {
                it = pidStreams.erase(it);
            } else {
                ++it;
            }
        }

        // Mix one 10 ms (480-frame) stereo block across all active non-OBS apps on this device
        const size_t chunkSamples = static_cast<size_t>(kMixChunkFrames) * kMixChannels;
        std::fill(mixBuf.begin(), mixBuf.end(), 0.0f);
        bool anyAudio = false;

        for (auto &kv : pidStreams) {
            auto &fifo = kv.second->fifo;
            const size_t take = std::min(chunkSamples, fifo.size());
            if (take > 0) {
                anyAudio = true;
                for (size_t i = 0; i < take; ++i) {
                    mixBuf[i] += fifo[i];
                }
                fifo.erase(fifo.begin(), fifo.begin() + static_cast<ptrdiff_t>(take));
            }
        }

        if (anyAudio) {
            for (float &s : mixBuf) {
                s = std::clamp(s, -1.0f, 1.0f);
            }
        }
        pushStereoFloatToObs(ctx->source, mixBuf.data(), kMixChunkFrames, kMixSampleRate,
                             kMixChannels);

        // Steady 10 ms pacing
        nextTick += std::chrono::milliseconds(10);
        const auto after = std::chrono::steady_clock::now();
        DWORD sleepMs = 1;
        if (nextTick > after) {
            const auto diff =
                std::chrono::duration_cast<std::chrono::milliseconds>(nextTick - after).count();
            sleepMs = static_cast<DWORD>(std::clamp<long long>(diff, 1, 20));
        } else {
            nextTick = after;
        }

        HANDLE handles[2] = {ctx->stopEvent, ctx->wakeEvent};
        const DWORD w = WaitForMultipleObjects(2, handles, FALSE, sleepMs);
        if (w == WAIT_OBJECT_0 || w == WAIT_OBJECT_0 + 1)
            break;
    }

    pidStreams.clear();
    sessionMgr->Release();
}

void captureThreadProc(DesktopExcludeContext *ctx)
{
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInited = SUCCEEDED(hrCom);

    IMMDeviceEnumerator *en = nullptr;
    (void)CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                           __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&en));

    while (ctx->running.load()) {
        ResetEvent(ctx->wakeEvent);

        std::string targetId;
        {
            std::lock_guard<std::mutex> lock(ctx->configMutex);
            targetId = ctx->deviceId;
        }
        const uint64_t cfgRev = ctx->configRev.load();
        const uint64_t musicRev = g_musicOutputRev.load();

        if (targetId == kDeviceAll || !en) {
            runExcludeAllMode(ctx, cfgRev);
            continue;
        }

        IMMDevice *targetDev = resolveTargetDevice(en, targetId);
        if (!targetDev) {
            blog(LOG_WARNING,
                 "[obs_music_player] Selected output device not found; retrying in 1s...");
            HANDLE waitH[2] = {ctx->stopEvent, ctx->wakeEvent};
            WaitForMultipleObjects(2, waitH, FALSE, 1000);
            continue;
        }

        const std::string resolvedTargetId = getDeviceIdUtf8(targetDev);
        const std::string resolvedTargetName = getDeviceFriendlyNameUtf8(targetDev);
        const std::string musicEndpointId = resolveMusicOutputEndpointId(en);

        const bool sameAsMusicOutput =
            !musicEndpointId.empty() && !resolvedTargetId.empty() &&
            musicEndpointId == resolvedTargetId;

        if (sameAsMusicOutput) {
            runPerDeviceSessionExcludeMode(ctx, targetDev, resolvedTargetName, cfgRev, musicRev);
        } else {
            runDirectDeviceLoopbackMode(ctx, targetDev, resolvedTargetName, cfgRev, musicRev);
        }

        targetDev->Release();
    }

    if (en) {
        en->Release();
    }
    if (comInited) {
        CoUninitialize();
    }
}

const char *sourceGetName(void *)
{
    return kDesktopExcludeName;
}

void sourceGetDefaults(obs_data_t *settings)
{
    obs_data_set_default_string(settings, kPropDeviceId, kDeviceDefault);
}

obs_properties_t *sourceGetProperties(void *)
{
    obs_properties_t *props = obs_properties_create();
    obs_property_t *list = obs_properties_add_list(props, kPropDeviceId, "Device",
                                                   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

    obs_property_list_add_string(list, "Default", kDeviceDefault);
    obs_property_list_add_string(list, "All Devices (No Music)", kDeviceAll);

    const auto devices = enumerateActiveRenderDevices();
    for (const auto &dev : devices) {
        obs_property_list_add_string(list, dev.name.c_str(), dev.id.c_str());
    }

    return props;
}

void sourceUpdate(void *data, obs_data_t *settings)
{
    auto *ctx = static_cast<DesktopExcludeContext *>(data);
    if (!ctx || !settings)
        return;

    const char *devStr = obs_data_get_string(settings, kPropDeviceId);
    const std::string nextId =
        (devStr && *devStr) ? std::string(devStr) : std::string(kDeviceDefault);

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(ctx->configMutex);
        if (ctx->deviceId != nextId) {
            ctx->deviceId = nextId;
            changed = true;
        }
    }
    if (changed) {
        ctx->configRev.fetch_add(1, std::memory_order_seq_cst);
        if (ctx->wakeEvent) {
            SetEvent(ctx->wakeEvent);
        }
    }
}

void *sourceCreate(obs_data_t *settings, obs_source_t *source)
{
    auto *ctx = new DesktopExcludeContext();
    ctx->source = source;
    ctx->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ctx->wakeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    if (settings) {
        const char *devStr = obs_data_get_string(settings, kPropDeviceId);
        if (devStr && *devStr) {
            ctx->deviceId = devStr;
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_activeInstances.push_back(ctx);
    }

    ctx->running.store(true);
    ctx->worker = std::thread(captureThreadProc, ctx);
    return ctx;
}

void sourceDestroy(void *data)
{
    auto *ctx = static_cast<DesktopExcludeContext *>(data);
    if (!ctx)
        return;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_activeInstances.erase(
            std::remove(g_activeInstances.begin(), g_activeInstances.end(), ctx),
            g_activeInstances.end());
    }

    ctx->running.store(false);
    if (ctx->stopEvent) {
        SetEvent(ctx->stopEvent);
    }
    if (ctx->wakeEvent) {
        SetEvent(ctx->wakeEvent);
    }
    if (ctx->worker.joinable()) {
        ctx->worker.join();
    }
    if (ctx->wakeEvent) {
        CloseHandle(ctx->wakeEvent);
    }
    if (ctx->stopEvent) {
        CloseHandle(ctx->stopEvent);
    }
    delete ctx;
}

} // namespace

void notifyMusicOutputDevice(const char *deviceName)
{
    const std::string next = deviceName ? std::string(deviceName) : std::string();
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_musicOutputDeviceName == next) {
        return;
    }
    g_musicOutputDeviceName = next;
    g_musicOutputRev.fetch_add(1, std::memory_order_seq_cst);
    for (DesktopExcludeContext *ctx : g_activeInstances) {
        if (ctx && ctx->wakeEvent) {
            SetEvent(ctx->wakeEvent);
        }
    }
}

void registerDesktopExcludeSource()
{
    struct obs_source_info info = {};
    info.id = kDesktopExcludeSourceId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_AUDIO;
    info.icon_type = OBS_ICON_TYPE_AUDIO_OUTPUT;
    info.get_name = sourceGetName;
    info.get_defaults = sourceGetDefaults;
    info.get_properties = sourceGetProperties;
    info.update = sourceUpdate;
    info.create = sourceCreate;
    info.destroy = sourceDestroy;

    obs_register_source(&info);
}

} // namespace obsmp
