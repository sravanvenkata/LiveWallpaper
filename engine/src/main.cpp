#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <string>
#include <filesystem>
#include <memory>
#include <utility>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/error.h>
}

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

// Desktop integration: preserve the Progman/WorkerW approach that was tested.
BOOL CALLBACK FindWorkerW(HWND hwnd, LPARAM lParam)
{
    HWND icons = FindWindowExW(
        hwnd, nullptr, L"SHELLDLL_DefView", nullptr
    );

    if (icons)
    {
        HWND worker = FindWindowExW(
            nullptr, hwnd, L"WorkerW", nullptr
        );

        if (worker)
        {
            *reinterpret_cast<HWND*>(lParam) = worker;
            return FALSE;
        }
    }

    return TRUE;
}

HWND GetWallpaperHost()
{
    HWND progman = FindWindowW(L"Progman", nullptr);

    if (!progman)
        return nullptr;

    DWORD_PTR result = 0;

    SendMessageTimeoutW(
        progman, 0x052C, 0xD, 1,
        SMTO_ABORTIFHUNG, 1000, &result
    );

    SendMessageTimeoutW(
        progman, 0x052C, 0, 0,
        SMTO_ABORTIFHUNG, 1000, &result
    );

    HWND icons = FindWindowExW(
        progman, nullptr, L"SHELLDLL_DefView", nullptr
    );

    // Newer Windows layout
    if (icons)
        return progman;

    // Older Windows layout
    HWND worker = nullptr;
    EnumWindows(FindWorkerW, reinterpret_cast<LPARAM>(&worker));

    return worker;
}

// The wallpaper is independent of the hidden tray controller.
LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

struct WindowOwner
{
    HWND handle = nullptr;
    ~WindowOwner() { if (IsWindow(handle)) DestroyWindow(handle); }
};

struct HardwareOwner
{
    AVBufferRef* ref = nullptr;
    ~HardwareOwner() { av_buffer_unref(&ref); }
};

AVBufferRef* CreateIntelDevice()
{
    ComPtr<IDXGIFactory1> factory;

    if (FAILED(CreateDXGIFactory1(
        IID_PPV_ARGS(factory.GetAddressOf()))))
        return nullptr;

    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc = {};

    for (UINT i = 0;
        factory->EnumAdapters1(
            i, adapter.ReleaseAndGetAddressOf()) == S_OK;
        i++)
    {
        if (FAILED(adapter->GetDesc1(&desc)) ||
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            continue;

        if (desc.VendorId != 0x8086 ||
            std::wstring(desc.Description).find(L"UHD")
            == std::wstring::npos)
            continue;

        ComPtr<ID3D11Device> device;

        HRESULT hr = D3D11CreateDevice(
            adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr, 0,
            D3D11_SDK_VERSION,
            device.GetAddressOf(),
            nullptr, nullptr
        );

        if (FAILED(hr))
            return nullptr;

        AVBufferRef* hwDevice =
            av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);

        if (!hwDevice)
            return nullptr;

        auto* ctx =
            reinterpret_cast<AVHWDeviceContext*>(hwDevice->data);

        auto* d3dCtx =
            static_cast<AVD3D11VADeviceContext*>(ctx->hwctx);

        d3dCtx->device = device.Detach();

        if (av_hwdevice_ctx_init(hwDevice) < 0)
        {
            av_buffer_unref(&hwDevice);
            return nullptr;
        }

        return hwDevice;
    }

    return nullptr;
}

AVPixelFormat GetHardwareFormat(
    AVCodecContext* ctx,
    const AVPixelFormat* formats)
{
    for (auto p = formats; *p != AV_PIX_FMT_NONE; p++)
    {
        if (*p == AV_PIX_FMT_D3D11)
            return *p;
    }

    return AV_PIX_FMT_NONE;
}

struct DecoderResources
{
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    ~DecoderResources()
    {
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&format);
    }
};

// Persistent decoder. No software decoding fallback.
class VideoDecoder
{
    DecoderResources r;
    int videoIndex = -1;
    AVRational frameRate{ 30, 1 };
    int lastError = 0;
    bool looped = false;

    bool Check(int result)
    {
        if (result >= 0) return true;
        lastError = result;
        return false;
    }

public:
    bool Open(const char* path, AVBufferRef* hwDevice)
    {
        if (!r.packet || !r.frame)
            return Check(AVERROR(ENOMEM));

        if (!Check(avformat_open_input(&r.format, path, nullptr, nullptr)) ||
            !Check(avformat_find_stream_info(r.format, nullptr)))
            return false;

        const AVCodec* decoder = nullptr;
        videoIndex = av_find_best_stream(r.format, AVMEDIA_TYPE_VIDEO,
            -1, -1, &decoder, 0);
        if (!Check(videoIndex)) return false;

        r.codec = avcodec_alloc_context3(decoder);
        if (!r.codec) return Check(AVERROR(ENOMEM));

        AVStream* stream = r.format->streams[videoIndex];
        if (!Check(avcodec_parameters_to_context(r.codec, stream->codecpar)))
            return false;

        r.codec->hw_device_ctx = av_buffer_ref(hwDevice);
        r.codec->get_format = GetHardwareFormat;
        if (!r.codec->hw_device_ctx) return Check(AVERROR(ENOMEM));

        if (!Check(avcodec_open2(r.codec, decoder, nullptr))) return false;

        AVRational rate = av_guess_frame_rate(r.format, stream, nullptr);
        double fps = rate.den > 0 ? av_q2d(rate) : 0;
        if (fps >= 1 && fps <= 240) frameRate = rate;
        return true;
    }

    AVFrame* NextFrame()
    {
        looped = false;
        while (true)
        {
            int result = avcodec_receive_frame(r.codec, r.frame);
            if (result >= 0)
            {
                if (r.frame->format == AV_PIX_FMT_D3D11) return r.frame;
                lastError = AVERROR(EINVAL);
                return nullptr;
            }

            if (result == AVERROR_EOF)
            {
                if (looped) { lastError = result; return nullptr; }

                int64_t start = r.format->streams[videoIndex]->start_time;
                if (start == AV_NOPTS_VALUE) start = 0;

                if (!Check(av_seek_frame(r.format, videoIndex, start,
                    AVSEEK_FLAG_BACKWARD))) return nullptr;
                avcodec_flush_buffers(r.codec);
                looped = true;
                continue;
            }

            if (result != AVERROR(EAGAIN))
            {
                lastError = result;
                return nullptr;
            }

            result = av_read_frame(r.format, r.packet);
            if (result == AVERROR_EOF)
            {
                if (!Check(avcodec_send_packet(r.codec, nullptr))) return nullptr;
                continue;
            }
            if (!Check(result)) return nullptr;

            if (r.packet->stream_index == videoIndex)
            {
                result = avcodec_send_packet(r.codec, r.packet);
                av_packet_unref(r.packet);
                if (!Check(result)) return nullptr;
            }
            else
            {
                av_packet_unref(r.packet);
            }
        }
    }

    AVRational FrameRate() const { return frameRate; }
    double NominalSeconds() const { return 1.0 / av_q2d(frameRate); }

    // PTS is in stream time-base units, not milliseconds.
    double FrameDelay(int64_t previous, int64_t current) const
    {
        if (!looped && previous != AV_NOPTS_VALUE &&
            current != AV_NOPTS_VALUE && current > previous)
        {
            double delta = (static_cast<double>(current) -
                static_cast<double>(previous)) *
                av_q2d(r.format->streams[videoIndex]->time_base);
            if (std::isfinite(delta) && delta > 0) return delta;
        }
        return NominalSeconds();
    }

    std::string Error() const
    {
        char message[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(lastError, message, sizeof(message));
        return message;
    }
};

ComPtr<IDXGISwapChain1> CreateRenderer(
    HWND hwnd, AVBufferRef* hwDevice)
{
    auto* hwCtx =
        reinterpret_cast<AVHWDeviceContext*>(hwDevice->data);

    auto* d3dCtx =
        static_cast<AVD3D11VADeviceContext*>(hwCtx->hwctx);

    ID3D11Device* device = d3dCtx->device;

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;

    if (FAILED(device->QueryInterface(
        IID_PPV_ARGS(dxgiDevice.GetAddressOf()))))
        return {};

    if (FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf())))
        return {};

    if (FAILED(adapter->GetParent(
        IID_PPV_ARGS(factory.GetAddressOf()))))
        return {};

    DXGI_SWAP_CHAIN_DESC1 desc = {};

    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    ComPtr<IDXGISwapChain1> swapChain;

    if (FAILED(factory->CreateSwapChainForHwnd(
        device, hwnd, &desc, nullptr, nullptr,
        swapChain.GetAddressOf())))
        return {};

    return swapChain;
}

// GPU objects below persist across frames. Input views are cached by
// the decoder's texture array and slice, rather than by AVFrame pointer.
class VideoRenderer
{
    AVD3D11VADeviceContext* d3d;
    IDXGISwapChain1* swapChain;
    AVRational rate;

    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> outputTexture;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;

    ComPtr<ID3D11Texture2D> inputTexture;
    std::vector<ComPtr<ID3D11VideoProcessorInputView>> inputViews;

    int inputWidth = 0;
    int inputHeight = 0;
    DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN;
    UINT outputWidth = 0;
    UINT outputHeight = 0;
    DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;

    HRESULT Prepare(const AVFrame* frame,
        const D3D11_TEXTURE2D_DESC& inputDesc,
        D3D11_TEXTURE2D_DESC outDesc)
    {
        // Recreate only if a new video format or output size requires it.
        if (processor && inputWidth == frame->width &&
            inputHeight == frame->height && inputFormat == inputDesc.Format &&
            outputWidth == outDesc.Width && outputHeight == outDesc.Height &&
            outputFormat == outDesc.Format)
            return S_OK;

        inputViews.clear();
        inputTexture.Reset();
        outputView.Reset();
        outputTexture.Reset();
        processor.Reset();
        enumerator.Reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = frame->width;
        content.InputHeight = frame->height;
        content.InputFrameRate = {
            static_cast<UINT>(rate.num), static_cast<UINT>(rate.den)
        };
        content.OutputWidth = outDesc.Width;
        content.OutputHeight = outDesc.Height;
        content.OutputFrameRate = content.InputFrameRate;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = d3d->video_device->CreateVideoProcessorEnumerator(
            &content, enumerator.GetAddressOf());
        if (FAILED(hr)) return hr;

        hr = d3d->video_device->CreateVideoProcessor(
            enumerator.Get(), 0, processor.GetAddressOf());
        if (FAILED(hr)) return hr;

        // Keep the intermediate output entirely in GPU memory.
        outDesc.Usage = D3D11_USAGE_DEFAULT;
        outDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
        outDesc.CPUAccessFlags = 0;
        outDesc.MiscFlags = 0;
        hr = d3d->device->CreateTexture2D(
            &outDesc, nullptr, outputTexture.GetAddressOf());
        if (FAILED(hr)) return hr;

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        hr = d3d->video_device->CreateVideoProcessorOutputView(
            outputTexture.Get(), enumerator.Get(),
            &viewDesc, outputView.GetAddressOf());
        if (FAILED(hr)) return hr;

        RECT src{ 0, 0, frame->width, frame->height };
        RECT dst{ 0, 0, static_cast<LONG>(outDesc.Width),
                        static_cast<LONG>(outDesc.Height) };
        d3d->video_context->VideoProcessorSetStreamFrameFormat(
            processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        d3d->video_context->VideoProcessorSetStreamSourceRect(
            processor.Get(), 0, TRUE, &src);
        d3d->video_context->VideoProcessorSetStreamDestRect(
            processor.Get(), 0, TRUE, &dst);
        d3d->video_context->VideoProcessorSetOutputTargetRect(
            processor.Get(), TRUE, &dst);

        inputWidth = frame->width;
        inputHeight = frame->height;
        inputFormat = inputDesc.Format;
        outputWidth = outDesc.Width;
        outputHeight = outDesc.Height;
        outputFormat = outDesc.Format;
        return S_OK;
    }

public:
    VideoRenderer(AVBufferRef* hwDevice, IDXGISwapChain1* chain, AVRational fps)
        : swapChain(chain), rate(fps)
    {
        auto* hw = reinterpret_cast<AVHWDeviceContext*>(hwDevice->data);
        d3d = static_cast<AVD3D11VADeviceContext*>(hw->hwctx);
    }

    HRESULT Render(const AVFrame* frame)
    {
        if (!frame || frame->format != AV_PIX_FMT_D3D11 || !frame->data[0])
            return E_INVALIDARG;

        auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        const auto slice = static_cast<UINT>(
            reinterpret_cast<std::uintptr_t>(frame->data[1]));

        D3D11_TEXTURE2D_DESC inputDesc{};
        texture->GetDesc(&inputDesc);
        if (slice >= inputDesc.ArraySize) return E_INVALIDARG;

        // Obtain the current back buffer for the flip-model swap chain.
        ComPtr<ID3D11Texture2D> backBuffer;
        HRESULT hr = swapChain->GetBuffer(
            0, IID_PPV_ARGS(backBuffer.GetAddressOf()));
        if (FAILED(hr)) return hr;

        D3D11_TEXTURE2D_DESC outDesc{};
        backBuffer->GetDesc(&outDesc);
        hr = Prepare(frame, inputDesc, outDesc);
        if (FAILED(hr)) return hr;

        if (inputTexture.Get() != texture)
        {
            inputViews.clear();
            inputTexture = texture;
            inputViews.resize(inputDesc.ArraySize);
        }

        auto& view = inputViews[slice];
        if (!view)
        {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
            desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            desc.Texture2D.ArraySlice = slice;
            hr = d3d->video_device->CreateVideoProcessorInputView(
                texture, enumerator.Get(), &desc, view.GetAddressOf());
            if (FAILED(hr)) return hr;
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = view.Get();

        hr = d3d->video_context->VideoProcessorBlt(
            processor.Get(), outputView.Get(), 0, 1, &stream);
        if (FAILED(hr)) return hr;

        d3d->device_context->CopyResource(backBuffer.Get(), outputTexture.Get());
        return swapChain->Present(1, 0);
    }
};

bool AttachWallpaper(HWND hwnd)
{
    HWND host = GetWallpaperHost();
    if (!host) return false;

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    SetLastError(0);
    if (!SetWindowLongPtrW(hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_CHILD)
        && GetLastError() != 0) return false;

    SetLastError(0);
    if (!SetParent(hwnd, host) && GetLastError() != 0) return false;

    HMONITOR monitor = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return false;

    RECT rect = info.rcMonitor;
    MapWindowPoints(nullptr, host, reinterpret_cast<POINT*>(&rect), 2);

    if (!SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)) return false;

    HWND icons = FindWindowExW(host, nullptr, L"SHELLDLL_DefView", nullptr);
    return SetWindowPos(hwnd, icons ? icons : HWND_TOP,
        rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
        SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED) != FALSE;
}

// The notification icon belongs to a hidden, independent top-level window.
// Windows decides whether it appears directly in the tray or in its overflow.
constexpr UINT TrayMessage = WM_APP + 1;
constexpr UINT TrayIconId = 1;
constexpr UINT ChooseId = 101;
constexpr UINT PauseId = 102;
constexpr UINT ResumeId = 103;
constexpr UINT ExitId = 104;

struct TrayState
{
    HWND hwnd = nullptr;
    UINT taskbarCreated = 0;
    bool iconAdded = false;
    bool version4 = false;
    bool loaded = false;
    bool paused = false;
    bool chooseRequested = false;
    bool resetClock = false;
    bool quit = false;
};

NOTIFYICONDATAW IconData(const TrayState& tray)
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = tray.hwnd;
    data.uID = TrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = TrayMessage;
    data.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    const wchar_t* tip = !tray.loaded ? L"LiveWallpaper - choose a video"
        : tray.paused ? L"LiveWallpaper - paused" : L"LiveWallpaper - playing";
    lstrcpynW(data.szTip, tip, ARRAYSIZE(data.szTip));
    return data;
}

bool AddTrayIcon(TrayState& tray)
{
    auto data = IconData(tray);
    tray.iconAdded = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
    if (!tray.iconAdded) return false;

    data.uVersion = NOTIFYICON_VERSION_4;
    tray.version4 = Shell_NotifyIconW(NIM_SETVERSION, &data) != FALSE;
    return true;
}

void UpdateTrayIcon(TrayState& tray)
{
    if (!tray.iconAdded) return;
    auto data = IconData(tray);
    data.uFlags = NIF_TIP | NIF_SHOWTIP;
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void RemoveTrayIcon(TrayState& tray)
{
    if (!tray.iconAdded) return;
    auto data = IconData(tray);
    Shell_NotifyIconW(NIM_DELETE, &data);
    tray.iconAdded = false;
}

void ShowTrayMenu(TrayState& tray)
{
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, ChooseId, L"Choose video...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (tray.loaded && !tray.paused ? MF_ENABLED : MF_GRAYED),
        PauseId, L"Pause wallpaper");
    AppendMenuW(menu, MF_STRING | (tray.loaded && tray.paused ? MF_ENABLED : MF_GRAYED),
        ResumeId, L"Resume wallpaper");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ExitId, L"Exit");

    POINT cursor{};
    GetCursorPos(&cursor);
    SetForegroundWindow(tray.hwnd);

    UINT command = TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
        cursor.x, cursor.y, 0, tray.hwnd, nullptr);
    DestroyMenu(menu);
    PostMessageW(tray.hwnd, WM_NULL, 0, 0);

    // The popup can block playback briefly. Re-anchor timing afterwards.
    tray.resetClock = true;
    if (command == ChooseId)
        tray.chooseRequested = true;
    else if (command == PauseId && tray.loaded)
        tray.paused = true;
    else if (command == ResumeId && tray.loaded)
        tray.paused = false;
    else if (command == ExitId)
        tray.quit = true;

    UpdateTrayIcon(tray);
}

LRESULT CALLBACK TrayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        auto* tray = static_cast<TrayState*>(create->lpCreateParams);
        tray->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(tray));
    }

    auto* tray = reinterpret_cast<TrayState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!tray) return DefWindowProcW(hwnd, msg, wParam, lParam);

    if (tray->taskbarCreated && msg == tray->taskbarCreated)
    {
        // Explorer recreates its notification area after restarting.
        tray->iconAdded = false;
        AddTrayIcon(*tray);
        return 0;
    }

    if (msg == TrayMessage)
    {
        UINT event = tray->version4 ? LOWORD(lParam) : static_cast<UINT>(lParam);
        if (tray->version4)
        {
            if (event == WM_CONTEXTMENU || event == NIN_SELECT || event == NIN_KEYSELECT)
                ShowTrayMenu(*tray);
        }
        else if (event == WM_RBUTTONUP || event == WM_LBUTTONUP)
        {
            ShowTrayMenu(*tray);
        }
        return 0;
    }

    if (msg == WM_CLOSE)
    {
        tray->quit = true;
        return 0;
    }

    if (msg == WM_DESTROY)
    {
        RemoveTrayIcon(*tray);
        tray->hwnd = nullptr;
        tray->quit = true;
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowError(const wchar_t* message)
{
    MessageBoxW(nullptr, message, L"LiveWallpaper", MB_OK | MB_ICONERROR);
}

void ShowVideoError(const VideoDecoder& video)
{
    std::string message = "Video decoding failed: " + video.Error() +
        "\nChoose a local video supported by your Intel GPU (try H.264 MP4).";
    MessageBoxA(nullptr, message.c_str(), "LiveWallpaper", MB_OK | MB_ICONERROR);
}

void ShowRenderError(HRESULT hr)
{
    wchar_t message[100]{};
    std::swprintf(message, ARRAYSIZE(message), L"GPU rendering failed (HRESULT 0x%08lX).",
        static_cast<unsigned long>(hr));
    ShowError(message);
}

std::wstring ChooseVideoFile(HWND owner)
{
    std::vector<wchar_t> path(32768, L'\0');

    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter =
        L"Video files\0*.mp4;*.mkv;*.webm;*.mov;*.avi;*.m4v\0"
        L"All files\0*.*\0\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.lpstrTitle = L"Choose a video wallpaper";
    dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST |
        OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&dialog)) return path.data();

    // Closing or cancelling a picker is not an error.
    if (CommDlgExtendedError() != 0) ShowError(L"Unable to open the video file picker.");
    return {};
}

std::string Utf8Path(const std::wstring& path)
{
    if (path.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        path.data(), static_cast<int>(path.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};

    std::string utf8(size, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        path.data(), static_cast<int>(path.size()), utf8.data(), size, nullptr, nullptr))
        return {};
    return utf8;
}

// Keep the existing test video as an optional default. The executable can
// also be launched directly from its Debug/Release build directory.
std::wstring FindDefaultVideo()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path current = fs::current_path(ec);
    if (!ec)
    {
        fs::path path = current / L"assets" / L"test.mp4";
        if (fs::is_regular_file(path, ec)) return path.wstring();
    }

    std::vector<wchar_t> buffer(32768);
    DWORD count = GetModuleFileNameW(nullptr, buffer.data(),
        static_cast<DWORD>(buffer.size()));
    if (!count || count >= buffer.size()) return {};

    fs::path folder = fs::path(std::wstring(buffer.data(), count)).parent_path();
    for (int i = 0; i < 5 && !folder.empty(); ++i)
    {
        fs::path path = folder / L"assets" / L"test.mp4";
        ec.clear();
        if (fs::is_regular_file(path, ec)) return path.wstring();
        fs::path parent = folder.parent_path();
        if (parent == folder) break;
        folder = std::move(parent);
    }
    return {};
}

struct Playback
{
    WindowOwner window;
    ComPtr<IDXGISwapChain1> swapChain;
    std::unique_ptr<VideoDecoder> video;
    std::unique_ptr<VideoRenderer> renderer;
    AVFrame* frame = nullptr; // Borrowed from VideoDecoder.
    Clock::time_point due{};

    void Stop()
    {
        frame = nullptr;
        renderer.reset();
        video.reset();
        swapChain.Reset();
        if (IsWindow(window.handle)) DestroyWindow(window.handle);
        window.handle = nullptr;
    }

    bool EnsureWindow(HINSTANCE instance, AVBufferRef* hardware)
    {
        if (IsWindow(window.handle) && swapChain) return true;

        window.handle = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_NOACTIVATE,
            L"WallpaperWindow", L"LiveWallpaper", WS_POPUP,
            100, 100, 800, 600, nullptr, nullptr, instance, nullptr);

        if (!window.handle || !AttachWallpaper(window.handle))
        {
            Stop();
            ShowError(L"Unable to attach the wallpaper window to the desktop.");
            return false;
        }

        UpdateWindow(window.handle);
        swapChain = CreateRenderer(window.handle, hardware);
        if (!swapChain)
        {
            Stop();
            ShowError(L"Unable to create the GPU swap chain.");
            return false;
        }
        return true;
    }

    bool Advance()
    {
        int64_t previous = frame->best_effort_timestamp;
        frame = video->NextFrame();
        if (!frame)
        {
            ShowVideoError(*video);
            Stop();
            return false;
        }

        double delay = video->FrameDelay(previous, frame->best_effort_timestamp);
        if (delay > 60.0) delay = video->NominalSeconds();

        due += std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(delay));
        auto now = Clock::now();
        if (now - due > std::chrono::milliseconds(250)) due = now;
        return true;
    }

    // Open and validate the new video before replacing the active decoder.
    bool Open(const std::wstring& path, HINSTANCE instance, AVBufferRef* hardware)
    {
        std::string utf8 = Utf8Path(path);
        if (utf8.empty())
        {
            ShowError(L"Unable to read the selected file path.");
            return false;
        }

        auto candidate = std::make_unique<VideoDecoder>();
        if (!candidate->Open(utf8.c_str(), hardware))
        {
            ShowVideoError(*candidate);
            return false;
        }
        AVFrame* first = candidate->NextFrame();
        if (!first)
        {
            ShowVideoError(*candidate);
            return false;
        }

        const bool hadVideo = video != nullptr;
        if (!EnsureWindow(instance, hardware)) return false;

        auto candidateRenderer = std::make_unique<VideoRenderer>(
            hardware, swapChain.Get(), candidate->FrameRate());

        HRESULT hr = candidateRenderer->Render(first);
        if (FAILED(hr))
        {
            candidateRenderer.reset();
            if (!hadVideo) Stop();
            ShowRenderError(hr);
            return false;
        }

        // The new file has produced a valid GPU-rendered frame.
        // Release old input views before the old decoder's texture pool.
        renderer = std::move(candidateRenderer);
        video = std::move(candidate);
        frame = first;
        due = Clock::now();
        return Advance();
    }
};

bool PumpMessages()
{
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT) return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

// Wait for Windows messages or the next frame deadline. A paused or
// idle application waits indefinitely, performing no video decoding.
bool WaitForWork(DWORD timeout)
{
    return MsgWaitForMultipleObjectsEx(
        0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_FAILED;
}

struct HandleOwner
{
    HANDLE handle = nullptr;
    ~HandleOwner() { if (handle) CloseHandle(handle); }
};

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Two wallpaper windows would compete for the same desktop layer.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\LiveWallpaperEngine");
    DWORD mutexError = GetLastError();
    HandleOwner singleInstance{ mutex };
    if (!mutex)
    {
        ShowError(L"Unable to create the single-instance guard.");
        return 1;
    }
    if (mutexError == ERROR_ALREADY_EXISTS)
    {
        MessageBoxW(nullptr, L"LiveWallpaper is already running in the system tray.",
            L"LiveWallpaper", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    HardwareOwner hardware{ CreateIntelDevice() };
    if (!hardware.ref)
    {
        ShowError(L"Unable to initialize Intel UHD Graphics.");
        return 1;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"WallpaperWindow";
    wc.hbrBackground = GetSysColorBrush(COLOR_BACKGROUND);
    if (!RegisterClassW(&wc))
    {
        ShowError(L"Unable to register the wallpaper window.");
        return 1;
    }

    TrayState tray;
    tray.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW tc{};
    tc.lpfnWndProc = TrayProc;
    tc.hInstance = instance;
    tc.lpszClassName = L"LiveWallpaperTrayController";
    if (!RegisterClassW(&tc))
    {
        ShowError(L"Unable to register the notification icon controller.");
        return 1;
    }

    WindowOwner trayWindow{ CreateWindowExW(
        WS_EX_TOOLWINDOW, tc.lpszClassName, L"LiveWallpaper",
        WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, &tray) };
    if (!trayWindow.handle || !AddTrayIcon(tray))
    {
        ShowError(L"Unable to create the system tray icon.");
        return 1;
    }

    Playback playback;
    std::wstring defaultVideo = FindDefaultVideo();
    if (!defaultVideo.empty())
        tray.loaded = playback.Open(defaultVideo, instance, hardware.ref);

    UpdateTrayIcon(tray);
    int exitCode = 0;

    while (PumpMessages() && !tray.quit)
    {
        // The wallpaper window can disappear when Explorer restarts.
        // Keep the controller responsive and permit selecting a video again.
        if (playback.window.handle && !IsWindow(playback.window.handle))
        {
            playback.Stop();
            tray.loaded = false;
            tray.paused = false;
            UpdateTrayIcon(tray);
        }

        if (tray.chooseRequested)
        {
            tray.chooseRequested = false;
            std::wstring path = ChooseVideoFile(tray.hwnd);
            if (tray.quit) break;
            if (!path.empty() && playback.Open(path, instance, hardware.ref))
                tray.paused = false; // A newly chosen video starts playing.

            tray.loaded = playback.video != nullptr;
            tray.resetClock = true;
            UpdateTrayIcon(tray);
        }

        if (tray.resetClock)
        {
            playback.due = Clock::now();
            tray.resetClock = false;
        }

        if (tray.quit) break;
        if (tray.chooseRequested) continue;

        if (!tray.loaded || tray.paused)
        {
            if (!WaitForWork(INFINITE)) { exitCode = 1; break; }
            continue;
        }

        auto remaining = playback.due - Clock::now();
        if (remaining > Clock::duration::zero())
        {
            double ms = std::chrono::duration<double, std::milli>(remaining).count();
            DWORD timeout = static_cast<DWORD>(std::min(60000.0, std::ceil(ms)));
            if (!WaitForWork(timeout)) { exitCode = 1; break; }
            continue;
        }

        HRESULT hr = playback.renderer->Render(playback.frame);
        if (FAILED(hr))
        {
            ShowRenderError(hr);
            playback.Stop();
        }
        else
        {
            playback.Advance();
        }

        if (!playback.video)
        {
            tray.loaded = false;
            tray.paused = false;
            UpdateTrayIcon(tray);
        }
    }

    playback.Stop(); // Reveals the user's original desktop wallpaper.
    RemoveTrayIcon(tray);
    return exitCode;
}
