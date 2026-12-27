// Audio del sistema (lo que suena por los altavoces) en AAC.
//
// Se despierta 4 veces por segundo y procesa todo lo acumulado de una vez.
#include "app.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

#define TRY(x)                      \
    do {                            \
        HRESULT hr_ = (x);          \
        if (FAILED(hr_)) return hr_; \
    } while (0)

namespace {

constexpr int kRate = 48000;
constexpr int kFrame = 4;  // estéreo, 16 bits
constexpr DWORD kPoll = 250;
constexpr int64_t kLag = 300 * 10000;     // margen antes de dar un hueco por silencio
constexpr int64_t kDrift = 30 * 10000;    // desfase tolerado entre el reloj del audio y el del sistema
constexpr int kEncoderDelay = 1024;       // muestras que el codificador añade al principio
const GUID kAacEncoder = {0x93AF0C51, 0x2275, 0x45d2, {0xA3, 0x5B, 0xF2, 0xBA, 0x21, 0xCA, 0xED, 0x00}};

int64_t to_time(int64_t frames) { return frames * kSecond / kRate; }
int64_t to_frames(int64_t time) { return time * kRate / kSecond; }

class AacEncoder {
public:
    HRESULT open(Ring* ring) {
        ring_ = ring;
        TRY(CoCreateInstance(kAacEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_)));
        ComPtr<IMFMediaType> in, out;
        TRY(make_type(MFAudioFormat_PCM, in));
        TRY(in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kFrame));
        TRY(in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * kFrame));
        TRY(mft_->SetInputType(0, in.Get(), 0));
        TRY(make_type(MFAudioFormat_AAC, out));
        TRY(out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000));  // 160 kb/s
        TRY(mft_->SetOutputType(0, out.Get(), 0));
        MFT_OUTPUT_STREAM_INFO info = {};
        TRY(mft_->GetOutputStreamInfo(0, &info));
        TRY(MFCreateSample(&sample_));
        TRY(MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, 8192), &buffer_));
        TRY(sample_->AddBuffer(buffer_.Get()));
        return mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    }

    // Instante al que corresponde la próxima muestra que se entregue.
    int64_t position() const { return anchor_ + to_time(fed_); }
    void set_position(int64_t t) { anchor_ = t - to_time(fed_); }

    // data == nullptr: silencio.
    HRESULT feed(const BYTE* data, int64_t frames) {
        while (frames > 0) {
            DWORD n = (DWORD)std::min<int64_t>(frames, kRate / 4), size = n * kFrame;
            ComPtr<IMFSample> s;
            ComPtr<IMFMediaBuffer> b;
            TRY(MFCreateSample(&s));
            TRY(MFCreateMemoryBuffer(size, &b));
            BYTE* p = nullptr;
            TRY(b->Lock(&p, nullptr, nullptr));
            if (data) memcpy(p, data, size);
            else memset(p, 0, size);
            b->Unlock();
            b->SetCurrentLength(size);
            TRY(s->AddBuffer(b.Get()));
            TRY(s->SetSampleTime(to_time(fed_)));
            TRY(s->SetSampleDuration(to_time(n)));
            TRY(mft_->ProcessInput(0, s.Get(), 0));
            fed_ += n;
            frames -= n;
            if (data) data += size;
            TRY(drain());
        }
        return S_OK;
    }

private:
    HRESULT make_type(const GUID& subtype, ComPtr<IMFMediaType>& t) {
        TRY(MFCreateMediaType(&t));
        TRY(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
        TRY(t->SetGUID(MF_MT_SUBTYPE, subtype));
        TRY(t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate));
        TRY(t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
        return t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    }

    HRESULT drain() {
        for (;;) {
            buffer_->SetCurrentLength(0);
            MFT_OUTPUT_DATA_BUFFER o = {};
            o.pSample = sample_.Get();
            DWORD status = 0;
            HRESULT hr = mft_->ProcessOutput(0, 1, &o, &status);
            if (o.pEvents) o.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
            TRY(hr);
            BYTE* p = nullptr;
            DWORD n = 0;
            TRY(buffer_->Lock(&p, nullptr, &n));
            Span s = {p, n};
            if (n) ring_->push(anchor_ + to_time(packets_++ * 1024 - kEncoderDelay), kAudio, &s, 1);
            buffer_->Unlock();
        }
    }

    Ring* ring_ = nullptr;
    ComPtr<IMFTransform> mft_;
    ComPtr<IMFSample> sample_;
    ComPtr<IMFMediaBuffer> buffer_;
    int64_t anchor_ = 0, fed_ = 0, packets_ = 0;
};

// Avisa cuando se cambia de altavoces o auriculares.
class DeviceWatcher : public IMMNotificationClient {
public:
    explicit DeviceWatcher(HANDLE changed) : changed_(changed) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(IMMNotificationClient)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = this;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) SetEvent(changed_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    HANDLE changed_;
};

struct Loopback {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;

    HRESULT open(IMMDeviceEnumerator* devices) {
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> cl;
        ComPtr<IAudioCaptureClient> cap;
        TRY(devices->GetDefaultAudioEndpoint(eRender, eConsole, &dev));
        TRY(dev->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, (void**)cl.GetAddressOf()));
        // Windows se encarga de convertir cualquier formato a 48 kHz estéreo.
        WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, kRate, kRate * kFrame, kFrame, 16, 0};
        TRY(cl->Initialize(AUDCLNT_SHAREMODE_SHARED,
                           AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                               AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                           kSecond, 0, &f, nullptr));
        TRY(cl->GetService(IID_PPV_ARGS(&cap)));
        TRY(cl->Start());
        client = cl;
        capture = cap;
        return S_OK;
    }
    void close() {
        if (client) client->Stop();
        capture.Reset();
        client.Reset();
    }

    HRESULT read(AacEncoder& enc) {
        for (;;) {
            BYTE* data = nullptr;
            UINT32 n = 0;
            DWORD flags = 0;
            UINT64 qpc = 0;
            HRESULT hr = capture->GetBuffer(&data, &n, &flags, nullptr, &qpc);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) return S_OK;
            TRY(hr);
            int64_t gap = flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR ? 0 : (int64_t)qpc - enc.position();
            UINT32 skip = 0;
            if (gap > kDrift) enc.feed(nullptr, to_frames(gap));
            else if (gap < -kDrift) skip = (UINT32)std::min<int64_t>(n, to_frames(-gap));
            hr = enc.feed(flags & AUDCLNT_BUFFERFLAGS_SILENT ? nullptr : data + skip * kFrame, n - skip);
            capture->ReleaseBuffer(n);
            TRY(hr);
        }
    }
};

HRESULT run(Context& c, HANDLE changed) {
    ComPtr<IMMDeviceEnumerator> devices;
    TRY(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)));
    AacEncoder enc;
    TRY(enc.open(c.ring));
    DeviceWatcher watcher(changed);
    devices->RegisterEndpointNotificationCallback(&watcher);

    Loopback loop;
    int64_t last = now100(), retry = 0;
    enc.set_position(last);
    HANDLE h[2] = {c.stop, changed};
    HRESULT hr = S_OK;
    while (SUCCEEDED(hr)) {
        DWORD w = WaitForMultipleObjects(2, h, FALSE, kPoll);
        if (w == WAIT_OBJECT_0) break;
        int64_t now = now100();
        if (now - last > 3 * kSecond) {  // el equipo estuvo suspendido
            c.ring->clear();
            enc.set_position(now);
        }
        last = now;
        if (w == WAIT_OBJECT_0 + 1) {
            loop.close();
            retry = 0;
        }
        if (!loop.client && now >= retry) {
            loop.open(devices.Get());
            retry = now + 5 * kSecond;
        }
        if (loop.client && FAILED(loop.read(enc))) loop.close();
        // Si no suena nada, Windows no entrega datos: se rellena con silencio.
        int64_t gap = now - kLag - enc.position();
        if (gap > 0) hr = enc.feed(nullptr, to_frames(gap));
    }
    loop.close();
    devices->UnregisterEndpointNotificationCallback(&watcher);
    return hr;
}

}  // namespace

DWORD WINAPI audio_thread(void* context) {
    Context& c = *(Context*)context;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    do run(c, changed);
    while (WaitForSingleObject(c.stop, 5000) == WAIT_TIMEOUT);
    CloseHandle(changed);
    MFShutdown();
    CoUninitialize();
    return 0;
}
