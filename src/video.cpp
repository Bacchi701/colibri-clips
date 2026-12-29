// Captura de pantalla y compresión.
//
// Todo ocurre en la GPU: Desktop Duplication entrega la imagen, el procesador
// de vídeo la escala y convierte a NV12, y el codificador por hardware (NVENC,
// AMF o Quick Sync, a través de Media Foundation) la comprime. A la CPU solo
// llega el resultado, unos pocos KB por fotograma.
#include "app.h"
#include "cursor_shader.h"
#include "h264.h"

#include <codecapi.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#ifdef __MINGW32__  // declaraciones que faltan en MinGW
STDAPI MFTEnum2(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*, const MFT_REGISTER_TYPE_INFO*,
                IMFAttributes*, IMFActivate***, UINT32*);
static const GUID MFT_ENUM_ADAPTER_LUID = {0x1d39518c, 0xe220, 0x4da8, {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};
__CRT_UUID_DECL(ICodecAPI, 0x901db4c7, 0x31ce, 0x41a2, 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda)
#else
#include <strmif.h>
#endif

using Microsoft::WRL::ComPtr;

#define TRY(x)                      \
    do {                            \
        HRESULT hr_ = (x);          \
        if (FAILED(hr_)) return hr_; \
    } while (0)

namespace {

constexpr int64_t kKeyInterval = 2 * kSecond;
constexpr int64_t kIdleInterval = kSecond;  // imagen quieta: 1 fotograma por segundo
constexpr int kPool = 8;
// Tope de calidad (QP de H.264; menos es mejor). Con la pantalla tranquila el
// codificador gastaría todo el bitrate en afinar una imagen que ya se ve
// perfecta, y el búfer ocuparía varias veces más.
constexpr UINT kBestQp = 22;

// Espera con temporizador de alta resolución, sin subir la frecuencia del reloj
// de todo el sistema (timeBeginPeriod afecta al consumo de los demás programas).
class Sleeper {
public:
    explicit Sleeper(HANDLE stop) : stop_(stop) {
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    ~Sleeper() { CloseHandle(timer_); }
    // Devuelve false si hay que terminar.
    bool until(int64_t t) {
        int64_t d = t - now100();
        if (d <= 0) return WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT;
        LARGE_INTEGER due;
        due.QuadPart = -d;
        SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
        HANDLE h[2] = {stop_, timer_};
        return WaitForMultipleObjects(2, h, FALSE, INFINITE) != WAIT_OBJECT_0;
    }

private:
    HANDLE stop_, timer_;
};

// ---------------------------------------------------------------- Codificador

class Encoder {
public:
    ~Encoder() { close(); }

    HRESULT open(bool hardware, IMFDXGIDeviceManager* manager, LUID adapter, Ring* ring, UINT w, UINT h,
                 UINT fps, UINT bitrate, UINT best_qp) {
        ring_ = ring;
        w_ = w;
        h_ = h;
        MFT_REGISTER_TYPE_INFO in = {MFMediaType_Video, MFVideoFormat_NV12};
        MFT_REGISTER_TYPE_INFO out = {MFMediaType_Video, MFVideoFormat_H264};
        UINT32 flags = (hardware ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT) | MFT_ENUM_FLAG_SORTANDFILTER;
        IMFActivate** list = nullptr;
        UINT32 n = 0;
        ComPtr<IMFAttributes> attrs;
        if (hardware) {
            TRY(MFCreateAttributes(&attrs, 1));
            TRY(attrs->SetBlob(MFT_ENUM_ADAPTER_LUID, (const UINT8*)&adapter, sizeof adapter));
        }
        TRY(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, flags, &in, &out, attrs.Get(), &list, &n));
        HRESULT hr = MF_E_TOPO_CODEC_NOT_FOUND;
        for (UINT32 i = 0; i < n; i++) {
            if (FAILED(hr)) {
                activate_ = list[i];
                hr = list[i]->ActivateObject(IID_PPV_ARGS(&mft_));
                if (SUCCEEDED(hr)) hr = configure(hardware ? manager : nullptr, fps, bitrate, best_qp);
                if (FAILED(hr)) close();
            }
            list[i]->Release();
        }
        CoTaskMemFree(list);
        return hr;
    }

    // Recoge lo que el codificador ya haya terminado, sin esperar.
    HRESULT pump() {
        if (!events_) return S_OK;
        for (;;) {
            ComPtr<IMFMediaEvent> e;
            HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &e);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) return S_OK;
            TRY(hr);
            MediaEventType type = MEUnknown;
            e->GetType(&type);
            if (type == METransformNeedInput) {
                need_++;
            } else if (type == METransformHaveOutput) {
                TRY(fetch());
            } else if (type == MEError) {
                HRESULT status = E_FAIL;
                e->GetStatus(&status);
                return FAILED(status) ? status : E_FAIL;
            }
        }
    }

    // S_FALSE: el codificador está ocupado y el fotograma se descarta.
    HRESULT submit(IMFMediaBuffer* buffer, int64_t pts, int64_t duration, bool key, Sleeper& sleeper) {
        if (events_) {
            TRY(pump());
            // Con la CPU saturada el codificador tarda en pedir datos: mejor
            // esperar que perder el fotograma.
            for (int i = 0; !need_ && i < 50; i++) {
                if (!sleeper.until(now100() + 10000)) return S_FALSE;
                TRY(pump());
            }
            if (!need_) return S_FALSE;
        }
        ComPtr<IMFSample> sample;
        TRY(MFCreateSample(&sample));
        TRY(sample->AddBuffer(buffer));
        TRY(sample->SetSampleTime(pts));
        TRY(sample->SetSampleDuration(duration));
        if (key) set(CODECAPI_AVEncVideoForceKeyFrame, 1);
        HRESULT hr = mft_->ProcessInput(in_id_, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) return S_FALSE;
        TRY(hr);
        if (events_) {
            need_--;
            return S_OK;
        }
        do hr = fetch();
        while (hr == S_OK);
        return hr == MF_E_TRANSFORM_NEED_MORE_INPUT ? S_OK : hr;
    }

private:
    void close() {
        // Los codificadores asíncronos rematan cada fotograma en hilos propios y
        // no avisan al acabar. El de NVIDIA hace caer el programa si se suelta
        // antes, así que se le da tiempo de sobra: esto ocurre muy rara vez.
        if (events_) Sleep(500);
        events_.Reset();
        api_.Reset();
        mft_.Reset();
        if (activate_) activate_->ShutdownObject();
        activate_.Reset();
        need_ = 0;
    }

    bool set(const GUID& key, UINT32 value) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_UI4;
        v.ulVal = value;
        return api_ && SUCCEEDED(api_->SetValue(&key, &v));
    }
    bool set_bool(const GUID& key, bool value) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BOOL;
        v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
        return api_ && SUCCEEDED(api_->SetValue(&key, &v));
    }

    HRESULT make_type(const GUID& subtype, UINT fps, ComPtr<IMFMediaType>& t) {
        TRY(MFCreateMediaType(&t));
        TRY(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        TRY(t->SetGUID(MF_MT_SUBTYPE, subtype));
        TRY(MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, w_, h_));
        TRY(MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, fps, 1));
        TRY(MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        TRY(t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        TRY(t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
        TRY(t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
        TRY(t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
        return t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    }

    HRESULT configure(IMFDXGIDeviceManager* manager, UINT fps, UINT bitrate, UINT best_qp) {
        ComPtr<IMFAttributes> attrs;
        UINT32 async = FALSE;
        if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async);
        if (async) TRY(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
        if (manager) TRY(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)manager));
        if (FAILED(mft_->GetStreamIDs(1, &in_id_, 1, &out_id_))) in_id_ = out_id_ = 0;

        // Bitrate variable: una imagen quieta apenas ocupa espacio. El máximo es
        // igual que la media porque esta se cumple a muy largo plazo: tras horas
        // de escritorio tranquilo, un juego entero se grabaría al máximo.
        mft_.As(&api_);
        set(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_PeakConstrainedVBR);
        set(CODECAPI_AVEncCommonMeanBitRate, bitrate);
        set(CODECAPI_AVEncCommonMaxBitRate, bitrate);
        if (best_qp) set(CODECAPI_AVEncVideoMinQP, best_qp);
        set(CODECAPI_AVEncMPVGOPSize, fps * 2);
        set(CODECAPI_AVEncMPVDefaultBPictureCount, 0);
        if (!set_bool(CODECAPI_AVLowLatencyMode, true)) set(CODECAPI_AVLowLatencyMode, 1);

        ComPtr<IMFMediaType> out, in;
        TRY(make_type(MFVideoFormat_H264, fps, out));
        TRY(out->SetUINT32(MF_MT_AVG_BITRATE, bitrate));
        TRY(out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High));
        if (FAILED(mft_->SetOutputType(out_id_, out.Get(), 0))) {
            TRY(out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main));
            TRY(mft_->SetOutputType(out_id_, out.Get(), 0));
        }
        TRY(make_type(MFVideoFormat_NV12, fps, in));
        TRY(mft_->SetInputType(in_id_, in.Get(), 0));
        if (async) TRY(mft_.As(&events_));
        TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        return mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    }

    HRESULT fetch() {
        MFT_OUTPUT_STREAM_INFO info = {};
        TRY(mft_->GetOutputStreamInfo(out_id_, &info));
        MFT_OUTPUT_DATA_BUFFER o = {};
        o.dwStreamID = out_id_;
        ComPtr<IMFSample> own;
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            ComPtr<IMFMediaBuffer> b;
            TRY(MFCreateSample(&own));
            TRY(MFCreateMemoryBuffer(info.cbSize ? info.cbSize : w_ * h_ * 3 / 2, &b));
            TRY(own->AddBuffer(b.Get()));
            o.pSample = own.Get();
        }
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &o, &status);
        if (o.pEvents) o.pEvents->Release();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> t;
            TRY(mft_->GetOutputAvailableType(out_id_, 0, &t));
            return mft_->SetOutputType(out_id_, t.Get(), 0);
        }
        TRY(hr);
        ComPtr<IMFSample> sample;
        if (own) {
            sample = own;
        } else if (o.pSample) {  // no se usa Attach: en MinGW-w64 suma una referencia y perdería memoria
            sample = o.pSample;
            o.pSample->Release();
        }
        return sample ? store(sample.Get()) : S_OK;
    }

    // Annex B -> NAL con prefijo de longitud, listo para MP4.
    HRESULT store(IMFSample* sample) {
        LONGLONG pts = 0;
        TRY(sample->GetSampleTime(&pts));
        ComPtr<IMFMediaBuffer> buffer;
        TRY(sample->ConvertToContiguousBuffer(&buffer));
        BYTE* data = nullptr;
        DWORD size = 0;
        TRY(buffer->Lock(&data, nullptr, &size));
        nals_.clear();
        bool key = false;
        parse(data, size, key);
        if (key && !have_params_) {  // algunos codificadores solo los publican en el tipo de salida
            ComPtr<IMFMediaType> t;
            UINT8* blob = nullptr;
            UINT32 n = 0;
            if (SUCCEEDED(mft_->GetOutputCurrentType(out_id_, &t)) &&
                SUCCEEDED(t->GetAllocatedBlob(MF_MT_MPEG_SEQUENCE_HEADER, &blob, &n))) {
                params(blob, n);
                CoTaskMemFree(blob);
            }
        }
        if (have_params_ && !nals_.empty()) {
            lengths_.resize(nals_.size());
            spans_.clear();
            for (size_t i = 0; i < nals_.size(); i++) {
                lengths_[i] = _byteswap_ulong(nals_[i].size);
                spans_.push_back({&lengths_[i], 4});
                spans_.push_back(nals_[i]);
            }
            ring_->push(pts, key ? kKey : 0u, spans_.data(), (int)spans_.size());
        }
        buffer->Unlock();
        return S_OK;
    }

    void parse(const BYTE* data, DWORD size, bool& key) {
        for_each_nal(data, size, [&](const uint8_t* p, uint32_t n) {
            int type = p[0] & 31;
            if (type == 5) key = true;
            if (type == 1 || type == 5) nals_.push_back({p, n});
        });
        if (key) params(data, size);
    }

    void params(const BYTE* data, DWORD size) {
        Span sps = {}, pps = {};
        for_each_nal(data, size, [&](const uint8_t* p, uint32_t n) {
            int type = p[0] & 31;
            if (type == 7) sps = {p, n};
            if (type == 8) pps = {p, n};
        });
        if (sps.size < 4 || !pps.size) return;
        ring_->set_params((const uint8_t*)sps.data, sps.size, (const uint8_t*)pps.data, pps.size, w_, h_);
        have_params_ = true;
    }

    ComPtr<IMFActivate> activate_;
    ComPtr<IMFTransform> mft_;
    ComPtr<ICodecAPI> api_;
    ComPtr<IMFMediaEventGenerator> events_;
    Ring* ring_ = nullptr;
    DWORD in_id_ = 0, out_id_ = 0;
    UINT w_ = 0, h_ = 0;
    int need_ = 0;
    bool have_params_ = false;
    std::vector<Span> nals_, spans_;
    std::vector<uint32_t> lengths_;
};

// -------------------------------------------------------------------- Puntero

// Desktop Duplication entrega el puntero aparte de la imagen.
class Cursor {
public:
    HRESULT open(ID3D11Device* dev) {
        dev_ = dev;
        TRY(dev->CreateVertexShader(kCursor_vs, sizeof kCursor_vs, nullptr, &vs_));
        TRY(dev->CreatePixelShader(kCursor_ps, sizeof kCursor_ps, nullptr, &ps_));
        D3D11_INPUT_ELEMENT_DESC el = {"V", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
        TRY(dev->CreateInputLayout(&el, 1, kCursor_vs, sizeof kCursor_vs, &layout_));
        D3D11_BUFFER_DESC bd = {64, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
        TRY(dev->CreateBuffer(&bd, nullptr, &vb_));
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        TRY(dev->CreateSamplerState(&sd, &sampler_));
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        TRY(dev->CreateRasterizerState(&rd, &raster_));
        D3D11_BLEND_DESC b = {};
        D3D11_RENDER_TARGET_BLEND_DESC& t = b.RenderTarget[0];
        t.BlendEnable = TRUE;
        t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.SrcBlendAlpha = D3D11_BLEND_ZERO;
        t.DestBlendAlpha = D3D11_BLEND_ONE;
        t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        t.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        t.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        TRY(dev->CreateBlendState(&b, &normal_));
        t.SrcBlend = D3D11_BLEND_INV_DEST_COLOR;  // píxeles que invierten el fondo
        t.DestBlend = D3D11_BLEND_INV_SRC_COLOR;
        return dev->CreateBlendState(&b, &invert_);
    }

    void update(IDXGIOutputDuplication* dup, const DXGI_OUTDUPL_FRAME_INFO& info) {
        if (info.LastMouseUpdateTime.QuadPart) {
            visible_ = info.PointerPosition.Visible != 0;
            pos_ = info.PointerPosition.Position;
        }
        if (!info.PointerShapeBufferSize) return;
        shape_.resize(info.PointerShapeBufferSize);
        DXGI_OUTDUPL_POINTER_SHAPE_INFO si = {};
        UINT need = 0;
        if (SUCCEEDED(dup->GetFramePointerShape((UINT)shape_.size(), shape_.data(), &need, &si))) load(si);
    }

    bool visible() const { return visible_ && color_; }

    // sw, sh: tamaño de la textura (sin girar). dw, dh: tamaño del escritorio.
    void draw(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rt, DXGI_MODE_ROTATION rot, float sw, float sh,
              float dw, float dh) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        float* v = (float*)m.pData;
        for (int i = 0; i < 4; i++) {
            float u = (float)(i & 1), t = (float)(i >> 1);
            float x = pos_.x + u * w_, y = pos_.y + t * h_, sx = x, sy = y;
            if (rot == DXGI_MODE_ROTATION_ROTATE90) { sx = y; sy = dw - x; }
            if (rot == DXGI_MODE_ROTATION_ROTATE180) { sx = dw - x; sy = dh - y; }
            if (rot == DXGI_MODE_ROTATION_ROTATE270) { sx = dh - y; sy = x; }
            *v++ = sx / sw * 2 - 1;
            *v++ = 1 - sy / sh * 2;
            *v++ = u;
            *v++ = t;
        }
        ctx->Unmap(vb_.Get(), 0);
        UINT stride = 16, offset = 0;
        D3D11_VIEWPORT vp = {0, 0, sw, sh, 0, 1};
        ctx->IASetInputLayout(layout_.Get());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->IASetVertexBuffers(0, 1, vb_.GetAddressOf(), &stride, &offset);
        ctx->VSSetShader(vs_.Get(), nullptr, 0);
        ctx->PSSetShader(ps_.Get(), nullptr, 0);
        ctx->PSSetSamplers(0, 1, sampler_.GetAddressOf());
        ctx->RSSetState(raster_.Get());
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rt, nullptr);
        ctx->OMSetBlendState(normal_.Get(), nullptr, ~0u);
        ctx->PSSetShaderResources(0, 1, color_.GetAddressOf());
        ctx->Draw(4, 0);
        if (xor_) {
            ctx->OMSetBlendState(invert_.Get(), nullptr, ~0u);
            ctx->PSSetShaderResources(0, 1, xor_.GetAddressOf());
            ctx->Draw(4, 0);
        }
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
    }

private:
    void load(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& si) {
        w_ = si.Width;
        h_ = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? si.Height / 2 : si.Height;
        std::vector<uint32_t> color((size_t)w_ * h_), inv((size_t)w_ * h_);
        bool any = false;
        for (UINT y = 0; y < h_; y++) {
            for (UINT x = 0; x < w_; x++) {
                size_t at = (size_t)y * w_ + x;
                if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                    BYTE bit = (BYTE)(0x80 >> (x & 7));
                    bool a = shape_[y * si.Pitch + x / 8] & bit;
                    bool o = shape_[(y + h_) * si.Pitch + x / 8] & bit;
                    if (!a) color[at] = o ? 0xFFFFFFFF : 0xFF000000;
                    else if (o) inv[at] = 0xFFFFFFFF;
                } else {
                    uint32_t c = *(const uint32_t*)&shape_[y * si.Pitch + x * 4];
                    if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) color[at] = c;
                    else if (!(c >> 24)) color[at] = c | 0xFF000000;
                    else inv[at] = c & 0xFFFFFF;
                }
                any |= inv[at] != 0;
            }
        }
        color_ = texture(color);
        xor_ = any ? texture(inv) : nullptr;
    }

    ComPtr<ID3D11ShaderResourceView> texture(const std::vector<uint32_t>& px) {
        D3D11_TEXTURE2D_DESC d = {w_, h_, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                                  D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA s = {px.data(), w_ * 4, 0};
        ComPtr<ID3D11Texture2D> t;
        ComPtr<ID3D11ShaderResourceView> v;
        if (SUCCEEDED(dev_->CreateTexture2D(&d, &s, &t))) dev_->CreateShaderResourceView(t.Get(), nullptr, &v);
        return v;
    }

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11InputLayout> layout_;
    ComPtr<ID3D11Buffer> vb_;
    ComPtr<ID3D11SamplerState> sampler_;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<ID3D11BlendState> normal_, invert_;
    ComPtr<ID3D11ShaderResourceView> color_, xor_;
    std::vector<BYTE> shape_;
    POINT pos_ = {};
    UINT w_ = 0, h_ = 0;
    bool visible_ = false;
};

// ---------------------------------------------------- Escalado y color (NV12)

class Converter {
public:
    HRESULT open(ID3D11Device* dev, ID3D11DeviceContext* ctx, UINT w, UINT h) {
        out_w_ = w;
        out_h_ = h;
        dev_ = dev;
        ctx_ = ctx;
        TRY(dev_.As(&vdev_));
        return ctx_.As(&vctx_);
    }

    // sw, sh: textura de origen. dw, dh: escritorio ya girado.
    HRESULT source(UINT sw, UINT sh, UINT dw, UINT dh, DXGI_MODE_ROTATION rot) {
        if (vp_ && sw == sw_ && sh == sh_ && rot == rot_) return S_OK;
        sw_ = sw;
        sh_ = sh;
        dw_ = dw;
        dh_ = dh;
        rot_ = rot;
        vp_.Reset();
        enum_.Reset();
        canvas_.Reset();
        canvas_rt_.Reset();
        outputs_.clear();
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC d = {};
        d.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        d.InputFrameRate = d.OutputFrameRate = {60, 1};
        d.InputWidth = sw;
        d.InputHeight = sh;
        d.OutputWidth = out_w_;
        d.OutputHeight = out_h_;
        d.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        TRY(vdev_->CreateVideoProcessorEnumerator(&d, &enum_));
        ComPtr<ID3D11VideoProcessor> vp;
        TRY(vdev_->CreateVideoProcessor(enum_.Get(), 0, &vp));
        ID3D11VideoProcessor* p = vp.Get();
        vctx_->VideoProcessorSetStreamAutoProcessingMode(p, 0, FALSE);
        vctx_->VideoProcessorSetStreamFrameFormat(p, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vctx_->VideoProcessorSetStreamColorSpace1(p, 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vctx_->VideoProcessorSetOutputColorSpace1(p, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        D3D11_VIDEO_COLOR black = {};
        black.YCbCr = {16 / 255.f, 0.5f, 0.5f, 1};
        vctx_->VideoProcessorSetOutputBackgroundColor(p, TRUE, &black);
        if (rot > DXGI_MODE_ROTATION_IDENTITY)
            vctx_->VideoProcessorSetStreamRotation(p, 0, TRUE, (D3D11_VIDEO_PROCESSOR_ROTATION)(rot - 1));
        // Se mantiene la proporción aunque un juego cambie la resolución.
        UINT w = out_w_, h = (UINT)((uint64_t)out_w_ * dh / dw);
        if (h > out_h_) {
            h = out_h_;
            w = (UINT)((uint64_t)out_h_ * dw / dh);
        }
        if (out_w_ - w < 4) w = out_w_;
        if (out_h_ - h < 4) h = out_h_;
        LONG x = (LONG)((out_w_ - w) / 2 & ~1u), y = (LONG)((out_h_ - h) / 2 & ~1u);
        RECT dst = {x, y, x + (LONG)w, y + (LONG)h}, all = {0, 0, (LONG)out_w_, (LONG)out_h_};
        vctx_->VideoProcessorSetStreamDestRect(p, 0, TRUE, &dst);
        vctx_->VideoProcessorSetOutputTargetRect(p, TRUE, &all);
        vp_ = vp;
        return S_OK;
    }

    HRESULT convert(ID3D11Texture2D* frame, Cursor& cursor, ID3D11Texture2D* target) {
        ComPtr<ID3D11VideoProcessorInputView> in;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC id = {};
        id.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        // Sin puntero visible (lo normal en un juego) no hace falta copiar la imagen.
        if (!cursor.visible()) vdev_->CreateVideoProcessorInputView(frame, enum_.Get(), &id, &in);
        if (!in) {
            if (!canvas_) {
                D3D11_TEXTURE2D_DESC d;
                frame->GetDesc(&d);
                d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                d.CPUAccessFlags = d.MiscFlags = 0;
                TRY(dev_->CreateTexture2D(&d, nullptr, &canvas_));
                TRY(dev_->CreateRenderTargetView(canvas_.Get(), nullptr, &canvas_rt_));
            }
            ctx_->CopyResource(canvas_.Get(), frame);
            if (cursor.visible())
                cursor.draw(ctx_.Get(), canvas_rt_.Get(), rot_, (float)sw_, (float)sh_, (float)dw_, (float)dh_);
            TRY(vdev_->CreateVideoProcessorInputView(canvas_.Get(), enum_.Get(), &id, &in));
        }
        ID3D11VideoProcessorOutputView* out = nullptr;
        for (Out& o : outputs_)
            if (o.texture == target) out = o.view.Get();
        if (!out) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC od = {};
            od.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            Out o;
            o.texture = target;
            TRY(vdev_->CreateVideoProcessorOutputView(target, enum_.Get(), &od, &o.view));
            out = o.view.Get();
            outputs_.push_back(o);
        }
        D3D11_VIDEO_PROCESSOR_STREAM s = {};
        s.Enable = TRUE;
        s.pInputSurface = in.Get();
        return vctx_->VideoProcessorBlt(vp_.Get(), out, 0, 1, &s);
    }

private:
    struct Out {
        ID3D11Texture2D* texture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
    };
    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext1> vctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> enum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    ComPtr<ID3D11Texture2D> canvas_;
    ComPtr<ID3D11RenderTargetView> canvas_rt_;
    std::vector<Out> outputs_;
    UINT out_w_ = 0, out_h_ = 0, sw_ = 0, sh_ = 0, dw_ = 0, dh_ = 0;
    DXGI_MODE_ROTATION rot_ = DXGI_MODE_ROTATION_UNSPECIFIED;
};

// --------------------------------------------------------------------- Sesión

// Texturas NV12 de entrada al codificador. Una está libre cuando nadie más
// conserva una referencia a su IMFMediaBuffer.
struct Pool {
    ComPtr<ID3D11Texture2D> tex[kPool];
    ComPtr<IMFMediaBuffer> buf[kPool];

    HRESULT open(ID3D11Device* dev, UINT w, UINT h) {
        D3D11_TEXTURE2D_DESC d = {w, h, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER, 0, 0};
        for (int i = 0; i < kPool; i++) {
            HRESULT hr = dev->CreateTexture2D(&d, nullptr, &tex[i]);
            if (FAILED(hr) && i == 0) {
                d.BindFlags = D3D11_BIND_RENDER_TARGET;
                hr = dev->CreateTexture2D(&d, nullptr, &tex[i]);
            }
            TRY(hr);
            TRY(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex[i].Get(), 0, FALSE, &buf[i]));
            DWORD size = 0;
            ComPtr<IMF2DBuffer> b2;
            if (SUCCEEDED(buf[i].As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&size))) buf[i]->SetCurrentLength(size);
        }
        return S_OK;
    }
    int free_slot(int except) {
        for (int i = 0; i < kPool; i++) {
            if (i == except) continue;
            buf[i]->AddRef();
            if (buf[i]->Release() == 1) return i;
        }
        return -1;
    }
};

HRESULT find_output(const wchar_t* name, ComPtr<IDXGIAdapter1>& adapter, ComPtr<IDXGIOutput1>& output) {
    ComPtr<IDXGIFactory1> factory;
    TRY(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    bool found = false;
    for (int pass = 0; pass < 2 && !found; pass++) {  // si el monitor elegido no está, el principal
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; !found && factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; i++) {
            ComPtr<IDXGIOutput> o;
            for (UINT j = 0; !found && a->EnumOutputs(j, o.ReleaseAndGetAddressOf()) == S_OK; j++) {
                DXGI_OUTPUT_DESC d;
                if (FAILED(o->GetDesc(&d)) || !d.AttachedToDesktop) continue;
                bool primary = !d.DesktopCoordinates.left && !d.DesktopCoordinates.top;
                if (pass == 0 && *name ? wcscmp(name, d.DeviceName) != 0 : !primary) continue;
                adapter = a;
                found = SUCCEEDED(o.As(&output));
            }
        }
    }
    return found ? S_OK : DXGI_ERROR_NOT_FOUND;
}

HRESULT session(Context& c, bool& running) {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    TRY(find_output(c.monitor, adapter, output));
    DXGI_OUTPUT_DESC od;
    TRY(output->GetDesc(&od));
    DXGI_ADAPTER_DESC1 ad;
    TRY(adapter->GetDesc1(&ad));

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    // El controlador no necesita hilos propios para tan poco trabajo.
    const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                       D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
    if (FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                 nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return MF_E_UNSUPPORTED_D3D_TYPE;  // sin controlador gráfico real
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);
    // El trabajo es mínimo, pero debe salir a tiempo con la GPU al 100 %.
    ComPtr<IDXGIDevice1> gd;
    if (SUCCEEDED(dev.As(&gd))) gd->SetGPUThreadPriority(7);

    ComPtr<IMFDXGIDeviceManager> manager;
    UINT token = 0;
    TRY(MFCreateDXGIDeviceManager(&token, &manager));
    TRY(manager->ResetDevice(dev.Get(), token));

    UINT dw = (UINT)(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
    UINT dh = (UINT)(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
    UINT w = 0, h = 0, fps = 0;
    Encoder enc;
    HRESULT hr = E_FAIL;
    bool hardware = true;
    for (int i = 0; i < 2 && FAILED(hr); i++) {
        hardware = i == 0;
        fps = (UINT)(hardware ? c.fps : std::min(c.fps, 30));
        UINT limit = (UINT)(hardware ? c.max_height : std::min(c.max_height, 720));
        double k = std::min({1.0, (double)limit / std::min(dw, dh), 4096.0 / std::max(dw, dh)});
        w = (UINT)(dw * k + 0.5) & ~1u;
        h = (UINT)(dh * k + 0.5) & ~1u;
        // Quien fija los Mbps a mano manda: sin tope de calidad.
        UINT bitrate = c.mbps ? (UINT)c.mbps * 1000000 : (UINT)(0.13 * w * h * fps);
        hr = enc.open(hardware, manager.Get(), ad.AdapterLuid, c.ring, w, h, fps, bitrate, c.mbps ? 0 : kBestQp);
    }
    TRY(hr);

    Pool pool;
    TRY(pool.open(dev.Get(), w, h));
    Cursor cursor;
    TRY(cursor.open(dev.Get()));
    Converter conv;
    TRY(conv.open(dev.Get(), ctx.Get(), w, h));
    Sleeper sleeper(c.stop);

    const int64_t period = kSecond / fps, slack = period / 3;
    int64_t due = 0, last_pts = 0, last_key = 0, since = 0, retry = 0;
    int last = -1;
    bool held = false, fresh = false;
    ComPtr<IDXGIOutputDuplication> dup;

    auto submit = [&](int slot, int64_t pts) -> HRESULT {
        bool key = pts - last_key >= kKeyInterval;
        HRESULT r = enc.submit(pool.buf[slot].Get(), pts, period, key, sleeper);
        if (r != S_OK) return r;
        if (key) last_key = pts;
        last_pts = pts;
        last = slot;
        return S_OK;
    };

    while (sleeper.until(due - slack)) {
        TRY(enc.pump());
        // Imagen quieta: se repite la última para que el clip llegue hasta "ahora".
        if (last >= 0 && now100() - last_pts >= kIdleInterval) TRY(submit(last, now100()));

        if (!dup) {
            hr = output->DuplicateOutput(dev.Get(), &dup);
            if (hr == DXGI_ERROR_UNSUPPORTED || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
                return hr;
            if (FAILED(hr)) {  // pantalla bloqueada, UAC o cambio de resolución en curso
                TRY(output->GetDesc(&od));
                if (!od.AttachedToDesktop) return DXGI_ERROR_NOT_FOUND;
                retry = std::clamp(retry * 2, kSecond / 40, kSecond);
                due = now100() + retry;
                continue;
            }
            retry = 0;
            held = false;
            fresh = true;
            since = now100();
            if (!running) {
                running = true;
                PostMessageW(c.window, WM_APP_STATUS, hardware ? kRecording : kSoftware, 0);
            }
        }

        // El fotograma se devuelve justo antes de pedir el siguiente: así
        // Windows acumula los cambios sin hacer copias intermedias.
        if (held) {
            held = false;
            dup->ReleaseFrame();
        }
        DXGI_OUTDUPL_FRAME_INFO info = {};
        ComPtr<IDXGIResource> res;
        hr = dup->AcquireNextFrame(500, &info, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) {
            dup.Reset();
            TRY(dev->GetDeviceRemovedReason());
            continue;
        }
        held = true;
        int64_t now = now100();
        due = std::max(due + period, now);
        bool was_visible = cursor.visible();
        cursor.update(dup.Get(), info);
        int64_t present = info.LastPresentTime.QuadPart ? qpc_to_100ns(info.LastPresentTime.QuadPart) : 0;
        if (!present) {
            if (fresh && now - since < kSecond / 2) continue;       // todavía no hay imagen válida
            if (!fresh && !was_visible && !cursor.visible()) continue;  // solo se movió un puntero oculto
        }
        fresh = false;

        ComPtr<ID3D11Texture2D> frame;
        TRY(res.As(&frame));
        DXGI_OUTDUPL_DESC dd;
        dup->GetDesc(&dd);
        D3D11_TEXTURE2D_DESC td;
        frame->GetDesc(&td);
        TRY(conv.source(td.Width, td.Height, dd.ModeDesc.Width, dd.ModeDesc.Height, dd.Rotation));
        int slot = pool.free_slot(last);
        if (slot < 0) continue;
        TRY(conv.convert(frame.Get(), cursor, pool.tex[slot].Get()));
        TRY(submit(slot, present > last_pts && present <= now ? present : std::max(now, last_pts + 10000)));
    }
    return S_OK;
}

}  // namespace

DWORD WINAPI video_thread(void* context) {
    Context& c = *(Context*)context;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    int failures = 0;
    do {
        bool running = false;
        HRESULT hr = session(c, running);
        failures = running ? 0 : failures + 1;
        // Un fallo puntual (reinicio del controlador, monitor que cambia) se
        // reintenta en silencio; solo se avisa si no se recupera.
        if (hr == DXGI_ERROR_UNSUPPORTED && failures == 1) PostMessageW(c.window, WM_APP_STATUS, kWrongGpu, hr);
        else if (FAILED(hr) && failures == 5) PostMessageW(c.window, WM_APP_STATUS, kVideoFailed, hr);
    } while (WaitForSingleObject(c.stop, failures > 5 ? 10000 : 1000) == WAIT_TIMEOUT);
    MFShutdown();
    CoUninitialize();
    return 0;
}
