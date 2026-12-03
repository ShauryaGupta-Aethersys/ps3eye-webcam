// Media Foundation camera source for the PS3 Eye, registered with MFCreateVirtualCamera.
//
// Windows' Frame Server service loads this DLL and asks for IMFActivate -> IMFMediaSourceEx. The
// source exposes one NV12 video stream; it opens the camera over WinUSB when an app starts
// streaming and closes it when the app stops. Apps see an ordinary camera named "PS3 Eye Camera"
// (Media Foundation, WinRT and DirectShow alike).
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <wrl/client.h>

#include <atomic>
#include <deque>
#include <mutex>
#include <new>

#include "config.h"
#include "convert.h"
#include "log.h"
#include "ps3eye_device.h"

#pragma comment(lib, "mfplat.lib")

using ps3eye::Log;
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

namespace {

HMODULE g_module = nullptr;
std::atomic<long> g_objects{0};
std::atomic<long> g_locks{0};

struct VideoMode { uint32_t width, height, fps; };
// First entry is the default.
const VideoMode kModes[] = {
    {640, 480, 30}, {640, 480, 60}, {640, 480, 15}, {320, 240, 30}, {320, 240, 60}, {320, 240, 100},
};

HRESULT CreateMediaType(const VideoMode& m, IMFMediaType** out) {
    ComPtr<IMFMediaType> mt;
    HRESULT hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;
    const UINT32 size = m.width * m.height * 3 / 2;
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, m.width, m.height);
    MFSetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, m.fps, 1);
    MFSetAttributeRatio(mt.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    mt->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    mt->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    mt->SetUINT32(MF_MT_SAMPLE_SIZE, size);
    mt->SetUINT32(MF_MT_DEFAULT_STRIDE, m.width);
    mt->SetUINT32(MF_MT_AVG_BITRATE, size * 8 * m.fps);
    mt->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    mt->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    *out = mt.Detach();
    return S_OK;
}

HRESULT ModeFromType(IMFMediaType* mt, VideoMode* m) {
    UINT32 w = 0, h = 0, num = 0, den = 0;
    HRESULT hr = MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
    if (SUCCEEDED(hr)) hr = MFGetAttributeRatio(mt, MF_MT_FRAME_RATE, &num, &den);
    if (FAILED(hr)) return hr;
    if (!den) return MF_E_INVALIDMEDIATYPE;
    *m = {w, h, num / den};
    for (const auto& k : kModes)
        if (k.width == m->width && k.height == m->height && k.fps == m->fps) return S_OK;
    return MF_E_INVALIDMEDIATYPE;
}

// ---- stream ----------------------------------------------------------------------------------

class MediaStream final : public IMFMediaStream2 {
public:
    MediaStream() { g_objects++; }

    HRESULT Initialize(IMFMediaSource* parent) {
        parent_ = parent;
        HRESULT hr = MFCreateEventQueue(&queue_);
        if (FAILED(hr)) return hr;

        hr = MFCreateAttributes(&attrs_, 8);
        if (FAILED(hr)) return hr;
        attrs_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
        attrs_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        attrs_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        attrs_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);

        IMFMediaType* types[std::size(kModes)] = {};
        for (size_t i = 0; i < std::size(kModes) && SUCCEEDED(hr); i++) hr = CreateMediaType(kModes[i], &types[i]);
        if (SUCCEEDED(hr)) hr = MFCreateStreamDescriptor(0, static_cast<DWORD>(std::size(kModes)), types, &sd_);
        ComPtr<IMFMediaTypeHandler> handler;
        if (SUCCEEDED(hr)) hr = sd_->GetMediaTypeHandler(&handler);
        if (SUCCEEDED(hr)) hr = handler->SetCurrentMediaType(types[0]);
        if (SUCCEEDED(hr)) hr = attrs_->CopyAllItems(sd_.Get());
        for (auto* t : types)
            if (t) t->Release();
        return hr;
    }

    IMFStreamDescriptor* Descriptor() { return sd_.Get(); }
    IMFAttributes* Attributes() { return attrs_.Get(); }
    bool IsActive() {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        return state_ != MF_STREAM_STATE_STOPPED;
    }

    void SetAllocator(IUnknown* unk) {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        allocator_.Reset();
        if (unk) unk->QueryInterface(IID_PPV_ARGS(&allocator_));
    }

    // Starts (or re-starts in a new format) the camera. queueEvent=false for IMFMediaStream2 state changes.
    HRESULT Start(IMFMediaType* type, bool queueEvent) {
        if (!type) return E_INVALIDARG;
        VideoMode m;
        HRESULT hr = ModeFromType(type, &m);
        if (FAILED(hr)) return hr;

        std::lock_guard<std::mutex> dl(devMtx_);
        ComPtr<IMFVideoSampleAllocatorEx> allocator;
        {
            std::lock_guard<std::recursive_mutex> l(mtx_);
            if (shutdown_) return MF_E_SHUTDOWN;
            allocator = allocator_;
        }

        const bool sameMode = device_.IsStreaming() && !device_.HasFailed() && m.width == mode_.width &&
                              m.height == mode_.height && m.fps == mode_.fps;
        if (!sameMode) {
            {
                std::lock_guard<std::recursive_mutex> l(mtx_);
                state_ = MF_STREAM_STATE_STOPPED;  // keep OnFrame out while the device restarts
            }
            device_.Stop();
            if (!device_.IsOpen() || device_.HasFailed()) {
                device_.Close();
                hr = device_.OpenFirst();
                if (FAILED(hr)) {
                    Log("stream: opening the PS3 Eye failed hr=0x%08X", hr);
                    return hr;
                }
            }
            bool useAllocator = false;
            if (allocator) {
                allocator->UninitializeSampleAllocator();
                useAllocator = SUCCEEDED(allocator->InitializeSampleAllocator(10, type));
            }
            WatchSettings();
            controls_ = ps3eye::LoadControls();
            {
                std::lock_guard<std::recursive_mutex> l(mtx_);
                mode_ = m;
                useAllocator_ = useAllocator;
                duration_ = 10000000LL / m.fps;
            }
            hr = device_.Start(m.width, m.height, m.fps, controls_,
                               [this](const uint8_t* bayer, uint32_t w, uint32_t h) { OnFrame(bayer, w, h); });
            Log("stream: start %ux%u@%u allocator=%d sensor=0x%04X hr=0x%08X", m.width, m.height, m.fps,
                useAllocator ? 1 : 0, device_.SensorId(), hr);
            if (FAILED(hr)) {
                device_.Close();
                return hr;
            }
        }
        {
            std::lock_guard<std::recursive_mutex> l(mtx_);
            state_ = MF_STREAM_STATE_RUNNING;
            discontinuity_ = true;
        }
        if (queueEvent) queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
        return S_OK;
    }

    HRESULT Stop(bool queueEvent) {
        std::lock_guard<std::mutex> dl(devMtx_);
        {
            std::lock_guard<std::recursive_mutex> l(mtx_);
            if (shutdown_) return MF_E_SHUTDOWN;
            state_ = MF_STREAM_STATE_STOPPED;
            tokens_.clear();
        }
        Log("stream: stop (%llu frames, %llu discarded)", device_.FramesCompleted(), device_.FramesDiscarded());
        device_.Close();  // stops the stream, turns the LED off and frees the camera for other apps
        if (queueEvent) queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
        return S_OK;
    }

    void Shutdown() {
        {
            std::lock_guard<std::mutex> dl(devMtx_);
            {
                std::lock_guard<std::recursive_mutex> l(mtx_);
                if (shutdown_) return;
                shutdown_ = true;
                state_ = MF_STREAM_STATE_STOPPED;
                tokens_.clear();
            }
            device_.Close();
        }
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (queue_) queue_->Shutdown();
        if (allocator_) allocator_->UninitializeSampleAllocator();
        allocator_.Reset();
        parent_.Reset();
        if (settingsKey_) RegCloseKey(settingsKey_);
        settingsKey_ = nullptr;
        if (settingsEvent_) CloseHandle(settingsEvent_);
        settingsEvent_ = nullptr;
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFMediaEventGenerator) || riid == __uuidof(IMFMediaStream) ||
            riid == __uuidof(IMFMediaStream2)) {
            *ppv = static_cast<IMFMediaStream2*>(this);
            AddRef();
            return S_OK;
        }
        char b[40];
        Log("stream: QI miss %s", ps3eye::IidText(riid, b));
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->GetEvent(flags, e);
    }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->BeginGetEvent(cb, state);
    }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->EndGetEvent(r, e);
    }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID ext, HRESULT status, const PROPVARIANT* v) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->QueueEventParamVar(t, ext, status, v);
    }

    // IMFMediaStream
    STDMETHODIMP GetMediaSource(IMFMediaSource** out) override {
        Log("stream: GetMediaSource");
        if (!out) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        return parent_.CopyTo(out);
    }
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** out) override {
        Log("stream: GetStreamDescriptor");
        if (!out) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        return sd_.CopyTo(out);
    }
    STDMETHODIMP RequestSample(IUnknown* token) override {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (state_ != MF_STREAM_STATE_RUNNING) return MF_E_MEDIA_SOURCE_WRONGSTATE;
        if (tokens_.size() >= 64) return MF_E_SAMPLEALLOCATOR_EMPTY;  // runaway requester
        tokens_.emplace_back(token);
        return S_OK;
    }

    // IMFMediaStream2
    STDMETHODIMP SetStreamState(MF_STREAM_STATE value) override {
        Log("stream: SetStreamState(%d)", static_cast<int>(value));
        {
            std::lock_guard<std::recursive_mutex> l(mtx_);
            if (shutdown_) return MF_E_SHUTDOWN;
            if (value == state_) return S_OK;
            if (value == MF_STREAM_STATE_PAUSED) {
                if (state_ != MF_STREAM_STATE_RUNNING) return MF_E_INVALID_STATE_TRANSITION;
                state_ = MF_STREAM_STATE_PAUSED;
                return S_OK;
            }
        }
        if (value == MF_STREAM_STATE_STOPPED) return Stop(false);
        if (value == MF_STREAM_STATE_RUNNING) {
            ComPtr<IMFMediaTypeHandler> handler;
            ComPtr<IMFMediaType> type;
            HRESULT hr = sd_->GetMediaTypeHandler(&handler);
            if (SUCCEEDED(hr)) hr = handler->GetCurrentMediaType(&type);
            return FAILED(hr) ? hr : Start(type.Get(), false);
        }
        return E_INVALIDARG;
    }
    STDMETHODIMP GetStreamState(MF_STREAM_STATE* value) override {
        if (!value) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        *value = state_;
        return S_OK;
    }

private:
    ~MediaStream() {
        if (settingsKey_) RegCloseKey(settingsKey_);
        if (settingsEvent_) CloseHandle(settingsEvent_);
        g_objects--;
    }

    HRESULT Queue(ComPtr<IMFMediaEventQueue>* q) {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        *q = queue_;
        return S_OK;
    }

    // Arms a change notification on the settings key so `ps3eyecam set` applies while streaming.
    void WatchSettings() {
        if (!settingsEvent_) settingsEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!settingsKey_)
            RegOpenKeyExW(HKEY_LOCAL_MACHINE, ps3eye::kConfigKey, 0, KEY_NOTIFY | KEY_READ | KEY_WOW64_64KEY,
                          &settingsKey_);
        if (settingsKey_ && settingsEvent_)
            RegNotifyChangeKeyValue(settingsKey_, FALSE, REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_THREAD_AGNOSTIC,
                                    settingsEvent_, TRUE);
    }

    // USB thread
    void OnFrame(const uint8_t* bayer, uint32_t w, uint32_t h) {
        if (settingsEvent_ && WaitForSingleObject(settingsEvent_, 0) == WAIT_OBJECT_0) {
            WatchSettings();
            ps3eye::Controls c = ps3eye::LoadControls();
            if (c != controls_) {
                controls_ = c;
                device_.ApplyControls(c);
            }
        }

        ComPtr<IUnknown> token;
        ComPtr<IMFVideoSampleAllocatorEx> allocator;
        ComPtr<IMFMediaEventQueue> queue;
        bool discontinuity;
        LONGLONG duration;
        {
            std::lock_guard<std::recursive_mutex> l(mtx_);
            if (shutdown_ || state_ != MF_STREAM_STATE_RUNNING || tokens_.empty()) return;
            token = tokens_.front();
            tokens_.pop_front();
            if (useAllocator_) allocator = allocator_;
            queue = queue_;
            discontinuity = discontinuity_;
            discontinuity_ = false;
            duration = duration_;
        }
        const LONGLONG now = MFGetSystemTime();

        ComPtr<IMFSample> sample;
        HRESULT hr = allocator ? allocator->AllocateSample(&sample) : CreateSample(w, h, &sample);
        if (SUCCEEDED(hr)) hr = FillSample(sample.Get(), bayer, w, h);
        if (FAILED(hr)) {
            // Usually the downstream pool is full; skip this frame but keep the request for the next one.
            std::lock_guard<std::recursive_mutex> l(mtx_);
            if (!shutdown_) tokens_.push_front(token);
            return;
        }
        sample->SetSampleTime(now);
        sample->SetSampleDuration(duration);
        if (discontinuity) sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
        if (token) sample->SetUnknown(MFSampleExtension_Token, token.Get());
        queue->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
    }

    static HRESULT CreateSample(uint32_t w, uint32_t h, IMFSample** out) {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buf;
        HRESULT hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = MFCreate2DMediaBuffer(w, h, MFVideoFormat_NV12.Data1, FALSE, &buf);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf.Get());
        if (SUCCEEDED(hr)) *out = sample.Detach();
        return hr;
    }

    HRESULT FillSample(IMFSample* sample, const uint8_t* bayer, uint32_t w, uint32_t h) {
        ComPtr<IMFMediaBuffer> buf;
        HRESULT hr = sample->GetBufferByIndex(0, &buf);
        if (FAILED(hr)) return hr;
        const DWORD size = w * h * 3 / 2;

        ComPtr<IMF2DBuffer2> b2;
        ComPtr<IMF2DBuffer> b1;
        if (SUCCEEDED(buf.As(&b2))) {
            BYTE *scan0 = nullptr, *start = nullptr;
            LONG pitch = 0;
            DWORD len = 0;
            hr = b2->Lock2DSize(MF2DBuffer_LockFlags_Write, &scan0, &pitch, &start, &len);
            if (FAILED(hr)) return hr;
            if (pitch > 0 && static_cast<DWORD>(pitch) * h * 3 / 2 <= len + static_cast<DWORD>(scan0 - start))
                conv_.ToNV12(bayer, w, h, scan0, pitch, scan0 + static_cast<size_t>(pitch) * h, pitch);
            else
                hr = MF_E_BUFFERTOOSMALL;
            b2->Unlock2D();
        } else if (SUCCEEDED(buf.As(&b1))) {
            BYTE* scan0 = nullptr;
            LONG pitch = 0;
            hr = b1->Lock2D(&scan0, &pitch);
            if (FAILED(hr)) return hr;
            conv_.ToNV12(bayer, w, h, scan0, pitch, scan0 + static_cast<size_t>(pitch) * h, pitch);
            b1->Unlock2D();
        } else {
            BYTE* p = nullptr;
            DWORD max = 0;
            hr = buf->Lock(&p, &max, nullptr);
            if (FAILED(hr)) return hr;
            if (max >= size) conv_.ToNV12(bayer, w, h, p, w, p + static_cast<size_t>(w) * h, w);
            else hr = MF_E_BUFFERTOOSMALL;
            buf->Unlock();
        }
        if (SUCCEEDED(hr)) buf->SetCurrentLength(size);
        return hr;
    }

    LONG ref_ = 1;
    std::recursive_mutex mtx_;  // state, tokens, pointers
    std::mutex devMtx_;         // device start/stop; never taken on the USB thread

    ComPtr<IMFMediaSource> parent_;  // cycle broken in Shutdown()
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFStreamDescriptor> sd_;
    ComPtr<IMFAttributes> attrs_;
    ComPtr<IMFVideoSampleAllocatorEx> allocator_;
    bool useAllocator_ = false;

    MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
    bool shutdown_ = false;
    bool discontinuity_ = true;
    std::deque<ComPtr<IUnknown>> tokens_;
    VideoMode mode_{};
    LONGLONG duration_ = 333333;

    ps3eye::Device device_;
    ps3eye::BayerConverter conv_;  // USB thread only
    ps3eye::Controls controls_;    // USB thread while streaming
    HKEY settingsKey_ = nullptr;
    HANDLE settingsEvent_ = nullptr;
};

// ---- source ----------------------------------------------------------------------------------

class MediaSource final : public IMFMediaSourceEx,
                          public IMFGetService,
                          public IKsControl,
                          public IMFSampleAllocatorControl {
public:
    MediaSource() { g_objects++; }

    bool IsShutdown() {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        return shutdown_;
    }

    HRESULT Initialize(IMFAttributes* activateAttrs) {
        HRESULT hr = MFCreateAttributes(&attrs_, 4);
        if (SUCCEEDED(hr) && activateAttrs) hr = activateAttrs->CopyAllItems(attrs_.Get());
        if (SUCCEEDED(hr)) hr = MFCreateEventQueue(&queue_);
        if (FAILED(hr)) return hr;

        stream_.Attach(new (std::nothrow) MediaStream());
        if (!stream_) return E_OUTOFMEMORY;
        hr = stream_->Initialize(this);
        if (FAILED(hr)) return hr;

        IMFStreamDescriptor* sd = stream_->Descriptor();
        hr = MFCreatePresentationDescriptor(1, &sd, &pd_);
        if (SUCCEEDED(hr)) hr = pd_->SelectStream(0);
        return hr;
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFMediaEventGenerator) || riid == __uuidof(IMFMediaSource) ||
            riid == __uuidof(IMFMediaSourceEx))
            *ppv = static_cast<IMFMediaSourceEx*>(this);
        else if (riid == __uuidof(IMFGetService))
            *ppv = static_cast<IMFGetService*>(this);
        else if (riid == __uuidof(IKsControl))
            *ppv = static_cast<IKsControl*>(this);
        else if (riid == __uuidof(IMFSampleAllocatorControl))
            *ppv = static_cast<IMFSampleAllocatorControl*>(this);
        else {
            char b[40];
            Log("source: QI miss %s", ps3eye::IidText(riid, b));
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->GetEvent(flags, e);
    }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->BeginGetEvent(cb, state);
    }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->EndGetEvent(r, e);
    }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID ext, HRESULT status, const PROPVARIANT* v) override {
        ComPtr<IMFMediaEventQueue> q;
        HRESULT hr = Queue(&q);
        return FAILED(hr) ? hr : q->QueueEventParamVar(t, ext, status, v);
    }

    // IMFMediaSource
    STDMETHODIMP GetCharacteristics(DWORD* c) override {
        Log("source: GetCharacteristics");
        if (!c) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        *c = MFMEDIASOURCE_IS_LIVE;
        return S_OK;
    }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** out) override {
        Log("source: CreatePresentationDescriptor");
        if (!out) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        return pd_->Clone(out);
    }
    STDMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* timeFormat, const PROPVARIANT* startPos) override {
        Log("source: Start");
        if (!pd || !startPos) return E_INVALIDARG;
        if (timeFormat && *timeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;

        DWORD count = 0;
        HRESULT hr = pd->GetStreamDescriptorCount(&count);
        if (FAILED(hr)) return hr;
        for (DWORD i = 0; i < count; i++) {
            BOOL selected = FALSE;
            ComPtr<IMFStreamDescriptor> sd;
            hr = pd->GetStreamDescriptorByIndex(i, &selected, &sd);
            if (FAILED(hr)) return hr;
            DWORD id = 0;
            sd->GetStreamIdentifier(&id);
            if (id != 0) return MF_E_INVALIDSTREAMNUMBER;

            if (selected) {
                ComPtr<IMFMediaTypeHandler> handler;
                ComPtr<IMFMediaType> type;
                hr = sd->GetMediaTypeHandler(&handler);
                if (SUCCEEDED(hr)) hr = handler->GetCurrentMediaType(&type);
                if (FAILED(hr)) return hr;
                const bool wasActive = stream_->IsActive();
                hr = queue_->QueueEventParamUnk(wasActive ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK,
                                                static_cast<IMFMediaStream*>(stream_.Get()));
                if (FAILED(hr)) return hr;
                hr = stream_->Start(type.Get(), true);
                if (FAILED(hr)) {
                    Log("source: Start failed hr=0x%08X", hr);
                    return hr;
                }
            } else if (stream_->IsActive()) {
                stream_->Stop(true);
            }
        }
        return queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, startPos);
    }
    STDMETHODIMP Stop() override {
        Log("source: Stop");
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (stream_->IsActive()) stream_->Stop(true);
        return queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
    }
    STDMETHODIMP Pause() override {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        return shutdown_ ? MF_E_SHUTDOWN : MF_E_INVALID_STATE_TRANSITION;
    }
    STDMETHODIMP Shutdown() override {
        Log("source: Shutdown");
        ComPtr<MediaStream> stream;
        {
            std::lock_guard<std::recursive_mutex> l(mtx_);
            if (shutdown_) return MF_E_SHUTDOWN;
            shutdown_ = true;
            stream = stream_;
        }
        if (stream) stream->Shutdown();
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (queue_) queue_->Shutdown();
        stream_.Reset();
        pd_.Reset();
        return S_OK;
    }

    // IMFMediaSourceEx
    STDMETHODIMP GetSourceAttributes(IMFAttributes** out) override {
        Log("source: GetSourceAttributes");
        if (!out) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        return attrs_.CopyTo(out);
    }
    STDMETHODIMP GetStreamAttributes(DWORD id, IMFAttributes** out) override {
        Log("source: GetStreamAttributes");
        if (!out) return E_POINTER;
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
        *out = stream_->Attributes();
        (*out)->AddRef();
        return S_OK;
    }
    STDMETHODIMP SetD3DManager(IUnknown*) override {
        Log("source: SetD3DManager");
        return S_OK;
    }

    // IMFGetService
    STDMETHODIMP GetService(REFGUID svc, REFIID riid, LPVOID*) override {
        char a[40], b[40];
        Log("source: GetService %s %s", ps3eye::IidText(svc, a), ps3eye::IidText(riid, b));
        return MF_E_UNSUPPORTED_SERVICE;
    }

    // IKsControl: no driver-level properties (camera settings go through `ps3eyecam set`).
    STDMETHODIMP KsProperty(PKSPROPERTY p, ULONG len, LPVOID, ULONG, ULONG*) override {
        if (p && len >= sizeof(KSPROPERTY) && ksLogged_ < 32) {
            ksLogged_++;
            Log("source: KsProperty set=%08lX id=%lu flags=0x%lX -> not supported", p->Set.Data1, p->Id, p->Flags);
        }
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) override {
        Log("source: KsMethod");
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }
    STDMETHODIMP KsEvent(PKSEVENT e, ULONG, LPVOID, ULONG, ULONG*) override {
        Log("source: KsEvent %s", e ? "enable" : "disable-all");
        return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    // IMFSampleAllocatorControl
    STDMETHODIMP SetDefaultAllocator(DWORD streamId, IUnknown* allocator) override {
        Log("source: SetDefaultAllocator");
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (streamId != 0) return MF_E_INVALIDSTREAMNUMBER;
        stream_->SetAllocator(allocator);
        return S_OK;
    }
    STDMETHODIMP GetAllocatorUsage(DWORD outputStreamId, DWORD* inputStreamId,
                                   MFSampleAllocatorUsage* usage) override {
        Log("source: GetAllocatorUsage");
        if (!inputStreamId || !usage) return E_POINTER;
        if (outputStreamId != 0) return MF_E_INVALIDSTREAMNUMBER;
        *inputStreamId = outputStreamId;
        *usage = MFSampleAllocatorUsage_UsesProvidedAllocator;
        return S_OK;
    }

private:
    ~MediaSource() { g_objects--; }

    HRESULT Queue(ComPtr<IMFMediaEventQueue>* q) {
        std::lock_guard<std::recursive_mutex> l(mtx_);
        if (shutdown_) return MF_E_SHUTDOWN;
        *q = queue_;
        return S_OK;
    }

    LONG ref_ = 1;
    std::recursive_mutex mtx_;
    bool shutdown_ = false;
    std::atomic<int> ksLogged_{0};
    ComPtr<IMFAttributes> attrs_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFPresentationDescriptor> pd_;
    ComPtr<MediaStream> stream_;
};

// ---- activation object (what Frame Server CoCreates) ------------------------------------------

class Activate final : public IMFActivate {
public:
    Activate() { g_objects++; }
    HRESULT Initialize() {
        HRESULT hr = MFCreateAttributes(&attrs_, 2);
        if (SUCCEEDED(hr)) hr = attrs_->SetGUID(MFT_TRANSFORM_CLSID_Attribute, CLSID_PS3EyeCamSource);
        return hr;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFAttributes) || riid == __uuidof(IMFActivate)) {
            *ppv = static_cast<IMFActivate*>(this);
            AddRef();
            return S_OK;
        }
        char b[40];
        Log("activate: QI miss %s", ps3eye::IidText(riid, b));
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }

    // IMFActivate
    STDMETHODIMP ActivateObject(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        std::lock_guard<std::mutex> l(mtx_);
        // Frame Server may shut the source down directly and then activate again: never hand out a dead one.
        if (!source_ || source_->IsShutdown()) {
            ComPtr<MediaSource> s;
            s.Attach(new (std::nothrow) MediaSource());
            if (!s) return E_OUTOFMEMORY;
            HRESULT hr = s->Initialize(attrs_.Get());
            Log("activate: new source hr=0x%08X", hr);
            if (FAILED(hr)) {
                s->Shutdown();
                return hr;
            }
            source_ = s;
        }
        HRESULT hr = source_->QueryInterface(riid, ppv);
        if (FAILED(hr)) Log("activate: QI failed hr=0x%08X", hr);
        return hr;
    }
    STDMETHODIMP ShutdownObject() override {
        Log("activate: ShutdownObject");
        std::lock_guard<std::mutex> l(mtx_);
        if (source_ && !source_->IsShutdown()) source_->Shutdown();
        source_.Reset();
        return S_OK;
    }
    STDMETHODIMP DetachObject() override {
        Log("activate: DetachObject");
        std::lock_guard<std::mutex> l(mtx_);
        source_.Reset();
        return S_OK;
    }

    // IMFAttributes, forwarded
#define FWD(name, params, args) \
    STDMETHODIMP name params override { return attrs_->name args; }
    FWD(GetItem, (REFGUID k, PROPVARIANT* v), (k, v))
    FWD(GetItemType, (REFGUID k, MF_ATTRIBUTE_TYPE* t), (k, t))
    FWD(CompareItem, (REFGUID k, REFPROPVARIANT v, BOOL* r), (k, v, r))
    FWD(Compare, (IMFAttributes* a, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r), (a, m, r))
    FWD(GetUINT32, (REFGUID k, UINT32* v), (k, v))
    FWD(GetUINT64, (REFGUID k, UINT64* v), (k, v))
    FWD(GetDouble, (REFGUID k, double* v), (k, v))
    FWD(GetGUID, (REFGUID k, GUID* v), (k, v))
    FWD(GetStringLength, (REFGUID k, UINT32* v), (k, v))
    FWD(GetString, (REFGUID k, LPWSTR s, UINT32 n, UINT32* l), (k, s, n, l))
    FWD(GetAllocatedString, (REFGUID k, LPWSTR* s, UINT32* l), (k, s, l))
    FWD(GetBlobSize, (REFGUID k, UINT32* v), (k, v))
    FWD(GetBlob, (REFGUID k, UINT8* b, UINT32 n, UINT32* l), (k, b, n, l))
    FWD(GetAllocatedBlob, (REFGUID k, UINT8** b, UINT32* l), (k, b, l))
    FWD(GetUnknown, (REFGUID k, REFIID r, LPVOID* p), (k, r, p))
    FWD(SetItem, (REFGUID k, REFPROPVARIANT v), (k, v))
    FWD(DeleteItem, (REFGUID k), (k))
    FWD(DeleteAllItems, (), ())
    FWD(SetUINT32, (REFGUID k, UINT32 v), (k, v))
    FWD(SetUINT64, (REFGUID k, UINT64 v), (k, v))
    FWD(SetDouble, (REFGUID k, double v), (k, v))
    FWD(SetGUID, (REFGUID k, REFGUID v), (k, v))
    FWD(SetString, (REFGUID k, LPCWSTR v), (k, v))
    FWD(SetBlob, (REFGUID k, const UINT8* b, UINT32 n), (k, b, n))
    FWD(SetUnknown, (REFGUID k, IUnknown* u), (k, u))
    FWD(LockStore, (), ())
    FWD(UnlockStore, (), ())
    FWD(GetCount, (UINT32* n), (n))
    FWD(GetItemByIndex, (UINT32 i, GUID* k, PROPVARIANT* v), (i, k, v))
    FWD(CopyAllItems, (IMFAttributes* d), (d))
#undef FWD

private:
    // Releasing the activator must not shut down the source it handed out: Frame Server keeps using
    // the source after letting go of this object. Only ShutdownObject() does that.
    ~Activate() { g_objects--; }
    LONG ref_ = 1;
    std::mutex mtx_;
    ComPtr<IMFAttributes> attrs_;
    ComPtr<MediaSource> source_;
};

class ClassFactory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }  // static instance
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        ComPtr<Activate> a;
        a.Attach(new (std::nothrow) Activate());
        if (!a) return E_OUTOFMEMORY;
        HRESULT hr = a->Initialize();
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        Log("factory: CreateInstance in %s hr=0x%08X", exe, hr);
        return FAILED(hr) ? hr : a->QueryInterface(riid, ppv);
    }
    STDMETHODIMP LockServer(BOOL lock) override {
        lock ? g_locks++ : g_locks--;
        return S_OK;
    }
};
ClassFactory g_factory;

std::wstring ClsidKey() { return std::wstring(L"Software\\Classes\\CLSID\\") + ps3eye::kClsidString; }

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (clsid != CLSID_PS3EyeCamSource) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() { return g_objects == 0 && g_locks == 0 ? S_OK : S_FALSE; }

STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(g_module, path, MAX_PATH)) return HRESULT_FROM_WIN32(GetLastError());
    HKEY key;
    std::wstring k = ClsidKey() + L"\\InprocServer32";
    LSTATUS st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, k.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) return HRESULT_FROM_WIN32(st);
    st = RegSetValueExW(key, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(path),
                        static_cast<DWORD>((wcslen(path) + 1) * sizeof(wchar_t)));
    const wchar_t model[] = L"Both";
    if (st == ERROR_SUCCESS)
        st = RegSetValueExW(key, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(model), sizeof(model));
    RegCloseKey(key);
    if (st == ERROR_SUCCESS && RegOpenKeyExW(HKEY_LOCAL_MACHINE, ClsidKey().c_str(), 0, KEY_WRITE, &key) == ERROR_SUCCESS) {
        const wchar_t name[] = L"PS3 Eye Camera Source";
        RegSetValueExW(key, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(name), sizeof(name));
        RegCloseKey(key);
    }
    return HRESULT_FROM_WIN32(st);
}

STDAPI DllUnregisterServer() {
    LSTATUS st = RegDeleteTreeW(HKEY_LOCAL_MACHINE, ClsidKey().c_str());
    return st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(st);
}
