// Sonido del equipo (lo que suena por los altavoces) y, si se pide, del micrófono,
// mezclados en una sola pista AAC.
//
// Se despierta 4 veces por segundo y procesa todo lo acumulado de una vez.
#include "app.h"
#include "gate.h"
#include "mixer.h"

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

constexpr int kFrame = 4;  // estéreo, 16 bits
constexpr DWORD kPoll = 250;
constexpr int kEncoderDelay = 1024;  // muestras que el codificador añade al principio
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
    void set_position(int64_t t) { anchor_ = t - to_time(fed_); }

    HRESULT feed(const int16_t* pcm, int64_t frames) {
        while (frames > 0) {
            DWORD n = (DWORD)std::min<int64_t>(frames, kRate / 4), size = n * kFrame;
            ComPtr<IMFSample> s;
            ComPtr<IMFMediaBuffer> b;
            TRY(MFCreateSample(&s));
            TRY(MFCreateMemoryBuffer(size, &b));
            BYTE* p = nullptr;
            TRY(b->Lock(&p, nullptr, nullptr));
            memcpy(p, pcm, size);
            b->Unlock();
            b->SetCurrentLength(size);
            TRY(s->AddBuffer(b.Get()));
            TRY(s->SetSampleTime(to_time(fed_)));
            TRY(s->SetSampleDuration(to_time(n)));
            TRY(mft_->ProcessInput(0, s.Get(), 0));
            fed_ += n;
            frames -= n;
            pcm += n * 2;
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

// Avisa cuando se cambia de altavoces, de auriculares o de micrófono.
class DeviceWatcher : public IMMNotificationClient {
public:
    explicit DeviceWatcher(HANDLE wake) : wake_(wake) {}
    LONG changed() { return InterlockedExchange(&changed_, 0); }  // un bit por EDataFlow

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
        if (role == eConsole) {
            InterlockedOr(&changed_, 1 << flow);
            SetEvent(wake_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    HANDLE wake_;
    volatile LONG changed_ = 0;
};

// Lo que suena por los altavoces (eRender) o lo que oye el micrófono (eCapture).
// Usa el dispositivo predeterminado de Windows.
struct Capture {
    const EDataFlow flow;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    int64_t retry = 0;
    int64_t since = 0;  // micrófono: cuándo empezó lo que falta por leer
    Gate gate;          // y su filtro de ruido

    explicit Capture(EDataFlow f) : flow(f) {}

    // Devuelve S_FALSE si no había nada que abrir.
    HRESULT update(IMMDeviceEnumerator* devices, bool wanted, LONG changed) {
        if (!wanted || (changed >> flow & 1)) {
            close();
            retry = 0;
        }
        if (!wanted || client || now100() < retry) return S_FALSE;
        HRESULT hr = open(devices);
        since = now100();
        retry = since + 5 * kSecond;
        return hr;
    }

    HRESULT open(IMMDeviceEnumerator* devices) {
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient2> cl;
        ComPtr<IAudioCaptureClient> cap;
        TRY(devices->GetDefaultAudioEndpoint(flow, eConsole, &dev));
        TRY(dev->Activate(__uuidof(IAudioClient2), CLSCTX_INPROC_SERVER, nullptr, (void**)cl.GetAddressOf()));
        // El micrófono, sin los efectos de Windows (ruido, eco…), que gastarían CPU todo
        // el día: del ruido se ocupa Gate. Si el aparato no lo admite, se graba con ellos.
        if (flow == eCapture) {
            AudioClientProperties raw = {};
            raw.cbSize = sizeof raw;
            raw.eCategory = AudioCategory_Other;
            raw.Options = AUDCLNT_STREAMOPTIONS_RAW;
            cl->SetClientProperties(&raw);
        }
        // Windows se encarga de convertir cualquier formato a 48 kHz estéreo de 16 bits.
        WAVEFORMATEX f = {WAVE_FORMAT_PCM, 2, kRate, kRate * kFrame, kFrame, 16, 0};
        TRY(cl->Initialize(AUDCLNT_SHAREMODE_SHARED,
                           (flow == eRender ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0) | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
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

    // Pasa a la mezcla todo lo que haya llegado. `start`: instante en que empieza la mezcla.
    void read(Mixer& mix, int64_t start, float volume = 1) {
        const Mixer::Source source = flow == eRender ? Mixer::kSystem : Mixer::kMic;
        while (client) {
            BYTE* data = nullptr;
            UINT32 n = 0;
            DWORD flags = 0;
            UINT64 qpc = 0;
            HRESULT hr = capture->GetBuffer(&data, &n, &flags, nullptr, &qpc);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) {
                since = now100();
                return;
            }
            if (FAILED(hr)) return close();
            int64_t at = mix.next(source);
            if (flow == eCapture) {  // hay micrófonos que dan mal la hora: vale la de llegada
                at = to_frames(since - start);
                since += to_time(n);
            } else if (!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) {
                at = to_frames((int64_t)qpc - start);
            }
            const int16_t* pcm = flags & AUDCLNT_BUFFERFLAGS_SILENT ? nullptr : (const int16_t*)data;
            if (flow == eRender || !pcm) {
                mix.add(source, at, pcm, n);
            } else {
                for (int64_t i = 0; i < n; i += Gate::kBlock) {
                    const int16_t* p = pcm + i * 2;
                    const int64_t m = std::min(n - i, Gate::kBlock);
                    const Ramp g = gate.next(p, m);
                    mix.add(source, at + i, p, m, {g.from * volume, g.to * volume});
                }
            }
            capture->ReleaseBuffer(n);
        }
    }
};

HRESULT run(Context& c) {
    ComPtr<IMMDeviceEnumerator> devices;
    TRY(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)));
    AacEncoder enc;
    TRY(enc.open(c.ring));
    DeviceWatcher watcher(c.audio);
    devices->RegisterEndpointNotificationCallback(&watcher);

    static Mixer mix;  // es grande para la pila
    Capture system(eRender), mic(eCapture);
    int64_t start = now100(), last = start;
    mix.reset();
    enc.set_position(start);
    HRESULT hr = S_OK;
    auto encode = [&](const int16_t* pcm, int64_t n) {
        if (SUCCEEDED(hr)) hr = enc.feed(pcm, n);
    };
    while (SUCCEEDED(hr)) {
        WaitForSingleObject(c.audio, kPoll);
        if (now100() - last > 3 * kSecond) {  // el equipo estuvo suspendido
            c.ring->clear();
            start = now100();
            mix.reset();
            enc.set_position(start);
        }
        LONG changed = watcher.changed();
        system.update(devices.Get(), c.sound & kSystemSound, changed);
        HRESULT opened = mic.update(devices.Get(), c.sound & kMicSound, changed);
        if (opened != S_FALSE) PostMessageW(c.window, WM_APP_MIC, 0, opened);

        // Tras un atasco, Windows entrega de golpe hasta un segundo: que quepa.
        mix.take(to_frames(now100() - start) - kRate * 11 / 10, encode);
        system.read(mix, start);
        mic.read(mix, start, (float)c.mic_volume / 100);
        mix.take(mix.ready(to_frames(now100() - start), mic.client != nullptr), encode);
        last = now100();
    }
    system.close();
    mic.close();
    devices->UnregisterEndpointNotificationCallback(&watcher);
    return hr;
}

}  // namespace

DWORD WINAPI audio_thread(void* context) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    for (;;) {
        run(*(Context*)context);
        Sleep(5000);
    }
}
