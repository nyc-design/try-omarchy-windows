// Gamer gate D4.1: the encoder's NV12 input comes from two GL plane textures, as in
// virglrenderer's VA-API encode path. GL renders the planes, copies them into D3D11
// textures shared with GL through GL_EXT_memory_object_win32, and D3D11 draws them
// into the planes of an NV12 texture. No pixel ever reaches the CPU.
#pragma once
#include <d3dcompiler.h>
#include <GL/gl.h>

typedef unsigned __int64 GLuint64;
#define GL_TEXTURE_2D_ 0x0DE1
#define GL_R8 0x8229
#define GL_RG8 0x822B
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_NUM_EXTENSIONS 0x821D
#define GL_DEDICATED_MEMORY_OBJECT_EXT 0x9581
#define GL_HANDLE_TYPE_D3D11_IMAGE_EXT 0x958B
#define GL_DEVICE_LUID_EXT 0x9599
#define GL_DEVICE_NODE_MASK_EXT 0x959A

#define GL_FUNCTIONS(X)                                                                                     \
    X(void, glCreateMemoryObjectsEXT, (GLsizei, GLuint *))                                                  \
    X(void, glMemoryObjectParameterivEXT, (GLuint, GLenum, const GLint *))                                  \
    X(void, glImportMemoryWin32HandleEXT, (GLuint, GLuint64, GLenum, void *))                               \
    X(void, glTexStorageMem2DEXT, (GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, GLuint64))            \
    X(void, glGetUnsignedBytevEXT, (GLenum, GLubyte *))                                                     \
    X(GLboolean, glAcquireKeyedMutexWin32EXT, (GLuint, GLuint64, GLuint))                                   \
    X(GLboolean, glReleaseKeyedMutexWin32EXT, (GLuint, GLuint64))                                           \
    X(void, glTexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))                                    \
    X(void, glGenFramebuffers, (GLsizei, GLuint *))                                                         \
    X(void, glBindFramebuffer, (GLenum, GLuint))                                                            \
    X(void, glFramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                                \
    X(GLenum, glCheckFramebufferStatus, (GLenum))                                                           \
    X(void, glCopyImageSubData,                                                                             \
      (GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei,     \
       GLsizei, GLsizei))                                                                                   \
    X(const GLubyte *, glGetStringi, (GLenum, GLuint))                                                      \
    X(HANDLE, wglDXOpenDeviceNV, (void *))                                                                  \
    X(HANDLE, wglDXRegisterObjectNV, (HANDLE, void *, GLuint, GLenum, GLenum))                              \
    X(BOOL, wglDXLockObjectsNV, (HANDLE, GLint, HANDLE *))                                                  \
    X(BOOL, wglDXUnlockObjectsNV, (HANDLE, GLint, HANDLE *))
#define WGL_ACCESS_READ_WRITE_NV 0x0001
#define GL_HANDLE_TYPE_D3D11_IMAGE_KMT_EXT 0x958C

#define DECLARE_GL(ret, name, args) typedef ret(APIENTRY *PFN_##name) args; static PFN_##name name;
GL_FUNCTIONS(DECLARE_GL)
#undef DECLARE_GL

static const char *kFullscreenVs =
    "float4 main(uint id : SV_VertexID) : SV_Position {"
    "  float2 p = float2((id << 1) & 2, id & 2);"
    "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }";
static const char *kCopyYPs =
    "Texture2D<float> plane : register(t0);"
    "float main(float4 pos : SV_Position) : SV_Target { return plane.Load(int3(pos.xy, 0)); }";
static const char *kCopyUvPs =
    "Texture2D<float2> plane : register(t0);"
    "float2 main(float4 pos : SV_Position) : SV_Target { return plane.Load(int3(pos.xy, 0)); }";

struct SharedPlane {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<IDXGIKeyedMutex> keyed_mutex;
    GLuint memory_object = 0;
    GLuint gl_texture = 0;
    GLuint gl_source = 0;    // stands in for vrend's plane texture
    GLuint gl_framebuffer = 0;
    HANDLE dx_object = nullptr;
    UINT width = 0, height = 0;
};

struct GlPlaneSource {
    HWND window = nullptr;
    HDC device_context = nullptr;
    HGLRC gl_context = nullptr;
    bool has_keyed_mutex = false;
    std::string interop_mode = "nt";
    HANDLE dx_interop_device = nullptr;
    LUID gl_luid = {};
    bool has_luid = false;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vertex_shader;
    ComPtr<ID3D11PixelShader> copy_y_shader, copy_uv_shader;
    SharedPlane luma, chroma;
    UINT width = 0, height = 0;
    double gl_seconds = 0, d3d_seconds = 0;

    static bool HasExtension(const char *name) {
        if (!glGetStringi) return false;
        GLint count = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &count);
        for (GLint index = 0; index < count; ++index)
            if (std::strcmp((const char *)glGetStringi(GL_EXTENSIONS, index), name) == 0) return true;
        return false;
    }

    // Creates a hidden window with a WGL context and reports its adapter LUID and interop extensions.
    void InitGl() {
        WNDCLASSA window_class = {};
        window_class.lpfnWndProc = DefWindowProcA;
        window_class.hInstance = GetModuleHandleA(nullptr);
        window_class.lpszClassName = "gamer_gl_probe";
        RegisterClassA(&window_class);
        window = CreateWindowA("gamer_gl_probe", "gamer_gl_probe", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr,
                               nullptr, window_class.hInstance, nullptr);
        device_context = GetDC(window);
        PIXELFORMATDESCRIPTOR format = {sizeof(format), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                        PFD_TYPE_RGBA, 32};
        SetPixelFormat(device_context, ChoosePixelFormat(device_context, &format), &format);
        gl_context = wglCreateContext(device_context);
        if (!gl_context || !wglMakeCurrent(device_context, gl_context)) {
            std::printf("FAIL stage=wglCreateContext err=%lu\n", GetLastError());
            std::exit(1);
        }
#define LOAD_GL(ret, name, args)                                    \
    name = (PFN_##name)wglGetProcAddress(#name);                    \
    if (!name) std::printf("  missing GL function %s\n", #name);
        GL_FUNCTIONS(LOAD_GL)
#undef LOAD_GL
        std::printf("GL vendor=%s renderer=%s version=%s\n", (const char *)glGetString(GL_VENDOR),
                    (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
        const char *names[] = {"GL_EXT_memory_object", "GL_EXT_memory_object_win32", "GL_EXT_win32_keyed_mutex",
                               "GL_EXT_semaphore", "GL_EXT_semaphore_win32", "GL_ARB_copy_image"};
        for (const char *name : names) std::printf("  %s=%d\n", name, HasExtension(name));
        typedef const char *(WINAPI * PFN_wglGetExtensionsStringARB)(HDC);
        auto get_wgl_extensions = (PFN_wglGetExtensionsStringARB)wglGetProcAddress("wglGetExtensionsStringARB");
        const char *wgl_extensions = get_wgl_extensions ? get_wgl_extensions(device_context) : "";
        std::printf("  WGL_NV_DX_interop2=%d\n", std::strstr(wgl_extensions, "WGL_NV_DX_interop2") != nullptr);
        bool memory_object_ready = HasExtension("GL_EXT_memory_object_win32") && glImportMemoryWin32HandleEXT &&
                                   glTexStorageMem2DEXT && glCreateMemoryObjectsEXT;
        bool dx_interop_ready = wglDXOpenDeviceNV && wglDXRegisterObjectNV && wglDXLockObjectsNV;
        if ((interop_mode == "dx" ? !dx_interop_ready : !memory_object_ready) || !glCopyImageSubData ||
            !glTexStorage2D || !glGenFramebuffers) {
            std::printf("FAIL stage=gl_extensions interop=%s missing\n", interop_mode.c_str());
            std::exit(1);
        }
        has_keyed_mutex = HasExtension("GL_EXT_win32_keyed_mutex") && glAcquireKeyedMutexWin32EXT;
        if (glGetUnsignedBytevEXT) {
            GLubyte luid_bytes[8] = {};
            glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT, luid_bytes);
            std::memcpy(&gl_luid, luid_bytes, sizeof(gl_luid));
            has_luid = glGetError() == GL_NO_ERROR;
            std::printf("GL device LUID=%08lx:%08lx valid=%d\n", (unsigned long)gl_luid.HighPart, gl_luid.LowPart,
                        has_luid);
        }
        std::printf("sync=%s\n", has_keyed_mutex ? "keyed_mutex" : "glFinish");
    }

    // Returns the DXGI adapter whose LUID equals the GL context's, or the default pick if GL has no LUID.
    ComPtr<IDXGIAdapter1> MatchingAdapter(DXGI_ADAPTER_DESC1 *chosen_desc) {
        if (!has_luid) return PickAdapter(chosen_desc);
        ComPtr<IDXGIFactory1> factory;
        CHECK("CreateDXGIFactory1", CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            adapter->GetDesc1(chosen_desc);
            if (chosen_desc->AdapterLuid.LowPart == gl_luid.LowPart &&
                chosen_desc->AdapterLuid.HighPart == gl_luid.HighPart)
                return adapter;
        }
        std::printf("FAIL stage=MatchingAdapter no DXGI adapter has the GL LUID\n");
        std::exit(1);
    }

    static ComPtr<ID3DBlob> Compile(const char *source, const char *target) {
        ComPtr<ID3DBlob> code, errors;
        HRESULT hr = D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", target, 0, 0, &code,
                                &errors);
        if (FAILED(hr)) {
            std::printf("FAIL stage=D3DCompile %s\n", errors ? (const char *)errors->GetBufferPointer() : "");
            std::exit(1);
        }
        return code;
    }

    void InitPlane(SharedPlane &plane, UINT plane_width, UINT plane_height, DXGI_FORMAT format, GLenum gl_format,
                   UINT bytes_per_pixel) {
        plane.width = plane_width;
        plane.height = plane_height;
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = plane_width;
        desc.Height = plane_height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        // "nt" and "kmt" share the texture for GL_EXT_memory_object_win32; "dx" uses WGL_NV_DX_interop2,
        // which registers an ordinary D3D11 texture.
        if (interop_mode == "nt")
            desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
        else if (interop_mode == "kmt")
            desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        CHECK("CreateTexture2D(shared plane)", device->CreateTexture2D(&desc, nullptr, &plane.texture));
        CHECK("CreateShaderResourceView", device->CreateShaderResourceView(plane.texture.Get(), nullptr, &plane.view));
        glGenTextures(1, &plane.gl_texture);
        if (interop_mode == "dx") {
            plane.dx_object = wglDXRegisterObjectNV(dx_interop_device, plane.texture.Get(), plane.gl_texture,
                                                    GL_TEXTURE_2D, WGL_ACCESS_READ_WRITE_NV);
            std::printf("wglDXRegisterObjectNV plane %ux%u -> %p err=%lu\n", plane_width, plane_height,
                        plane.dx_object, plane.dx_object ? 0 : GetLastError());
            if (!plane.dx_object) {
                std::printf("FAIL stage=wglDXRegisterObjectNV\n");
                std::exit(1);
            }
        } else {
            HANDLE shared_handle = nullptr;
            GLenum handle_type = GL_HANDLE_TYPE_D3D11_IMAGE_EXT;
            if (interop_mode == "nt") {
                ComPtr<IDXGIResource1> resource;
                CHECK("QI IDXGIResource1", plane.texture.As(&resource));
                CHECK("CreateSharedHandle",
                      resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                   nullptr, &shared_handle));
            } else {
                ComPtr<IDXGIResource> resource;
                CHECK("QI IDXGIResource", plane.texture.As(&resource));
                CHECK("GetSharedHandle", resource->GetSharedHandle(&shared_handle));
                handle_type = GL_HANDLE_TYPE_D3D11_IMAGE_KMT_EXT;
            }
            glCreateMemoryObjectsEXT(1, &plane.memory_object);
            GLint dedicated = GL_TRUE;
            glMemoryObjectParameterivEXT(plane.memory_object, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
            glImportMemoryWin32HandleEXT(plane.memory_object, (GLuint64)plane_width * plane_height * bytes_per_pixel,
                                         handle_type, shared_handle);
            glBindTexture(GL_TEXTURE_2D, plane.gl_texture);
            glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, gl_format, plane_width, plane_height, plane.memory_object, 0);
            GLenum import_error = glGetError();
            std::printf("import plane %ux%u gl_error=0x%x\n", plane_width, plane_height, import_error);
            if (import_error != GL_NO_ERROR) {
                std::printf("FAIL stage=glTexStorageMem2DEXT\n");
                std::exit(1);
            }
            if (interop_mode == "nt") CloseHandle(shared_handle);
        }

        glGenTextures(1, &plane.gl_source);
        glBindTexture(GL_TEXTURE_2D, plane.gl_source);
        glTexStorage2D(GL_TEXTURE_2D, 1, gl_format, plane_width, plane_height);
        glGenFramebuffers(1, &plane.gl_framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, plane.gl_framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, plane.gl_source, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            std::printf("FAIL stage=framebuffer\n");
            std::exit(1);
        }
    }

    void Init(UINT frame_width, UINT frame_height) {
        if (interop_mode == "dx") {
            dx_interop_device = wglDXOpenDeviceNV(device.Get());
            std::printf("wglDXOpenDeviceNV -> %p err=%lu\n", dx_interop_device,
                        dx_interop_device ? 0 : GetLastError());
            if (!dx_interop_device) {
                std::printf("FAIL stage=wglDXOpenDeviceNV\n");
                std::exit(1);
            }
        }
        width = frame_width;
        height = frame_height;
        auto vs = Compile(kFullscreenVs, "vs_5_0");
        auto ps_y = Compile(kCopyYPs, "ps_5_0");
        auto ps_uv = Compile(kCopyUvPs, "ps_5_0");
        CHECK("CreateVertexShader", device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr,
                                                               &vertex_shader));
        CHECK("CreatePixelShader(Y)", device->CreatePixelShader(ps_y->GetBufferPointer(), ps_y->GetBufferSize(),
                                                                nullptr, &copy_y_shader));
        CHECK("CreatePixelShader(UV)", device->CreatePixelShader(ps_uv->GetBufferPointer(), ps_uv->GetBufferSize(),
                                                                 nullptr, &copy_uv_shader));
        InitPlane(luma, width, height, DXGI_FORMAT_R8_UNORM, GL_R8, 1);
        InitPlane(chroma, width / 2, height / 2, DXGI_FORMAT_R8G8_UNORM, GL_RG8, 2);
    }

    static void ClearRect(GLint x, GLint y, GLsizei w, GLsizei h, float r, float g) {
        glScissor(x, y, w, h);
        glClearColor(r, g, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    // Test pattern, in texel rows (row 0 is the first row of the picture):
    // luma background 16 + frame, a 64-wide luma 235 bar at x = 8 * frame, a luma 128 marker in
    // rows 0-31 of the left quarter; chroma U=200 V=60 on the left half, U=60 V=200 on the right.
    void RenderGlPlanes(int frame_index) {
        glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, luma.gl_framebuffer);
        glViewport(0, 0, width, height);
        ClearRect(0, 0, width, height, (16 + frame_index) / 255.0f, 0);
        ClearRect(0, 0, width / 4, 32, 128 / 255.0f, 0);
        ClearRect(8 * frame_index, 0, 64, height, 235 / 255.0f, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, chroma.gl_framebuffer);
        glViewport(0, 0, width / 2, height / 2);
        ClearRect(0, 0, width / 4, height / 2, 200 / 255.0f, 60 / 255.0f);
        ClearRect(width / 4, 0, width / 4, height / 2, 60 / 255.0f, 200 / 255.0f);
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    void DrawPlane(SharedPlane &plane, ID3D11Texture2D *nv12_texture, DXGI_FORMAT view_format,
                   ID3D11PixelShader *pixel_shader) {
        D3D11_RENDER_TARGET_VIEW_DESC view_desc = {};
        view_desc.Format = view_format;
        view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11RenderTargetView> target;
        CHECK("CreateRenderTargetView(NV12 plane)",
              device->CreateRenderTargetView(nv12_texture, &view_desc, &target));
        D3D11_VIEWPORT viewport = {0, 0, (float)plane.width, (float)plane.height, 0, 1};
        context->RSSetViewports(1, &viewport);
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        context->PSSetShader(pixel_shader, nullptr, 0);
        context->PSSetShaderResources(0, 1, plane.view.GetAddressOf());
        context->Draw(3, 0);
        ID3D11ShaderResourceView *no_view = nullptr;
        context->PSSetShaderResources(0, 1, &no_view);
    }

    ComPtr<ID3D11Texture2D> Render(int frame_index) {
        auto gl_start = std::chrono::steady_clock::now();
        RenderGlPlanes(frame_index);
        HANDLE dx_objects[2] = {luma.dx_object, chroma.dx_object};
        if (interop_mode == "dx" && !wglDXLockObjectsNV(dx_interop_device, 2, dx_objects)) {
            std::printf("FAIL stage=wglDXLockObjectsNV frame=%d err=%lu\n", frame_index, GetLastError());
            std::exit(1);
        }
        if (has_keyed_mutex) {
            if (!glAcquireKeyedMutexWin32EXT(luma.memory_object, 0, 1000) ||
                !glAcquireKeyedMutexWin32EXT(chroma.memory_object, 0, 1000)) {
                std::printf("FAIL stage=glAcquireKeyedMutex frame=%d\n", frame_index);
                std::exit(1);
            }
        }
        for (SharedPlane *plane : {&luma, &chroma})
            glCopyImageSubData(plane->gl_source, GL_TEXTURE_2D, 0, 0, 0, 0, plane->gl_texture, GL_TEXTURE_2D, 0, 0,
                               0, 0, plane->width, plane->height, 1);
        if (interop_mode == "dx") {
            if (!wglDXUnlockObjectsNV(dx_interop_device, 2, dx_objects)) {
                std::printf("FAIL stage=wglDXUnlockObjectsNV frame=%d err=%lu\n", frame_index, GetLastError());
                std::exit(1);
            }
        } else if (has_keyed_mutex) {
            glReleaseKeyedMutexWin32EXT(luma.memory_object, 1);
            glReleaseKeyedMutexWin32EXT(chroma.memory_object, 1);
            glFlush();
        } else {
            glFinish();
        }
        GLenum gl_error = glGetError();
        if (gl_error != GL_NO_ERROR) {
            std::printf("FAIL stage=gl_copy frame=%d gl_error=0x%x\n", frame_index, gl_error);
            std::exit(1);
        }
        auto d3d_start = std::chrono::steady_clock::now();

        D3D11_TEXTURE2D_DESC nv12_desc = {};
        nv12_desc.Width = width;
        nv12_desc.Height = height;
        nv12_desc.MipLevels = 1;
        nv12_desc.ArraySize = 1;
        nv12_desc.Format = DXGI_FORMAT_NV12;
        nv12_desc.SampleDesc.Count = 1;
        nv12_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> nv12_texture;
        CHECK("CreateTexture2D(NV12)", device->CreateTexture2D(&nv12_desc, nullptr, &nv12_texture));
        if (has_keyed_mutex) {
            CHECK("AcquireSync(Y)", luma.keyed_mutex->AcquireSync(1, 1000));
            CHECK("AcquireSync(UV)", chroma.keyed_mutex->AcquireSync(1, 1000));
        }
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetInputLayout(nullptr);
        context->VSSetShader(vertex_shader.Get(), nullptr, 0);
        DrawPlane(luma, nv12_texture.Get(), DXGI_FORMAT_R8_UNORM, copy_y_shader.Get());
        DrawPlane(chroma, nv12_texture.Get(), DXGI_FORMAT_R8G8_UNORM, copy_uv_shader.Get());
        ID3D11RenderTargetView *no_target = nullptr;
        context->OMSetRenderTargets(1, &no_target, nullptr);
        if (has_keyed_mutex) {
            luma.keyed_mutex->ReleaseSync(0);
            chroma.keyed_mutex->ReleaseSync(0);
        } else {
            // Without keyed mutexes, wait until D3D11 has read the shared planes before GL reuses them.
            D3D11_QUERY_DESC query_desc = {D3D11_QUERY_EVENT, 0};
            ComPtr<ID3D11Query> done_query;
            CHECK("CreateQuery", device->CreateQuery(&query_desc, &done_query));
            context->End(done_query.Get());
            BOOL done = FALSE;
            while (context->GetData(done_query.Get(), &done, sizeof(done), 0) != S_OK) Sleep(0);
        }
        auto end = std::chrono::steady_clock::now();
        gl_seconds += std::chrono::duration<double>(d3d_start - gl_start).count();
        d3d_seconds += std::chrono::duration<double>(end - d3d_start).count();
        return nv12_texture;
    }
};
