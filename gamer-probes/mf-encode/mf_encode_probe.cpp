// Gamer gate D3 probe: encode 120 NV12 frames that live only in D3D11 textures
// through a Media Foundation hardware H.264 encoder, and write an Annex B stream.
// Usage: mf_encode_probe.exe [output.h264] [width] [height] [fps] [source]
// Environment: GAMER_CODEC=h264|hevc, GAMER_FRAMES=N (default 120), GAMER_MAX_INFLIGHT=N (default
// unlimited; 1 matches the renderer's one-frame-at-a-time encode).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <strmif.h>
#include <dbghelp.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static int kFrameCount = 120;
static int kForcedIdrFrame = 60;
static bool use_hevc = false;

// Returns the integer value of environment variable name, or fallback when it is unset.
static int EnvInt(const char *name, int fallback) {
    const char *value = std::getenv(name);
    return value && *value ? std::atoi(value) : fallback;
}

#define CHECK(stage, expr)                                                         \
    do {                                                                           \
        HRESULT check_hr = (expr);                                                 \
        if (FAILED(check_hr)) {                                                    \
            std::printf("FAIL stage=%s hr=0x%08lx (%s:%d)\n", stage,               \
                        (unsigned long)check_hr, __FILE__, __LINE__);              \
            std::exit(1);                                                          \
        }                                                                          \
    } while (0)

static std::string Narrow(const wchar_t *wide) {
    if (!wide) return "";
    int length = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    std::string out(length > 0 ? length - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), length, nullptr, nullptr);
    return out;
}

// Picks the first hardware adapter, preferring AMD (0x1002), NVIDIA (0x10de), then Intel (0x8086).
static ComPtr<IDXGIAdapter1> PickAdapter(DXGI_ADAPTER_DESC1 *chosen_desc) {
    ComPtr<IDXGIFactory1> factory;
    CHECK("CreateDXGIFactory1", CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter1> best;
    int best_rank = 100;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        std::printf("adapter %u: %s vendor=0x%04x luid=%08lx:%08lx flags=0x%x\n", index,
                    Narrow(desc.Description).c_str(), desc.VendorId,
                    (unsigned long)desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart, desc.Flags);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        int rank = desc.VendorId == 0x1002 ? 0 : desc.VendorId == 0x10de ? 1 : desc.VendorId == 0x8086 ? 2 : 3;
        if (rank < best_rank) {
            best_rank = rank;
            best = adapter;
            *chosen_desc = desc;
        }
    }
    if (!best) {
        std::printf("FAIL stage=PickAdapter no hardware adapter\n");
        std::exit(1);
    }
    return best;
}

// Returns the activation object of the first hardware H.264 or HEVC encoder (per use_hevc) on the
// adapter with adapter_luid.
static ComPtr<IMFActivate> FindHardwareEncoder(LUID adapter_luid) {
    ComPtr<IMFAttributes> enum_attributes;
    CHECK("MFCreateAttributes(enum)", MFCreateAttributes(&enum_attributes, 1));
    CHECK("SetBlob(ADAPTER_LUID)", enum_attributes->SetBlob(MFT_ENUM_ADAPTER_LUID,
                                                           (const UINT8 *)&adapter_luid, sizeof(adapter_luid)));
    MFT_REGISTER_TYPE_INFO output_info = {MFMediaType_Video, use_hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264};
    IMFActivate **activates = nullptr;
    UINT32 count = 0;
    CHECK("MFTEnum2", MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER,
                               MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, nullptr,
                               &output_info, enum_attributes.Get(), &activates, &count));
    std::printf("hardware %s encoders on adapter: %u\n", use_hevc ? "HEVC" : "H.264", count);
    ComPtr<IMFActivate> first;
    for (UINT32 index = 0; index < count; ++index) {
        WCHAR *name = nullptr;
        UINT32 name_length = 0;
        activates[index]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &name_length);
        std::printf("  encoder %u: %s\n", index, Narrow(name).c_str());
        CoTaskMemFree(name);
        if (index == 0) first = activates[index];
        activates[index]->Release();
    }
    CoTaskMemFree(activates);
    std::printf("encoder enumeration done\n");
    if (!first) {
        std::printf("FAIL stage=FindHardwareEncoder none\n");
        std::exit(1);
    }
    return first;
}

static void SetCodecValue(ICodecAPI *codec_api, const GUID &property, const char *name, ULONG value) {
    VARIANT variant;
    VariantInit(&variant);
    variant.vt = VT_UI4;
    variant.ulVal = value;
    HRESULT hr = codec_api->SetValue(&property, &variant);
    std::printf("codecapi %s=%lu hr=0x%08lx\n", name, value, (unsigned long)hr);
}

struct FrameSource {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoProcessorEnumerator> processor_enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> bgra_texture;
    ComPtr<ID3D11RenderTargetView> bgra_view;
    ComPtr<ID3D11VideoProcessorInputView> processor_input;
    UINT width = 0;
    UINT height = 0;

    void Init(UINT frame_width, UINT frame_height, UINT fps) {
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
        CHECK("CreateVideoProcessorEnumerator",
              video_device->CreateVideoProcessorEnumerator(&content, &processor_enumerator));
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
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_desc = {};
        input_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        CHECK("CreateVideoProcessorInputView",
              video_device->CreateVideoProcessorInputView(bgra_texture.Get(), processor_enumerator.Get(),
                                                          &input_desc, &processor_input));
    }

    // Draws frame_index on the GPU (changing background plus a moving bar) and converts it
    // to a new NV12 texture with the D3D11 video processor. No CPU access to pixels.
    ComPtr<ID3D11Texture2D> Render(int frame_index) {
        ComPtr<ID3D11DeviceContext1> context1;
        CHECK("QI ID3D11DeviceContext1", context.As(&context1));
        float phase = (float)frame_index / kFrameCount;
        float background[4] = {phase, 0.25f, 1.0f - phase, 1.0f};
        context->ClearRenderTargetView(bgra_view.Get(), background);
        float bar_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        LONG bar_left = (LONG)((width - 64) * phase);
        D3D11_RECT bar = {bar_left, 0, bar_left + 64, (LONG)height};
        context1->ClearView(bgra_view.Get(), bar_color, &bar, 1);

        D3D11_TEXTURE2D_DESC nv12_desc = {};
        nv12_desc.Width = width;
        nv12_desc.Height = height;
        nv12_desc.MipLevels = 1;
        nv12_desc.ArraySize = 1;
        nv12_desc.Format = DXGI_FORMAT_NV12;
        nv12_desc.SampleDesc.Count = 1;
        nv12_desc.Usage = D3D11_USAGE_DEFAULT;
        nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
        ComPtr<ID3D11Texture2D> nv12_texture;
        HRESULT hr = device->CreateTexture2D(&nv12_desc, nullptr, &nv12_texture);
        if (FAILED(hr)) {
            nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            CHECK("CreateTexture2D(NV12)", device->CreateTexture2D(&nv12_desc, nullptr, &nv12_texture));
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC output_desc = {};
        output_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> processor_output;
        CHECK("CreateVideoProcessorOutputView",
              video_device->CreateVideoProcessorOutputView(nv12_texture.Get(), processor_enumerator.Get(),
                                                           &output_desc, &processor_output));
        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = processor_input.Get();
        CHECK("VideoProcessorBlt",
              video_context->VideoProcessorBlt(processor.Get(), processor_output.Get(), 0, 1, &stream));
        return nv12_texture;
    }
};

// Scans one Annex B access unit and returns the NAL unit types it contains (H.264 or HEVC per use_hevc).
static std::vector<int> NalTypes(const BYTE *data, DWORD length) {
    std::vector<int> types;
    for (DWORD index = 0; index + 3 < length; ++index) {
        if (data[index] == 0 && data[index + 1] == 0 && data[index + 2] == 1) {
            types.push_back(use_hevc ? (data[index + 3] >> 1) & 0x3f : data[index + 3] & 0x1f);
            index += 3;
        }
    }
    return types;
}

// Logs every access violation in any thread and rewrites probe-crash.dmp each time, so the dump
// on disk is the fatal one. AMD's GL driver catches some of its own faults, and it replaces the
// unhandled-exception filter, so a vectored handler is the only reliable hook.
static LONG WINAPI ReportCrash(EXCEPTION_POINTERS *info) {
    static volatile LONG reports = 0;
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        InterlockedIncrement(&reports) > 30)
        return EXCEPTION_CONTINUE_SEARCH;
    void *address = info->ExceptionRecord->ExceptionAddress;
    HMODULE module = nullptr;
    char line[MAX_PATH + 96] = {};
    char module_name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)address, &module))
        GetModuleFileNameA(module, module_name, MAX_PATH);
    int length = wsprintfA(line, "CRASH thread=%lu at %s+0x%lx\r\n", GetCurrentThreadId(), module_name,
                           (unsigned long)((char *)address - (char *)module));
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, length, &written, nullptr);
    HANDLE dump_file = CreateFileA("probe-crash.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (dump_file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION exception_info = {GetCurrentThreadId(), info, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump_file, MiniDumpNormal, &exception_info,
                          nullptr, nullptr);
        CloseHandle(dump_file);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

#include "gl_planes.h"

// Usage: mf_encode_probe.exe [output.h264] [width] [height] [fps] [vp|gl|glkmt|gldx]
// "vp" makes NV12 with the D3D11 video processor (gate D3). The "gl" sources make it from GL planes
// (gate D4.1), shared through GL_EXT_memory_object_win32 with an NT handle (gl) or a KMT handle
// (glkmt), or through WGL_NV_DX_interop2 (gldx).
int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    AddVectoredExceptionHandler(1, ReportCrash);
    const char *output_path = argc > 1 ? argv[1] : "mf-probe.h264";
    UINT width = argc > 2 ? (UINT)atoi(argv[2]) : 1280;
    UINT height = argc > 3 ? (UINT)atoi(argv[3]) : 720;
    UINT fps = argc > 4 ? (UINT)atoi(argv[4]) : 60;
    std::string source_name = argc > 5 ? argv[5] : "vp";
    bool use_gl = source_name != "vp";
    const char *codec_name = std::getenv("GAMER_CODEC");
    use_hevc = codec_name && std::string(codec_name) == "hevc";
    kFrameCount = EnvInt("GAMER_FRAMES", 120);
    kForcedIdrFrame = kFrameCount / 2;
    int max_in_flight = EnvInt("GAMER_MAX_INFLIGHT", 0);
    std::printf("gamer mf_encode_probe %ux%u@%u source=%s codec=%s frames=%d max_in_flight=%d -> %s\n", width,
                height, fps, source_name.c_str(), use_hevc ? "hevc" : "h264", kFrameCount, max_in_flight,
                output_path);

    CHECK("CoInitializeEx", CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    CHECK("MFStartup", MFStartup(MF_VERSION));

    GlPlaneSource gl_source;
    gl_source.interop_mode = source_name == "glkmt" ? "kmt" : source_name == "gldx" ? "dx" : "nt";
    if (use_gl) gl_source.InitGl();
    DXGI_ADAPTER_DESC1 adapter_desc = {};
    ComPtr<IDXGIAdapter1> adapter = use_gl ? gl_source.MatchingAdapter(&adapter_desc) : PickAdapter(&adapter_desc);
    std::printf("chosen adapter: %s luid=%08lx:%08lx\n", Narrow(adapter_desc.Description).c_str(),
                (unsigned long)adapter_desc.AdapterLuid.HighPart, adapter_desc.AdapterLuid.LowPart);

    FrameSource source;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    CHECK("D3D11CreateDevice",
          D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                            D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2,
                            D3D11_SDK_VERSION, &source.device, nullptr, &source.context));
    ComPtr<ID3D10Multithread> multithread;
    CHECK("QI ID3D10Multithread", source.device.As(&multithread));
    multithread->SetMultithreadProtected(TRUE);
    if (use_gl) {
        gl_source.device = source.device;
        gl_source.context = source.context;
        gl_source.Init(width, height);
    } else {
        source.Init(width, height, fps);
    }

    UINT reset_token = 0;
    ComPtr<IMFDXGIDeviceManager> device_manager;
    CHECK("MFCreateDXGIDeviceManager", MFCreateDXGIDeviceManager(&reset_token, &device_manager));
    CHECK("ResetDevice", device_manager->ResetDevice(source.device.Get(), reset_token));

    ComPtr<IMFActivate> activate = FindHardwareEncoder(adapter_desc.AdapterLuid);
    // Diagnostic: AMD's encoder activation crashed with a WGL context current on this thread.
    if (use_gl) std::printf("release GL context for encoder setup: %d\n", wglMakeCurrent(nullptr, nullptr));
    std::printf("ActivateObject...\n");
    ComPtr<IMFTransform> encoder;
    CHECK("ActivateObject", activate->ActivateObject(IID_PPV_ARGS(&encoder)));

    ComPtr<IMFAttributes> encoder_attributes;
    CHECK("GetAttributes", encoder->GetAttributes(&encoder_attributes));
    UINT32 is_async = 0, is_d3d11_aware = 0;
    encoder_attributes->GetUINT32(MF_TRANSFORM_ASYNC, &is_async);
    encoder_attributes->GetUINT32(MF_SA_D3D11_AWARE, &is_d3d11_aware);
    std::printf("encoder async=%u d3d11_aware=%u\n", is_async, is_d3d11_aware);
    if (is_async) CHECK("ASYNC_UNLOCK", encoder_attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
    encoder_attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
    if (!is_d3d11_aware) {
        std::printf("FAIL stage=D3D11_AWARE encoder does not accept D3D11 input\n");
        return 1;
    }
    CHECK("SET_D3D_MANAGER",
          encoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)device_manager.Get()));

    ComPtr<ICodecAPI> codec_api;
    CHECK("QI ICodecAPI", encoder.As(&codec_api));
    SetCodecValue(codec_api.Get(), CODECAPI_AVEncCommonRateControlMode, "RateControlMode(CBR=0)",
                  eAVEncCommonRateControlMode_CBR);
    SetCodecValue(codec_api.Get(), CODECAPI_AVEncCommonMeanBitRate, "MeanBitRate", 10000000);
    SetCodecValue(codec_api.Get(), CODECAPI_AVLowLatencyMode, "LowLatencyMode", 1);
    SetCodecValue(codec_api.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, "BPictureCount", 0);
    SetCodecValue(codec_api.Get(), CODECAPI_AVEncMPVGOPSize, "GOPSize", 100000);

    DWORD input_stream_id = 0, output_stream_id = 0;
    HRESULT ids_hr = encoder->GetStreamIDs(1, &input_stream_id, 1, &output_stream_id);
    if (ids_hr == E_NOTIMPL) input_stream_id = output_stream_id = 0;

    ComPtr<IMFMediaType> output_type;
    CHECK("MFCreateMediaType(out)", MFCreateMediaType(&output_type));
    output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    output_type->SetGUID(MF_MT_SUBTYPE, use_hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264);
    output_type->SetUINT32(MF_MT_AVG_BITRATE, 10000000);
    MFSetAttributeSize(output_type.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(output_type.Get(), MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(output_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    output_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    output_type->SetUINT32(MF_MT_MPEG2_PROFILE,
                           use_hevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_Main);
    CHECK("SetOutputType", encoder->SetOutputType(output_stream_id, output_type.Get(), 0));

    ComPtr<IMFMediaType> input_type;
    for (DWORD type_index = 0;; ++type_index) {
        ComPtr<IMFMediaType> candidate;
        if (FAILED(encoder->GetInputAvailableType(input_stream_id, type_index, &candidate))) break;
        GUID subtype = {};
        candidate->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (subtype == MFVideoFormat_NV12) {
            input_type = candidate;
            break;
        }
    }
    std::printf("input type from enumeration: %s\n", input_type ? "yes" : "no");
    if (!input_type) {
        CHECK("MFCreateMediaType(in)", MFCreateMediaType(&input_type));
        input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        input_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    }
    MFSetAttributeSize(input_type.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(input_type.Get(), MF_MT_FRAME_RATE, fps, 1);
    input_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    CHECK("SetInputType", encoder->SetInputType(input_stream_id, input_type.Get(), 0));

    MFT_OUTPUT_STREAM_INFO output_info = {};
    CHECK("GetOutputStreamInfo", encoder->GetOutputStreamInfo(output_stream_id, &output_info));
    bool encoder_provides_samples =
        (output_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    std::printf("output stream flags=0x%lx size=%lu provides_samples=%d\n", output_info.dwFlags,
                output_info.cbSize, encoder_provides_samples);

    ComPtr<IMFMediaEventGenerator> events;
    CHECK("QI IMFMediaEventGenerator", encoder.As(&events));
    CHECK("BEGIN_STREAMING", encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    CHECK("START_OF_STREAM", encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    if (use_gl) std::printf("make GL context current again: %d\n",
                            wglMakeCurrent(gl_source.device_context, gl_source.gl_context));

    FILE *output_file = nullptr;
    fopen_s(&output_file, output_path, "wb");
    if (!output_file) {
        std::printf("FAIL stage=fopen %s\n", output_path);
        return 1;
    }

    const LONGLONG frame_duration = 10000000LL / fps;
    int frames_submitted = 0, samples_received = 0;
    // Input requests from the encoder that are not answered yet. They are held back while
    // max_in_flight frames are already inside the encoder.
    int pending_input_requests = 0;
    size_t bytes_written = 0;
    bool drain_sent = false, drained = false;
    std::vector<int> idr_samples;
    std::vector<std::chrono::steady_clock::time_point> submit_times(kFrameCount);
    std::vector<double> latencies_ms;
    auto start_time = std::chrono::steady_clock::now();
    auto deadline = start_time + std::chrono::seconds(30 + kFrameCount / 30);

    while (!drained) {
        if (std::chrono::steady_clock::now() > deadline) {
            std::printf("FAIL stage=timeout submitted=%d received=%d\n", frames_submitted, samples_received);
            return 1;
        }
        bool may_submit = max_in_flight <= 0 || frames_submitted - samples_received < max_in_flight;
        if (pending_input_requests > 0 && may_submit) {
            --pending_input_requests;
            if (frames_submitted < kFrameCount) {
                if (frames_submitted == kForcedIdrFrame)
                    SetCodecValue(codec_api.Get(), CODECAPI_AVEncVideoForceKeyFrame, "ForceKeyFrame", 1);
                ComPtr<ID3D11Texture2D> texture =
                    use_gl ? gl_source.Render(frames_submitted) : source.Render(frames_submitted);
                ComPtr<IMFMediaBuffer> buffer;
                CHECK("MFCreateDXGISurfaceBuffer",
                      MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), texture.Get(), 0, FALSE, &buffer));
                ComPtr<IMF2DBuffer> buffer_2d;
                DWORD contiguous_length = 0;
                if (SUCCEEDED(buffer.As(&buffer_2d))) buffer_2d->GetContiguousLength(&contiguous_length);
                buffer->SetCurrentLength(contiguous_length);
                ComPtr<IMFSample> sample;
                CHECK("MFCreateSample", MFCreateSample(&sample));
                sample->AddBuffer(buffer.Get());
                sample->SetSampleTime(frames_submitted * frame_duration);
                sample->SetSampleDuration(frame_duration);
                submit_times[frames_submitted] = std::chrono::steady_clock::now();
                CHECK("ProcessInput", encoder->ProcessInput(input_stream_id, sample.Get(), 0));
                ++frames_submitted;
            } else if (!drain_sent) {
                CHECK("COMMAND_DRAIN", encoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
                drain_sent = true;
            }
            continue;
        }
        ComPtr<IMFMediaEvent> event;
        HRESULT event_hr = events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
        if (event_hr == MF_E_NO_EVENTS_AVAILABLE) {
            Sleep(1);
            continue;
        }
        CHECK("GetEvent", event_hr);
        MediaEventType event_type = MEUnknown;
        event->GetType(&event_type);

        if (event_type == METransformNeedInput) {
            ++pending_input_requests;
        } else if (event_type == METransformHaveOutput) {
            MFT_OUTPUT_DATA_BUFFER output = {};
            output.dwStreamID = output_stream_id;
            ComPtr<IMFSample> own_sample;
            if (!encoder_provides_samples) {
                ComPtr<IMFMediaBuffer> own_buffer;
                CHECK("MFCreateMemoryBuffer", MFCreateMemoryBuffer(output_info.cbSize ? output_info.cbSize : 4 << 20, &own_buffer));
                CHECK("MFCreateSample(out)", MFCreateSample(&own_sample));
                own_sample->AddBuffer(own_buffer.Get());
                output.pSample = own_sample.Get();
            }
            DWORD status = 0;
            HRESULT output_hr = encoder->ProcessOutput(0, 1, &output, &status);
            if (output_hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                std::printf("output stream change; renegotiating\n");
                ComPtr<IMFMediaType> new_type;
                CHECK("GetOutputAvailableType", encoder->GetOutputAvailableType(output_stream_id, 0, &new_type));
                CHECK("SetOutputType(renegotiate)", encoder->SetOutputType(output_stream_id, new_type.Get(), 0));
                if (output.pEvents) output.pEvents->Release();
                continue;
            }
            CHECK("ProcessOutput", output_hr);
            if (output.pSample) {
                ComPtr<IMFMediaBuffer> contiguous;
                CHECK("ConvertToContiguousBuffer", output.pSample->ConvertToContiguousBuffer(&contiguous));
                BYTE *data = nullptr;
                DWORD length = 0;
                CHECK("Lock", contiguous->Lock(&data, nullptr, &length));
                fwrite(data, 1, length, output_file);
                bytes_written += length;
                std::vector<int> types = NalTypes(data, length);
                bool has_idr = false;
                for (int type : types) has_idr |= use_hevc ? (type == 19 || type == 20) : type == 5;
                if (has_idr) idr_samples.push_back(samples_received);
                contiguous->Unlock();
                if (samples_received < frames_submitted)
                    latencies_ms.push_back(std::chrono::duration<double, std::milli>(
                                               std::chrono::steady_clock::now() - submit_times[samples_received])
                                               .count());
                ++samples_received;
                if (!encoder_provides_samples) own_sample.Reset();
                else output.pSample->Release();
            }
            if (output.pEvents) output.pEvents->Release();
        } else if (event_type == METransformDrainComplete) {
            drained = true;
        }
    }
    fclose(output_file);
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();

    encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    activate->ShutdownObject();

    std::printf("submitted=%d samples=%d bytes=%zu seconds=%.3f fps=%.1f\n", frames_submitted, samples_received,
                bytes_written, seconds, frames_submitted / seconds);
    if (!latencies_ms.empty()) {
        std::sort(latencies_ms.begin(), latencies_ms.end());
        std::printf("submit-to-output ms: p50=%.2f p95=%.2f max=%.2f\n", latencies_ms[latencies_ms.size() / 2],
                    latencies_ms[latencies_ms.size() * 95 / 100], latencies_ms.back());
    }
    if (use_gl)
        std::printf("per-frame ms: gl_render_copy_sync=%.3f d3d_plane_draw=%.3f\n",
                    1000 * gl_source.gl_seconds / frames_submitted, 1000 * gl_source.d3d_seconds / frames_submitted);
    std::printf("idr_samples=");
    for (int index : idr_samples) std::printf("%d ", index);
    std::printf("\n");
    bool idr_at_start = !idr_samples.empty() && idr_samples.front() == 0;
    bool forced_idr_seen = false;
    for (int index : idr_samples) forced_idr_seen |= index >= kForcedIdrFrame - 2 && index <= kForcedIdrFrame + 2;
    bool pass = samples_received == kFrameCount && idr_at_start && forced_idr_seen;
    std::printf("%s\n", pass ? "PASS" : "FAIL stage=result");
    MFShutdown();
    return pass ? 0 : 2;
}
