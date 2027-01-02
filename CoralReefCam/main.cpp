#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <functional>
#include <utility>
#include <vector>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>
#include <emscripten/websocket.h>
#include <emscripten/posix_socket.h>
#ifndef __EMSCRIPTEN_PTHREADS__
extern "C"
{
#include "emft-pthread.h"
}
#endif
#include "emscripten_browser_clipboard.h"
#endif
#include "SDL.h"
#include "imgui.h"
#include "imgui_stdlib.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"
#include "implot.h"
#if ENABLE_OPENCV
#include "opencv2/core.hpp"
#include "opencv2/imgproc.hpp"
#endif
#include "coralreefplayer.h"
#include "optparse.h"

#define IDLE_FPS 25
#define SDL_REFRESH_EVENT (SDL_USEREVENT + 1)
#define SDL_REPLAY_EVENT (SDL_USEREVENT + 2)

struct VideoFrame
{
    int width = 0;
    int height = 0;
    int format = 0;
    uint64_t pts = 0;
    int stride[4] = {};
    std::vector<uint8_t> planes[4];
};

std::string url;
Option option = {};
crp_handle player = nullptr;
std::atomic<bool> playing{false};
uint64_t pts = 0;
SDL_AudioDeviceID audio_device = 0;

std::mutex frame_mutex;
VideoFrame staging_frame;
bool frame_pending = false;

std::mutex replay_timer_mutex;
SDL_TimerID replay_timer = 0;
uintptr_t replay_timer_gen = 0;

#ifdef __EMSCRIPTEN__
static std::function<void()> EmscriptenMainLoopFunc;
static void EmscriptenMainLoop() { EmscriptenMainLoopFunc(); }
#endif

SDL_PixelFormatEnum GetPixelFormat(Format format)
{
    switch (format)
    {
        case CRP_YUV420P:
            return SDL_PIXELFORMAT_IYUV;
        case CRP_NV12:
            return SDL_PIXELFORMAT_NV12;
        case CRP_NV21:
            return SDL_PIXELFORMAT_NV21;
        case CRP_RGB24:
            return SDL_PIXELFORMAT_RGB24;
        case CRP_BGR24:
            return SDL_PIXELFORMAT_BGR24;
        case CRP_ARGB32:
            return SDL_PIXELFORMAT_ARGB32;
        case CRP_RGBA32:
            return SDL_PIXELFORMAT_RGBA32;
        case CRP_ABGR32:
            return SDL_PIXELFORMAT_ABGR32;
        case CRP_BGRA32:
            return SDL_PIXELFORMAT_BGRA32;
        default:
            break;
    }
    return SDL_PIXELFORMAT_UNKNOWN;
}

SDL_AudioFormat GetAudioFormat(Format format)
{
    switch (format)
    {
        case CRP_U8:
            return AUDIO_U8;
        case CRP_S16:
            return AUDIO_S16SYS;
        case CRP_S32:
            return AUDIO_S32SYS;
        case CRP_F32:
            return AUDIO_F32SYS;
        default:
            break;
    }
    return AUDIO_S16SYS;
}

enum WindowLocation
{
    Center = -1,
    TopLeft = 0,
    TopRight = 1,
    BottomLeft = 2,
    BottomRight = 3
};

void SetNextWindowLoc(WindowLocation location, ImGuiCond cond)
{
    static const float MARGIN = 8.0f;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();

    if (location == -1)
    {
        ImGui::SetNextWindowPos(viewport->GetCenter(), cond, ImVec2(0.5f, 0.5f));
    }
    else
    {
        ImVec2 work_pos = viewport->WorkPos;
        ImVec2 work_size = viewport->WorkSize;
        ImVec2 window_pos, window_pos_pivot;
        window_pos.x = (location & 1) ? (work_pos.x + work_size.x - MARGIN) : (work_pos.x + MARGIN);
        window_pos.y = (location & 2) ? (work_pos.y + work_size.y - MARGIN) : (work_pos.y + 24 + MARGIN);
        window_pos_pivot.x = (location & 1) ? 1.0f : 0.0f;
        window_pos_pivot.y = (location & 2) ? 1.0f : 0.0f;
        ImGui::SetNextWindowPos(window_pos, cond, window_pos_pivot);
    }
}

bool BeginOverlay(const char* name, WindowLocation location, bool* p_open = nullptr, ImGuiWindowFlags flags = 0)
{
    static const float ALPHA = 0.35f;

    SetNextWindowLoc(location, ImGuiCond_Once);
    ImGui::SetNextWindowBgAlpha(ALPHA);

    ImGuiWindowFlags window_flags = flags | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    return ImGui::Begin(name, p_open, window_flags);
}

static void clear_pending_frame()
{
    {
        std::lock_guard<std::mutex> lock(frame_mutex);
        frame_pending = false;
    }
    SDL_FlushEvent(SDL_REFRESH_EVENT);
}

static void clear_audio_queue()
{
    if (option.enable_audio && audio_device >= 2)
        SDL_ClearQueuedAudio(audio_device);
}

static Uint32 SDLCALL replay_timer_callback(Uint32 /*interval*/, void* param)
{
    const uintptr_t gen = reinterpret_cast<uintptr_t>(param);
    bool should_push = false;
    {
        std::lock_guard<std::mutex> lock(replay_timer_mutex);
        if (replay_timer != 0 && replay_timer_gen == gen)
        {
            replay_timer = 0;
            should_push = true;
        }
    }
    if (should_push)
    {
        SDL_Event event = {};
        event.type = SDL_REPLAY_EVENT;
        event.user.data1 = reinterpret_cast<void*>(gen);
        SDL_PushEvent(&event);
    }
    return 0U;
}

static bool schedule_replay_timer()
{
    std::lock_guard<std::mutex> lock(replay_timer_mutex);
    if (replay_timer != 0)
        return false;
    const uintptr_t gen = replay_timer_gen;
    replay_timer = SDL_AddTimer(5000, replay_timer_callback, reinterpret_cast<void*>(gen));
    if (replay_timer == 0)
    {
        printf("Could not schedule reconnect timer: %s\n", SDL_GetError());
        return false;
    }
    return true;
}

static void cancel_replay_timer()
{
    SDL_TimerID timer = 0;
    {
        std::lock_guard<std::mutex> lock(replay_timer_mutex);
        timer = replay_timer;
        replay_timer = 0;
        ++replay_timer_gen;
    }
    if (timer != 0)
        SDL_RemoveTimer(timer);
    SDL_FlushEvent(SDL_REPLAY_EVENT);
}

void stop_playback()
{
    cancel_replay_timer();
    crp_stop(player);
    cancel_replay_timer();
    clear_pending_frame();
    clear_audio_queue();
}

void play()
{
    cancel_replay_timer();
    crp_stop(player);
    cancel_replay_timer();
    clear_pending_frame();
    clear_audio_queue();
    crp_play(player, url.c_str(), &option, [](int ev, void* data, void* /*userdata*/)
        {
            if (ev == CRP_EV_NEW_FRAME)
            {
                const Frame* frame = static_cast<const Frame*>(data);
                if (frame && frame->width > 0 && frame->height > 0 && frame->data[0] != nullptr && frame->stride[0] > 0)
                {
                    bool should_push = false;
                    {
                        std::lock_guard<std::mutex> lock(frame_mutex);
                        staging_frame.width = frame->width;
                        staging_frame.height = frame->height;
                        staging_frame.format = frame->format;
                        staging_frame.pts = frame->pts;
                        for (int i = 0; i < 4; ++i)
                        {
                            if (frame->data[i] != nullptr && frame->stride[i] > 0)
                            {
                                const int plane_height = (i == 0) ? frame->height : ((frame->height + 1) >> 1);
                                const size_t plane_bytes = static_cast<size_t>(frame->stride[i]) * static_cast<size_t>(plane_height);
                                staging_frame.stride[i] = frame->stride[i];
                                staging_frame.planes[i].resize(plane_bytes);
                                std::memcpy(staging_frame.planes[i].data(), frame->data[i], plane_bytes);
                            }
                            else
                            {
                                staging_frame.stride[i] = 0;
                                staging_frame.planes[i].clear();
                            }
                        }
                        if (!frame_pending)
                        {
                            frame_pending = true;
                            should_push = true;
                        }
                    }
                    if (should_push)
                    {
                        SDL_Event event = {};
                        event.type = SDL_REFRESH_EVENT;
                        if (SDL_PushEvent(&event) <= 0)
                        {
                            std::lock_guard<std::mutex> lock(frame_mutex);
                            frame_pending = false;
                        }
                    }
                }
            }
            else if (ev == CRP_EV_NEW_AUDIO)
            {
                const Frame* frame = static_cast<const Frame*>(data);
                if (option.enable_audio && audio_device >= 2 && frame && frame->data[0] != nullptr && frame->stride[0] > 0)
                {
                    SDL_QueueAudio(audio_device, frame->data[0], static_cast<Uint32>(frame->stride[0]));
                }
            }
            else if (ev == CRP_EV_ERROR)
            {
                if (schedule_replay_timer())
                {
                    printf("An error has occurred, will reconnect after 5 seconds\n");
                }
            }
            else if (ev == CRP_EV_START)
            {
                playing.store(true);
            }
            else if (ev == CRP_EV_PLAYING)
            {
                cancel_replay_timer();
                printf("Playing stream\n");
            }
            else if (ev == CRP_EV_END)
            {
                cancel_replay_timer();
                printf("The stream has reached its end\n");
                SDL_Event event = {};
                event.type = SDL_QUIT;
                SDL_PushEvent(&event);
            }
            else if (ev == CRP_EV_STOP)
            {
                playing.store(false);
                clear_pending_frame();
                clear_audio_queue();
            }
            else if (ev == CRP_EV_VIDEO_EXTRADATA || ev == CRP_EV_AUDIO_EXTRADATA)
            {
                if (data != nullptr)
                {
                    int size = static_cast<const EventData*>(data)->extra_data.size;
                    printf("Received %s extradata, size: %d bytes\n", ev == CRP_EV_VIDEO_EXTRADATA ? "video" : "audio", size);
                }
            }
        }, nullptr);
}

void loop(SDL_Window* window)
{
    static bool show_imgui_demo_window = false;
    static bool show_implot_demo_window = false;
    static bool show_fps_window = true;
    bool open_play_window = false;
    bool open_about_window = false;
    ImGuiIO& io = ImGui::GetIO();
    ImVec4 color;

    ImGui::NewFrame();

    color = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    color.w = 0.35f;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, color);
    color = ImGui::GetStyle().Colors[ImGuiCol_MenuBarBg];
    color.w = 0.0f;
    ImGui::PushStyleColor(ImGuiCol_MenuBarBg, color);
    if (ImGui::BeginMainMenuBar())
    {
        if (ImGui::BeginMenu("Media"))
        {
            if (ImGui::MenuItem("Play", "Ctrl+O"))
                open_play_window = true;
            if (ImGui::MenuItem("Stop", NULL, false, playing.load()))
                stop_playback();
            ImGui::Separator();
            if (ImGui::MenuItem("Quit", "Alt+F4"))
            {
                SDL_Event event = {};
                event.type = SDL_QUIT;
                SDL_PushEvent(&event);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Advance"))
        {
            if (ImGui::MenuItem("Options")) {}
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View"))
        {
            ImGui::SeparatorText("Panels");
            ImGui::MenuItem("ImGui Demo", NULL, &show_imgui_demo_window);
            ImGui::MenuItem("ImPlot Demo", NULL, &show_implot_demo_window);
            ImGui::MenuItem("Frame Info", NULL, &show_fps_window);
            ImGui::Separator();
            bool isFullscreen = SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
            if (ImGui::MenuItem("Fullscreen", "F11", isFullscreen))
            {
                SDL_SetWindowFullscreen(window, isFullscreen ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Help"))
        {
            if (ImGui::MenuItem("Help", "F1")) {}
            if (ImGui::MenuItem("About"))
                open_about_window = true;
            ImGui::EndMenu();
        }
        ImGui::EndMainMenuBar();
    }
    ImGui::PopStyleColor(2);

    if (open_play_window)
        ImGui::OpenPopup("Play");
    SetNextWindowLoc(Center, ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("Play", NULL, ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::InputText("Stream URL", &url);
        ImGui::Text("Transport: ");
        ImGui::SameLine();
        ImGui::RadioButton("UDP", (int*) &option.transport, CRP_UDP);
        ImGui::SameLine();
        ImGui::RadioButton("TCP", (int*) &option.transport, CRP_TCP);
        ImGui::BeginDisabled(url.empty());
        if (ImGui::Button("Play", ImVec2(120, 0)))
        {
            play();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(120, 0)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (show_imgui_demo_window)
        ImGui::ShowDemoWindow(&show_imgui_demo_window);

    if (show_implot_demo_window)
    {
        if (ImGui::Begin("Charts", &show_implot_demo_window))
        {
            if (ImPlot::BeginPlot("Example Plot"))
            {
                static double values[] = { 1., 3., 5., 3., 1. };
                ImPlot::PlotLine("Values", values, 5);
                ImPlot::EndPlot();
            }
        }
        ImGui::End();
    }

    if (show_fps_window)
    {
        // ImGuiWindowFlags_NoMove
        if (BeginOverlay("Top-Left Overlay", TopLeft, &show_fps_window))
        {
            ImGui::Text("Frame Info");
            ImGui::Separator();
            ImGui::Text("FPS: %.1f", io.Framerate);
            ImGui::Text("PTS: %" PRIu64, pts);
        }
        ImGui::End();
    }

    if (open_about_window)
        ImGui::OpenPopup("About");
    SetNextWindowLoc(Center, ImGuiCond_Appearing);
    if (ImGui::BeginPopup("About", ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::Text("CoralReefCam");
        ImGui::Text("Powered by CoralReefPlayer %s", crp_version_str());
        ImGui::Text("Copyright (c) 2023-2025 OurEDA");
        ImGui::EndPopup();
    }

    ImGui::Render();
}

#if ENABLE_OPENCV
void process(cv::Mat &mat)
{
    cv::rectangle(mat, cv::Rect(100, 200, 100, 100), cv::Scalar(0, 0, 255), 2);
    cv::putText(mat, "Hello OpenCV!", cv::Point(100, 400), cv::FONT_HERSHEY_SIMPLEX, 1.0, cv::Scalar(0, 0, 255), 2);
}
#endif

static void parse_args(int argc, char* argv[], bool& fullscreen)
{
    (void) argc;
    const struct optparse_long longopts[] =
    {
        {"transport", 't', OPTPARSE_REQUIRED},
        {"videoformat", 'v', OPTPARSE_REQUIRED},
        {"size", 's', OPTPARSE_REQUIRED},
        {"hwdevice", 'd', OPTPARSE_REQUIRED},
        {"audioformat", 'a', OPTPARSE_REQUIRED},
        {"samplerate", 'r', OPTPARSE_REQUIRED},
        {"channels", 'c', OPTPARSE_REQUIRED},
        {"fullscreen", 'f', OPTPARSE_NONE},
        {"version", 0, OPTPARSE_NONE},
        {"help", 'h', OPTPARSE_NONE},
        {0, 0, OPTPARSE_NONE}
    };
    const struct {
        const char* name;
        Format format;
    } video_formats[] = {
        {"yuv420", CRP_YUV420P},
        {"nv12", CRP_NV12},
        {"nv21", CRP_NV21},
        {"rgb24", CRP_RGB24},
        {"bgr24", CRP_BGR24},
        {"argb32", CRP_ARGB32},
        {"rgba32", CRP_RGBA32},
        {"abgr32", CRP_ABGR32},
        {"bgra32", CRP_BGRA32},
    }, audio_formats[] = {
        {"u8", CRP_U8},
        {"s16", CRP_S16},
        {"s32", CRP_S32},
        {"f32", CRP_F32},
    };

    struct optparse parser;
    optparse_init(&parser, argv);

    int opt, index;
    while ((opt = optparse_long(&parser, longopts, &index)) != -1)
    {
        switch (opt)
        {
            case 't':
                option.transport = strcmp(parser.optarg, "tcp") == 0 ? CRP_TCP : CRP_UDP;
                break;
            case 'v':
                for (auto& format : video_formats)
                {
                    if (strcmp(parser.optarg, format.name) == 0)
                    {
                        option.video.format = format.format;
                        break;
                    }
                }
                break;
            case 's':
                sscanf(parser.optarg, "%dx%d", &option.video.width, &option.video.height);
                break;
            case 'd':
                strncpy(option.video.hw_device, parser.optarg, sizeof(option.video.hw_device) - 1);
                option.video.hw_device[sizeof(option.video.hw_device) - 1] = '\0';
                break;
            case 'a':
                option.enable_audio = strcmp(parser.optarg, "none") != 0;
                for (auto& format : audio_formats)
                {
                    if (strcmp(parser.optarg, format.name) == 0)
                    {
                        option.audio.format = format.format;
                        break;
                    }
                }
                break;
            case 'r':
                option.audio.sample_rate = atoi(parser.optarg);
                break;
            case 'c':
                option.audio.channels = atoi(parser.optarg);
                break;
            case 'f':
                fullscreen = true;
                break;
            case 'h':
                printf("Usage: %s [OPTION]... [URL]\n", argv[0]);
                printf("Options:\n");
                printf("  -t, --transport=TRANSPORT       The transport of the stream, either tcp or udp\n");
                printf("  -v, --videoformat=FORMAT        The video format of the video, can be:yuv420,nv12,nv21,rgb24,bgr24,argb32,rgba32,abgr32,bgra32\n");
                printf("  -s, --size=WIDTHxHEIGHT         The width and height of the video\n");
                printf("  -d, --hwdevice=TYPE[:DEVICE]    The hardware device for decoding, can be:qsv,cuvid,cuda,dxva2,d3d11va,vaapi,vdpau,v4l2m2m,drm,vulkan\n");
                printf("                                  Use 'ffmpeg -decoders' and 'ffmpeg -hwaccels' to see all supported devices\n");
                printf("                                  See https://trac.ffmpeg.org/wiki/HWAccelIntro for more information\n");
                printf("                                  Available devices for embedded platforms:\n");
                printf("                                    Android: mediacodec\n");
                printf("                                    macOS and iOS: videotoolbox\n");
                printf("                                    Raspberry Pi: mmal,v4lm2m,drm:/dev/dri/renderD128\n");
                printf("                                    Rockchip: rkmpp\n");
                printf("                                    Allwinner H6: drm:/dev/dri/renderD128 (with the ffmpeg patch from LibreELEC)\n");
                printf("  -a, --audioformat=FORMAT        The audio format of the audio, can be:none,u8,s16,s32,f32\n");
                printf("  -r, --samplerate=RATE           The sample rate of the audio\n");
                printf("  -c, --channels=CHANNELS         The channels of the audio\n");
                printf("  -f, --fullscreen                Start in fullscreen mode\n");
                printf("      --version                   Show version infomation and exit\n");
                printf("  -h, --help                      Show this help and exit\n");
                exit(EXIT_SUCCESS);
            case '?':
                fprintf(stderr, "%s: %s\n", argv[0], parser.errmsg);
                exit(EXIT_FAILURE);
            default:
                if (strcmp(longopts[index].longname, "version") == 0)
                {
                    printf("CoralReefCam %s\n", crp_version_str());
                    exit(EXIT_SUCCESS);
                }
        }
    }

    char* arg;
    if ((arg = optparse_arg(&parser)))
        url = arg;
}

#undef main
extern "C"
int main(int argc, char* argv[])
{
    option.transport = CRP_UDP;
    option.video.format = ENABLE_OPENCV ? CRP_BGR24 : CRP_YUV420P;
    option.video.width = 1280;
    option.video.height = 720;
    strcpy(option.video.hw_device, "");
    option.enable_audio = true;
    option.audio.format = CRP_S16;
    option.audio.sample_rate = 44100;
    option.audio.channels = 2;
    bool fullscreen = false;
    parse_args(argc, argv, fullscreen);
    int width = option.video.width;
    int height = option.video.height;
    if (width <= 0 || height <= 0)
    {
        width = 1920;
        height = 1080;
    }

#ifdef __EMSCRIPTEN__
    EMSCRIPTEN_WEBSOCKET_T bridgeSocket = emscripten_init_websocket_to_posix_socket_bridge("ws://localhost:80");
    uint16_t readyState = 0;
#endif

    Uint32 init_flags = SDL_INIT_TIMER | SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER;
    if (option.enable_audio)
        init_flags |= SDL_INIT_AUDIO;
    if (SDL_Init(init_flags))
    {
        printf("Could not initialize SDL: %s\n", SDL_GetError());
        return -1;
    }

    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* texture = nullptr;
    int tex_width = 0;
    int tex_height = 0;
    Uint32 tex_format = SDL_PIXELFORMAT_UNKNOWN;

    auto cleanup_sdl = [&]()
    {
        if (option.enable_audio && audio_device >= 2)
        {
            SDL_CloseAudioDevice(audio_device);
            audio_device = 0;
        }
        if (texture)
        {
            SDL_DestroyTexture(texture);
            texture = nullptr;
        }
        if (renderer)
        {
            SDL_DestroyRenderer(renderer);
            renderer = nullptr;
        }
        if (window)
        {
            SDL_DestroyWindow(window);
            window = nullptr;
        }
        SDL_Quit();
    };

    SDL_SetHint(SDL_HINT_IME_SHOW_UI, "1");
    SDL_WindowFlags window_flags = (SDL_WindowFlags) (SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_OPENGL);
    if (fullscreen)
        window_flags = (SDL_WindowFlags) (window_flags | SDL_WINDOW_FULLSCREEN_DESKTOP);
    window = SDL_CreateWindow("CoralReefCam", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, width, height, window_flags);
    if (!window)
    {
        printf("Could not create window: %s\n", SDL_GetError());
        cleanup_sdl();
        return -1;
    }
    renderer = SDL_CreateRenderer(window, -1, 0);
    if (!renderer)
    {
        printf("Could not create renderer: %s\n", SDL_GetError());
        cleanup_sdl();
        return -1;
    }
    if (option.enable_audio)
    {
        SDL_AudioSpec wanted_spec = {};
        wanted_spec.freq = option.audio.sample_rate;
        wanted_spec.format = GetAudioFormat(static_cast<Format>(option.audio.format));
        wanted_spec.channels = static_cast<Uint8>(option.audio.channels);
        wanted_spec.silence = 0;
        wanted_spec.samples = 1024;
        wanted_spec.callback = NULL;
        audio_device = SDL_OpenAudioDevice(NULL, 0, &wanted_spec, NULL, 0);
        if (audio_device < 2)
        {
            printf("Could not open audio: %s\n", SDL_GetError());
            cleanup_sdl();
            return -1;
        }
        SDL_PauseAudioDevice(audio_device, 0);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    ImGui::StyleColorsDark();
    ImFontConfig font_config;
    font_config.SizePixels = 16.0f;
    io.Fonts->AddFontDefault(&font_config);
    // io.Fonts->AddFontFromFileTTF("./unifont-15.0.06.ttf", 16.0f, nullptr, io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer2_Init(renderer);
#ifdef __EMSCRIPTEN__
    static std::string clipboardContent;
    static bool simulatedPaste = false;
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    pio.Platform_SetClipboardTextFn = [](ImGuiContext* /*ctx*/, const char* text)
    {
        clipboardContent = text;
        emscripten_browser_clipboard::copy(clipboardContent);
    };
    pio.Platform_GetClipboardTextFn = [](ImGuiContext* /*ctx*/)
    {
        return clipboardContent.c_str();
    };
    EM_ASM({
        // https://github.com/pthom/hello_imgui/issues/3
        window.addEventListener('keydown', function(event) {
            if (event.ctrlKey && event.key == 'v')    
                event.stopImmediatePropagation();
        }, true);
    });
    emscripten_browser_clipboard::paste([](std::string&& paste_data, void* /*callback_data*/)
    {
        clipboardContent = std::move(paste_data);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
		ImGui::GetIO().AddKeyEvent(ImGuiKey_V, true);
		simulatedPaste = true;
    });
#endif

    player = crp_create();
    if (!url.empty())
        play();

    constexpr Uint64 IDLE_FRAME_INTERVAL_MS = 1000 / IDLE_FPS;
    bool is_running = true;
    bool has_frame = false;
    bool first_frame = true;
    VideoFrame render_frame;
    Uint64 last_time = SDL_GetTicks64();
#ifdef __EMSCRIPTEN__
    io.IniFilename = nullptr;
    EmscriptenMainLoopFunc = [&]() { do
#else
    while (is_running)
#endif
    {
#ifdef __EMSCRIPTEN__
        if (readyState == 0)
        {
            emscripten_websocket_get_ready_state(bridgeSocket, &readyState);
            if (readyState == 0) continue;
        }
#ifndef __EMSCRIPTEN_PTHREADS__
        emfiber_pthread_yield();
#endif
        bool force_update = first_frame;
        first_frame = false;
        int wait_ms = 0;
#else
        bool force_update = first_frame;
        first_frame = false;

        Uint64 now = SDL_GetTicks64();
        Uint64 elapsed = now - last_time;
        int wait_ms = (force_update || elapsed >= IDLE_FRAME_INTERVAL_MS)
            ? 0
            : static_cast<int>(IDLE_FRAME_INTERVAL_MS - elapsed);
#endif
        SDL_Event event;
        bool have_event = (wait_ms > 0)
            ? (SDL_WaitEventTimeout(&event, wait_ms) != 0)
            : (SDL_PollEvent(&event) != 0);
        while (have_event)
        {
            ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_REFRESH_EVENT)
            {
                bool got_frame = false;
                {
                    std::lock_guard<std::mutex> lock(frame_mutex);
                    if (frame_pending)
                    {
                        frame_pending = false;
                        if (playing.load())
                        {
                            std::swap(render_frame, staging_frame);
                            got_frame = true;
                        }
                    }
                }
                if (got_frame && render_frame.width > 0 && render_frame.height > 0)
                {
                    const Uint32 frame_format = GetPixelFormat(static_cast<Format>(render_frame.format));
                    if (frame_format != SDL_PIXELFORMAT_UNKNOWN)
                    {
                        if (!texture || render_frame.width != tex_width || render_frame.height != tex_height || frame_format != tex_format)
                        {
                            if (texture)
                            {
                                SDL_DestroyTexture(texture);
                                texture = nullptr;
                                tex_width = 0;
                                tex_height = 0;
                                tex_format = SDL_PIXELFORMAT_UNKNOWN;
                            }
                            texture = SDL_CreateTexture(renderer, frame_format, SDL_TEXTUREACCESS_STREAMING, render_frame.width, render_frame.height);
                            if (!texture)
                            {
                                printf("Could not create texture: %s\n", SDL_GetError());
                                has_frame = false;
                            }
                            else
                            {
                                tex_width = render_frame.width;
                                tex_height = render_frame.height;
                                tex_format = frame_format;
                            }
                        }

                        if (texture)
                        {
                            bool updated = false;
                            if (frame_format == SDL_PIXELFORMAT_IYUV)
                            {
                                if (!render_frame.planes[0].empty() && !render_frame.planes[1].empty() && !render_frame.planes[2].empty())
                                {
                                    updated = (SDL_UpdateYUVTexture(texture, NULL,
                                        render_frame.planes[0].data(), render_frame.stride[0],
                                        render_frame.planes[1].data(), render_frame.stride[1],
                                        render_frame.planes[2].data(), render_frame.stride[2]) == 0);
                                }
                            }
                            else if (frame_format == SDL_PIXELFORMAT_NV12 || frame_format == SDL_PIXELFORMAT_NV21)
                            {
                                if (!render_frame.planes[0].empty() && !render_frame.planes[1].empty())
                                {
                                    updated = (SDL_UpdateNVTexture(texture, NULL,
                                        render_frame.planes[0].data(), render_frame.stride[0],
                                        render_frame.planes[1].data(), render_frame.stride[1]) == 0);
                                }
                            }
                            else
                            {
                                if (!render_frame.planes[0].empty())
                                {
#if ENABLE_OPENCV
                                    int cv_type = (render_frame.format == CRP_RGB24 || render_frame.format == CRP_BGR24) ? CV_8UC3 : CV_8UC4;
                                    cv::Mat mat(render_frame.height, render_frame.width, cv_type,
                                        render_frame.planes[0].data(), static_cast<size_t>(render_frame.stride[0]));
                                    process(mat);
#endif
                                    updated = (SDL_UpdateTexture(texture, NULL, render_frame.planes[0].data(), render_frame.stride[0]) == 0);
                                }
                            }

                            if (updated)
                            {
                                pts = render_frame.pts;
                                has_frame = true;
                                force_update = true;
                            }
                        }
                    }
                }
            }
            else if (event.type == SDL_REPLAY_EVENT)
            {
                const uintptr_t gen = reinterpret_cast<uintptr_t>(event.user.data1);
                bool valid = false;
                {
                    std::lock_guard<std::mutex> lock(replay_timer_mutex);
                    valid = (gen == replay_timer_gen);
                }
                if (valid)
                {
                    cancel_replay_timer();
                    clear_pending_frame();
                    clear_audio_queue();
                    crp_replay(player);
                }
            }
            else if (event.type == SDL_QUIT)
            {
                is_running = false;
                break;
            }
            have_event = (SDL_PollEvent(&event) != 0);
        }

#ifndef __EMSCRIPTEN__
        if (!is_running)
            break;
#endif

        Uint64 current_time = SDL_GetTicks64();
        if (!force_update && current_time - last_time < IDLE_FRAME_INTERVAL_MS)
        {
            continue;
        }
        last_time = current_time;

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        loop(window);
#ifdef __EMSCRIPTEN__
        if (simulatedPaste)
        {
            simulatedPaste = false;
            ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
            ImGui::GetIO().AddKeyEvent(ImGuiKey_V, false);
        }
#endif
        SDL_RenderSetScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_RenderClear(renderer);
        if (has_frame && texture)
            SDL_RenderCopy(renderer, texture, NULL, NULL);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }
#ifdef __EMSCRIPTEN__
    while (0); };
    emscripten_set_main_loop(EmscriptenMainLoop, 0, true);
#endif

    cancel_replay_timer();
    crp_destroy(player);
    player = nullptr;
    cancel_replay_timer();
    clear_pending_frame();
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    cleanup_sdl();

    return 0;
}
