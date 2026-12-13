// Gamer encode latency probe: measures native per-frame encode latency, throughput and CPU cost
// of the GPU's hardware encoder through AMD AMF or Media Foundation, from NV12 D3D11 textures,
// with the same source, pacing and statistics for both, so the guest pipeline has a native target.
// Usage: encode_latency_probe.exe amf|mf [width] [height] [fps] [frames] [output]
// Environment:
//   GAMER_CODEC=hevc|h264 (default hevc)
//   GAMER_PACE=1 submits one frame per 1/fps like a display; 0 (default) submits as fast as allowed
//   GAMER_DEPTH=N frames allowed inside the encoder at once (default 1, as in the renderer)
//   GAMER_BITRATE=bits per second (default 40000000)
//   GAMER_MF_LOW_LATENCY=0 leaves Media Foundation's low-latency mode off (default 1, as in the renderer)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <mmsystem.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>

#include "public/include/core/Factory.h"
#include "public/include/components/VideoEncoderHEVC.h"
#include "public/include/components/VideoEncoderVCE.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

#define CHECK(stage, expr)                                                                       \
    do {                                                                                         \
        HRESULT check_hr = (expr);                                                               \
        if (FAILED(check_hr)) {                                                                  \
            std::printf("FAIL stage=%s hr=0x%08lx (%s:%d)\n", stage, (unsigned long)check_hr,    \
                        __FILE__, __LINE__);                                                     \
            std::exit(1);                                                                        \
        }                                                                                        \
    } while (0)

#define CHECK_AMF(stage, expr)                                                                   \
    do {                                                                                         \
        AMF_RESULT check_result = (expr);                                                        \
        if (check_result != AMF_OK) {                                                            \
            std::printf("FAIL stage=%s amf=%d (%s:%d)\n", stage, (int)check_result, __FILE__,    \
                        __LINE__);                                                               \
            std::exit(1);                                                                        \
        }                                                                                        \
    } while (0)

// Returns the integer value of environment variable name, or fallback when it is unset.
static long long EnvInt(const char *name, long long fallback) {
    const char *value = std::getenv(name);
    return value && *value ? std::atoll(value) : fallback;
}

static double Milliseconds(Clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

// Returns this process's user plus kernel CPU time in milliseconds.
static double ProcessCpuMilliseconds() {
    FILETIME creation, exit_time, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user);
    auto to_ms = [](FILETIME time) {
        return (double)(((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime) / 10000.0;
    };
    return to_ms(kernel) + to_ms(user);
}

// Draws moving, detailed content on the GPU and converts it to NV12 textures with the D3D11
// video processor. A noise texture made once at start-up gives the encoder real detail; each
// frame copies it at a new offset and adds a moving bar, so no CPU touches per-frame pixels.
struct FrameSource {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoProcessorEnumerator> processor_enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> noise_texture;
    ComPtr<ID3D11Texture2D> bgra_texture;
    ComPtr<ID3D11RenderTargetView> bgra_view;
    ComPtr<ID3D11VideoProcessorInputView> processor_input;
    std::vector<ComPtr<ID3D11Texture2D>> nv12_ring;
    std::vector<ComPtr<ID3D11VideoProcessorOutputView>> nv12_views;
    UINT width = 0, height = 0;

    void Init(UINT frame_width, UINT frame_height, UINT fps, int ring_size) {
        width = frame_width;
        height = frame_height;
        CHECK("QI ID3D11VideoDevice", device.As(&video_device));
        CHECK("QI ID3D11VideoContext", context.As(&video_context));
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content = {};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {fps, 1};
        content.InputWidth = width;
        content.InputHeight = height;
        content.OutputFrameRate = {fps, 1};
        content.OutputWidth = width;
        content.OutputHeight = height;
        content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        CHECK("CreateVideoProcessorEnumerator", video_device->CreateVideoProcessorEnumerator(&content, &processor_enumerator));
        CHECK("CreateVideoProcessor", video_device->CreateVideoProcessor(processor_enumerator.Get(), 0, &processor));

        D3D11_TEXTURE2D_DESC bgra_desc = {};
        bgra_desc.Width = width;
        bgra_desc.Height = height;
        bgra_desc.MipLevels = 1;
        bgra_desc.ArraySize = 1;
        bgra_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        bgra_desc.SampleDesc.Count = 1;
        bgra_desc.Usage = D3D11_USAGE_DEFAULT;
        bgra_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        CHECK("CreateTexture2D(BGRA)", device->CreateTexture2D(&bgra_desc, nullptr, &bgra_texture));
        CHECK("CreateRenderTargetView(BGRA)", device->CreateRenderTargetView(bgra_texture.Get(), nullptr, &bgra_view));

        // Twice the frame width, so a shifting window of it moves across the frame.
        std::vector<uint32_t> noise((size_t)width * 2 * height);
        uint32_t state = 12345;
        for (size_t row = 0; row < height; ++row)
            for (size_t column = 0; column < (size_t)width * 2; ++column) {
                state = state * 1664525u + 1013904223u;
                uint32_t block = (uint32_t)((column / 16) * 2654435761u ^ (row / 16) * 40503u);
                uint32_t grain = (state >> 24) & 0x3f;
                noise[row * width * 2 + column] = 0xff000000u | ((block & 0xc0c0c0u) + grain * 0x010101u);
            }
        D3D11_TEXTURE2D_DESC noise_desc = bgra_desc;
        noise_desc.Width = width * 2;
        noise_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA noise_data = {noise.data(), width * 2 * 4, 0};
        CHECK("CreateTexture2D(noise)", device->CreateTexture2D(&noise_desc, &noise_data, &noise_texture));

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_desc = {};
        input_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        CHECK("CreateVideoProcessorInputView",
              video_device->CreateVideoProcessorInputView(bgra_texture.Get(), processor_enumerator.Get(), &input_desc, &processor_input));

        for (int index = 0; index < ring_size; ++index) {
            D3D11_TEXTURE2D_DESC nv12_desc = bgra_desc;
            nv12_desc.Format = DXGI_FORMAT_NV12;
            nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
            ComPtr<ID3D11Texture2D> nv12;
            if (FAILED(device->CreateTexture2D(&nv12_desc, nullptr, &nv12))) {
                nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
                CHECK("CreateTexture2D(NV12)", device->CreateTexture2D(&nv12_desc, nullptr, &nv12));
            }
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC output_desc = {};
            output_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11VideoProcessorOutputView> view;
            CHECK("CreateVideoProcessorOutputView",
                  video_device->CreateVideoProcessorOutputView(nv12.Get(), processor_enumerator.Get(), &output_desc, &view));
            nv12_ring.push_back(nv12);
            nv12_views.push_back(view);
        }
    }

    // Renders frame frame_index into the next NV12 ring texture and returns that texture.
    ID3D11Texture2D *Render(int frame_index) {
        UINT offset = (UINT)(frame_index * 7) % width;
        D3D11_BOX window = {offset, 0, 0, offset + width, height, 1};
        context->CopySubresourceRegion(bgra_texture.Get(), 0, 0, 0, 0, noise_texture.Get(), 0, &window);
        ComPtr<ID3D11DeviceContext1> context1;
        CHECK("QI ID3D11DeviceContext1", context.As(&context1));
        float bar_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        LONG bar_left = (LONG)((frame_index * 13) % (width - 64));
        D3D11_RECT bar = {bar_left, 0, bar_left + 64, (LONG)height};
        context1->ClearView(bgra_view.Get(), bar_color, &bar, 1);
        size_t slot = (size_t)frame_index % nv12_ring.size();
        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = processor_input.Get();
        CHECK("VideoProcessorBlt", video_context->VideoProcessorBlt(processor.Get(), nv12_views[slot].Get(), 0, 1, &stream));
        return nv12_ring[slot].Get();
    }
};

// One encoder backend. Submit queues texture as frame frame_index; Collect returns the byte size
// of each finished frame, waiting up to wait_ms for the first one. Both return false on failure.
struct Encoder {
    virtual ~Encoder() = default;
    virtual void Submit(ID3D11Texture2D *texture, int frame_index, bool force_idr) = 0;
    virtual std::vector<size_t> Collect(int wait_ms) = 0;
};

struct AmfEncoder : Encoder {
    amf::AMFFactory *factory = nullptr;
    amf::AMFContextPtr context;
    amf::AMFComponentPtr encoder;
    bool hevc = true;
    bool query_blocks = false;
    FILE *output = nullptr;

    AmfEncoder(ID3D11Device *device, UINT width, UINT height, UINT fps, bool use_hevc, long long bitrate, FILE *out)
        : hevc(use_hevc), output(out) {
        HMODULE runtime = LoadLibraryW(AMF_DLL_NAME);
        if (!runtime) {
            std::printf("FAIL stage=LoadLibrary(%ls)\n", AMF_DLL_NAME);
            std::exit(1);
        }
        auto init = (AMFInit_Fn)GetProcAddress(runtime, AMF_INIT_FUNCTION_NAME);
        auto query_version = (AMFQueryVersion_Fn)GetProcAddress(runtime, AMF_QUERY_VERSION_FUNCTION_NAME);
        amf_uint64 runtime_version = 0;
        if (query_version) query_version(&runtime_version);
        std::printf("amf runtime %d.%d.%d, headers %d.%d.%d\n", (int)AMF_GET_MAJOR_VERSION(runtime_version),
                    (int)AMF_GET_MINOR_VERSION(runtime_version), (int)AMF_GET_SUBMINOR_VERSION(runtime_version),
                    AMF_VERSION_MAJOR, AMF_VERSION_MINOR, AMF_VERSION_RELEASE);
        CHECK_AMF("AMFInit", init(AMF_FULL_VERSION, &factory));
        CHECK_AMF("CreateContext", factory->CreateContext(&context));
        CHECK_AMF("InitDX11", context->InitDX11(device));
        CHECK_AMF("CreateComponent",
                  factory->CreateComponent(context, hevc ? AMFVideoEncoder_HEVC : AMFVideoEncoderVCE_AVC, &encoder));
        // Settings follow what a low-latency game stream needs: ultra-low-latency usage, speed
        // preset, CBR, no B-frames (AVC), and IDR only on request.
        if (hevc) {
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, ::AMFConstructSize(width, height));
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, ::AMFConstructRate(fps, 1));
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CBR);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, (amf_int64)bitrate);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, (amf_int64)bitrate);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, (amf_int64)100000);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                                 AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED);
            encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
            query_blocks = encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, (amf_int64)1) == AMF_OK;
        } else {
            encoder->SetProperty(AMF_VIDEO_ENCODER_USAGE, AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY);
            encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, ::AMFConstructSize(width, height));
            encoder->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, ::AMFConstructRate(fps, 1));
            encoder->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED);
            encoder->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD, AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR);
            encoder->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, (amf_int64)bitrate);
            encoder->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, (amf_int64)bitrate);
            encoder->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, (amf_int64)0);
            encoder->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, (amf_int64)100000);
            encoder->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
            query_blocks = encoder->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT, (amf_int64)1) == AMF_OK;
        }
        CHECK_AMF("Init", encoder->Init(amf::AMF_SURFACE_NV12, width, height));
        std::printf("amf encoder ready: query_timeout=%s\n", query_blocks ? "1ms" : "unsupported, polling");
    }

    void Submit(ID3D11Texture2D *texture, int, bool force_idr) override {
        amf::AMFSurfacePtr surface;
        CHECK_AMF("CreateSurfaceFromDX11Native", context->CreateSurfaceFromDX11Native(texture, &surface, nullptr));
        if (force_idr) {
            if (hevc) {
                surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR);
                surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, true);
            } else {
                surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE, AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR);
                surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, true);
                surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, true);
            }
        }
        AMF_RESULT result;
        while ((result = encoder->SubmitInput(surface)) == AMF_INPUT_FULL) Sleep(1);
        CHECK_AMF("SubmitInput", result);
    }

    std::vector<size_t> Collect(int wait_ms) override {
        std::vector<size_t> sizes;
        auto deadline = Clock::now() + std::chrono::milliseconds(wait_ms);
        for (;;) {
            amf::AMFDataPtr data;
            AMF_RESULT result = encoder->QueryOutput(&data);
            if (result == AMF_OK && data) {
                amf::AMFBufferPtr buffer(data);
                sizes.push_back(buffer->GetSize());
                if (output) fwrite(buffer->GetNative(), 1, buffer->GetSize(), output);
                continue;
            }
            if (result != AMF_OK && result != AMF_REPEAT) CHECK_AMF("QueryOutput", result);
            if (!sizes.empty() || Clock::now() >= deadline) return sizes;
            if (!query_blocks) Sleep(1);
        }
    }
};

// Media Foundation path, configured as Gamer's renderer configures it. A thread blocks on the
// encoder's events and queues them, so the main thread can wait with a timeout.
struct MfEncoder : Encoder {
    ComPtr<IMFActivate> activate;
    ComPtr<IMFTransform> transform;
    ComPtr<ICodecAPI> codec_api;
    ComPtr<IMFMediaEventGenerator> events;
    ComPtr<IMFDXGIDeviceManager> device_manager;
    MFT_OUTPUT_STREAM_INFO output_info = {};
    bool provides_samples = false;
    LONGLONG frame_duration = 0;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<MediaEventType> event_queue;
    int need_input = 0;
    std::thread event_thread;
    FILE *output = nullptr;

    MfEncoder(ID3D11Device *device, UINT width, UINT height, UINT fps, bool hevc, long long bitrate, FILE *out)
        : output(out) {
        CHECK("MFStartup", MFStartup(MF_VERSION));
        UINT reset_token = 0;
        CHECK("MFCreateDXGIDeviceManager", MFCreateDXGIDeviceManager(&reset_token, &device_manager));
        CHECK("ResetDevice", device_manager->ResetDevice(device, reset_token));
        MFT_REGISTER_TYPE_INFO output_type_info = {MFMediaType_Video, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264};
        IMFActivate **activates = nullptr;
        UINT32 count = 0;
        CHECK("MFTEnumEx", MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                     nullptr, &output_type_info, &activates, &count));
        if (!count) {
            std::printf("FAIL stage=MFTEnumEx no hardware encoder\n");
            std::exit(1);
        }
        activate = activates[0];
        for (UINT32 index = 0; index < count; ++index) activates[index]->Release();
        CoTaskMemFree(activates);
        CHECK("ActivateObject", activate->ActivateObject(IID_PPV_ARGS(&transform)));
        ComPtr<IMFAttributes> attributes;
        CHECK("GetAttributes", transform->GetAttributes(&attributes));
        attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        bool low_latency = EnvInt("GAMER_MF_LOW_LATENCY", 1) != 0;
        attributes->SetUINT32(MF_LOW_LATENCY, low_latency);
        CHECK("SET_D3D_MANAGER", transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)device_manager.Get()));
        CHECK("QI ICodecAPI", transform.As(&codec_api));
        VARIANT value;
        value.vt = VT_UI4;
        value.ulVal = eAVEncCommonRateControlMode_CBR;
        codec_api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &value);
        value.ulVal = (ULONG)bitrate;
        codec_api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &value);
        value.ulVal = low_latency;
        codec_api->SetValue(&CODECAPI_AVLowLatencyMode, &value);
        value.ulVal = 0;
        codec_api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &value);
        value.ulVal = 100000;
        codec_api->SetValue(&CODECAPI_AVEncMPVGOPSize, &value);

        ComPtr<IMFMediaType> output_type;
        CHECK("MFCreateMediaType(out)", MFCreateMediaType(&output_type));
        output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        output_type->SetGUID(MF_MT_SUBTYPE, hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
        output_type->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)bitrate);
        MFSetAttributeSize(output_type.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(output_type.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(output_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        output_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        output_type->SetUINT32(MF_MT_MPEG2_PROFILE, hevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_Main);
        CHECK("SetOutputType", transform->SetOutputType(0, output_type.Get(), 0));
        ComPtr<IMFMediaType> input_type;
        CHECK("MFCreateMediaType(in)", MFCreateMediaType(&input_type));
        input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        input_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(input_type.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(input_type.Get(), MF_MT_FRAME_RATE, fps, 1);
        input_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        CHECK("SetInputType", transform->SetInputType(0, input_type.Get(), 0));
        CHECK("GetOutputStreamInfo", transform->GetOutputStreamInfo(0, &output_info));
        provides_samples = (output_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        frame_duration = 10000000LL / fps;
        CHECK("QI IMFMediaEventGenerator", transform.As(&events));
        CHECK("BEGIN_STREAMING", transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        CHECK("START_OF_STREAM", transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
        std::printf("mf encoder ready: low_latency=%d provides_samples=%d\n", low_latency, provides_samples);
        event_thread = std::thread([this] {
            for (;;) {
                ComPtr<IMFMediaEvent> event;
                if (FAILED(events->GetEvent(0, &event))) return;
                MediaEventType type = MEUnknown;
                event->GetType(&type);
                std::lock_guard<std::mutex> lock(mutex);
                if (type == METransformNeedInput) ++need_input;
                else event_queue.push_back(type);
                changed.notify_all();
            }
        });
        event_thread.detach();
    }

    void Submit(ID3D11Texture2D *texture, int frame_index, bool force_idr) override {
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!changed.wait_for(lock, std::chrono::seconds(2), [this] { return need_input > 0; })) {
                std::printf("FAIL stage=mf-need-input timeout\n");
                std::exit(1);
            }
            --need_input;
        }
        if (force_idr) {
            VARIANT value;
            value.vt = VT_UI4;
            value.ulVal = 1;
            codec_api->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &value);
        }
        ComPtr<IMFMediaBuffer> buffer;
        CHECK("MFCreateDXGISurfaceBuffer", MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), texture, 0, FALSE, &buffer));
        ComPtr<IMF2DBuffer> buffer_2d;
        DWORD length = 0;
        if (SUCCEEDED(buffer.As(&buffer_2d))) buffer_2d->GetContiguousLength(&length);
        buffer->SetCurrentLength(length);
        ComPtr<IMFSample> sample;
        CHECK("MFCreateSample", MFCreateSample(&sample));
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(frame_index * frame_duration);
        sample->SetSampleDuration(frame_duration);
        CHECK("ProcessInput", transform->ProcessInput(0, sample.Get(), 0));
    }

    std::vector<size_t> Collect(int wait_ms) override {
        std::vector<size_t> sizes;
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait_for(lock, std::chrono::milliseconds(wait_ms), [this] { return !event_queue.empty(); });
        while (!event_queue.empty()) {
            MediaEventType type = event_queue.front();
            event_queue.pop_front();
            if (type != METransformHaveOutput) continue;
            lock.unlock();
            MFT_OUTPUT_DATA_BUFFER output_buffer = {};
            ComPtr<IMFSample> own_sample;
            if (!provides_samples) {
                ComPtr<IMFMediaBuffer> own_buffer;
                CHECK("MFCreateMemoryBuffer", MFCreateMemoryBuffer(output_info.cbSize ? output_info.cbSize : 8 << 20, &own_buffer));
                CHECK("MFCreateSample(out)", MFCreateSample(&own_sample));
                own_sample->AddBuffer(own_buffer.Get());
                output_buffer.pSample = own_sample.Get();
            }
            DWORD status = 0;
            HRESULT hr = transform->ProcessOutput(0, 1, &output_buffer, &status);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ComPtr<IMFMediaType> new_type;
                CHECK("GetOutputAvailableType", transform->GetOutputAvailableType(0, 0, &new_type));
                CHECK("SetOutputType(renegotiate)", transform->SetOutputType(0, new_type.Get(), 0));
            } else {
                CHECK("ProcessOutput", hr);
                ComPtr<IMFMediaBuffer> contiguous;
                CHECK("ConvertToContiguousBuffer", output_buffer.pSample->ConvertToContiguousBuffer(&contiguous));
                BYTE *data = nullptr;
                DWORD length = 0;
                contiguous->Lock(&data, nullptr, &length);
                if (output) fwrite(data, 1, length, output);
                contiguous->Unlock();
                sizes.push_back(length);
                if (provides_samples) output_buffer.pSample->Release();
            }
            if (output_buffer.pEvents) output_buffer.pEvents->Release();
            lock.lock();
        }
        return sizes;
    }
};

static ComPtr<IDXGIAdapter1> PickAdapter() {
    ComPtr<IDXGIFactory1> factory;
    CHECK("CreateDXGIFactory1", CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            std::printf("adapter: %ls vendor=0x%04x\n", desc.Description, desc.VendorId);
            return adapter;
        }
    }
    std::printf("FAIL stage=no hardware adapter\n");
    std::exit(1);
}

static void PrintPercentiles(const char *name, std::vector<double> values) {
    if (values.empty()) return;
    std::sort(values.begin(), values.end());
    auto at = [&](double fraction) { return values[std::min(values.size() - 1, (size_t)(values.size() * fraction))]; };
    std::printf("%s ms: p50=%.2f p95=%.2f p99=%.2f max=%.2f\n", name, at(0.50), at(0.95), at(0.99), values.back());
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::string backend = argc > 1 ? argv[1] : "amf";
    UINT width = argc > 2 ? (UINT)atoi(argv[2]) : 2400;
    UINT height = argc > 3 ? (UINT)atoi(argv[3]) : 1504;
    UINT fps = argc > 4 ? (UINT)atoi(argv[4]) : 165;
    int frames = argc > 5 ? atoi(argv[5]) : 1200;
    const char *output_path = argc > 6 ? argv[6] : nullptr;
    const char *codec = std::getenv("GAMER_CODEC");
    bool hevc = !codec || std::string(codec) != "h264";
    bool paced = EnvInt("GAMER_PACE", 0) != 0;
    int depth = (int)std::max(1LL, EnvInt("GAMER_DEPTH", 1));
    long long bitrate = EnvInt("GAMER_BITRATE", 40000000);
    std::printf("gamer encode_latency_probe backend=%s %ux%u@%u codec=%s frames=%d paced=%d depth=%d bitrate=%lld\n",
                backend.c_str(), width, height, fps, hevc ? "hevc" : "h264", frames, paced, depth, bitrate);
    timeBeginPeriod(1);
    CHECK("CoInitializeEx", CoInitializeEx(nullptr, COINIT_MULTITHREADED));

    ComPtr<IDXGIAdapter1> adapter = PickAdapter();
    FrameSource source;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    CHECK("D3D11CreateDevice", D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                                 levels, 2, D3D11_SDK_VERSION, &source.device, nullptr, &source.context));
    ComPtr<ID3D10Multithread> multithread;
    CHECK("QI ID3D10Multithread", source.device.As(&multithread));
    multithread->SetMultithreadProtected(TRUE);
    source.Init(width, height, fps, depth + 2);

    FILE *output = nullptr;
    if (output_path) fopen_s(&output, output_path, "wb");
    Encoder *encoder = backend == "mf" ? (Encoder *)new MfEncoder(source.device.Get(), width, height, fps, hevc, bitrate, output)
                                       : (Encoder *)new AmfEncoder(source.device.Get(), width, height, fps, hevc, bitrate, output);

    // Frames are timed from just before rendering to the moment their bitstream is returned,
    // which is what a streaming host sees between capture and send.
    std::vector<Clock::time_point> start_times(frames);
    std::vector<double> latencies_ms, submit_ms;
    size_t bytes = 0;
    int submitted = 0, received = 0, late_ticks = 0;
    const auto period = std::chrono::nanoseconds(1000000000LL / fps);
    auto next_tick = Clock::now();
    double cpu_start = ProcessCpuMilliseconds();
    auto wall_start = Clock::now();
    while (received < frames) {
        bool may_submit = submitted < frames && submitted - received < depth;
        if (may_submit && (!paced || Clock::now() >= next_tick)) {
            if (paced) {
                next_tick += period;
                if (Clock::now() > next_tick) {
                    ++late_ticks;
                    next_tick = Clock::now();
                }
            }
            start_times[submitted] = Clock::now();
            ID3D11Texture2D *texture = source.Render(submitted);
            encoder->Submit(texture, submitted, submitted == 0 || submitted == frames / 2);
            submit_ms.push_back(Milliseconds(Clock::now() - start_times[submitted]));
            ++submitted;
            continue;
        }
        int wait_ms = 50;
        if (may_submit && paced)
            wait_ms = (int)std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(next_tick - Clock::now()).count());
        std::vector<size_t> sizes;
        if (submitted > received) sizes = encoder->Collect(wait_ms);
        for (size_t size : sizes) {
            if (received < submitted) latencies_ms.push_back(Milliseconds(Clock::now() - start_times[received]));
            bytes += size;
            ++received;
        }
        if (sizes.empty() && submitted > received && Clock::now() - start_times[received] > std::chrono::seconds(2)) {
            std::printf("FAIL stage=timeout submitted=%d received=%d\n", submitted, received);
            return 1;
        }
        // A paced loop waits for the next tick here if the encoder is already idle.
        if (paced && may_submit) {
            auto remaining = next_tick - Clock::now();
            if (remaining > std::chrono::milliseconds(1)) std::this_thread::sleep_for(remaining - std::chrono::milliseconds(1));
            while (Clock::now() < next_tick) std::this_thread::yield();
        }
    }
    double seconds = std::chrono::duration<double>(Clock::now() - wall_start).count();
    double cpu_ms = ProcessCpuMilliseconds() - cpu_start;
    if (output) fclose(output);
    std::printf("frames=%d seconds=%.3f fps=%.1f mbit_per_s=%.1f late_ticks=%d cpu_percent_of_core=%.1f\n", received,
                seconds, received / seconds, bytes * 8 / seconds / 1e6, late_ticks, cpu_ms / seconds / 10);
    PrintPercentiles("render+submit", submit_ms);
    PrintPercentiles("render-to-output", latencies_ms);
    std::printf("PASS\n");
    return 0;
}
