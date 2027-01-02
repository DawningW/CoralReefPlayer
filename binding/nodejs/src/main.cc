#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <napi.h>
#ifdef __OHOS__
#include <unistd.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <native_window/external_window.h>
#include <native_buffer/native_buffer.h>
#endif
#include "coralreefplayer.h"

using namespace Napi;

namespace {

struct CallbackPayload {
    int event = 0;
    int width = 0;
    int height = 0;
    int sample_rate = 0;
    int channels = 0;
    int format = 0;
    uint64_t pts = 0;
    int plane_count = 0;
    std::vector<uint8_t> planes[4];
    int stride[4] = {0, 0, 0, 0};
    std::vector<uint8_t> extra_data;
    uintptr_t event_code = 0;
};

// The Buffer in HarmonyOS has a limit of 2MB, so we use ArrayBuffer instead.
static Napi::Value NewOwnedBuffer(Napi::Env env, const std::vector<uint8_t>& bytes) {
#ifdef __OHOS__
    Napi::ArrayBuffer ab = Napi::ArrayBuffer::New(env, bytes.size());
    if (!bytes.empty()) {
        std::memcpy(ab.Data(), bytes.data(), bytes.size());
    }
    return ab;
#else
    if (bytes.empty()) {
        return Napi::Buffer<uint8_t>::New(env, 0);
    }
    return Napi::Buffer<uint8_t>::Copy(env, bytes.data(), bytes.size());
#endif
}

static crp_handle GetHandle(const Napi::CallbackInfo& info) {
    if (info.Length() < 1 || !info[0].IsExternal()) {
        return nullptr;
    }
    return (crp_handle) info[0].As<Napi::External<void>>().Data();
}

} // namespace

struct VideoFrameState {
    std::mutex mtx;
    std::shared_ptr<CallbackPayload> latest;
    bool scheduled = false;
};

struct CallbackEntry {
    Napi::ThreadSafeFunction tsfn;
    std::shared_ptr<std::atomic<bool>> alive;
    std::shared_ptr<VideoFrameState> video_state;
    bool reffed = true;
};

std::mutex g_callbacks_mutex;
std::unordered_map<crp_handle, CallbackEntry> g_callbacks;

void js_callback(int event, void* data, void* user_data) {
    Napi::ThreadSafeFunction tsfn;
    std::shared_ptr<std::atomic<bool>> alive;
    std::shared_ptr<VideoFrameState> video_state;
    {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        auto it = g_callbacks.find((crp_handle) user_data);
        if (it == g_callbacks.end() || !it->second.alive ||
            !it->second.alive->load(std::memory_order_acquire)) {
            return;
        }
        tsfn = it->second.tsfn;
        alive = it->second.alive;
        video_state = it->second.video_state;
        if (tsfn.Acquire() != napi_ok) {
            return;
        }
    }

    auto payload = std::make_shared<CallbackPayload>();
    payload->event = event;

    if (event == CRP_EV_NEW_FRAME) {
        if (data == nullptr || !video_state) {
            tsfn.Release();
            return;
        }
        Frame* frame = (Frame*) data;
        payload->width = frame->width;
        payload->height = frame->height;
        payload->format = frame->format;
        payload->pts = frame->pts;
        if (frame->format == CRP_YUV420P || frame->format == CRP_NV12 || frame->format == CRP_NV21) {
            for (int i = 0; i < 4; i++) {
                if (frame->data[i] == nullptr) {
                    break;
                }
                int plane_h = (frame->height > 0)
                    ? ((i == 0) ? frame->height : ((frame->height - 1) / 2 + 1))
                    : 0;
                if (frame->stride[i] > 0 && plane_h > 0) {
                    size_t len = static_cast<size_t>(frame->stride[i]) * static_cast<size_t>(plane_h);
                    payload->planes[i].assign(frame->data[i], frame->data[i] + len);
                }
                payload->stride[i] = frame->stride[i];
                payload->plane_count = i + 1;
            }
        } else {
            if (frame->data[0] != nullptr && frame->stride[0] > 0 && frame->height > 0) {
                size_t len = static_cast<size_t>(frame->stride[0]) * static_cast<size_t>(frame->height);
                payload->planes[0].assign(frame->data[0], frame->data[0] + len);
            }
            payload->stride[0] = frame->stride[0];
            payload->plane_count = 1;
        }

        bool need_schedule = false;
        {
            std::lock_guard<std::mutex> vlock(video_state->mtx);
            video_state->latest = std::move(payload);
            if (!video_state->scheduled) {
                video_state->scheduled = true;
                need_schedule = true;
            }
        }
        if (!need_schedule) {
            tsfn.Release();
            return;
        }

        napi_status status = tsfn.BlockingCall([video_state, alive](Napi::Env env, Napi::Function callback) {
            std::shared_ptr<CallbackPayload> frame_payload;
            {
                std::lock_guard<std::mutex> vlock(video_state->mtx);
                frame_payload = std::move(video_state->latest);
                video_state->scheduled = false;
            }
            if (!alive->load(std::memory_order_acquire) || !frame_payload) {
                return;
            }
            Napi::Object obj = Napi::Object::New(env);
            obj.DefineProperties({
                PropertyDescriptor::Value("width", Napi::Number::New(env, frame_payload->width), napi_enumerable),
                PropertyDescriptor::Value("height", Napi::Number::New(env, frame_payload->height), napi_enumerable),
                PropertyDescriptor::Value("format", Napi::Number::New(env, frame_payload->format), napi_enumerable),
                PropertyDescriptor::Value("pts", Napi::Number::New(env, frame_payload->pts), napi_enumerable)
            });
            if (frame_payload->format == CRP_YUV420P || frame_payload->format == CRP_NV12 || frame_payload->format == CRP_NV21) {
                Napi::Array data_arr = Napi::Array::New(env, frame_payload->plane_count);
                Napi::Array stride_arr = Napi::Array::New(env, frame_payload->plane_count);
                for (int i = 0; i < frame_payload->plane_count; i++) {
                    data_arr.Set(i, NewOwnedBuffer(env, frame_payload->planes[i]));
                    stride_arr.Set(i, Napi::Number::New(env, frame_payload->stride[i]));
                }
                obj.DefineProperties({
                    PropertyDescriptor::Value("data", data_arr, napi_enumerable),
                    PropertyDescriptor::Value("stride", stride_arr, napi_enumerable)
                });
            } else {
                obj.DefineProperties({
                    PropertyDescriptor::Value("data", NewOwnedBuffer(env, frame_payload->planes[0]), napi_enumerable),
                    PropertyDescriptor::Value("stride", Napi::Number::New(env, frame_payload->stride[0]), napi_enumerable)
                });
            }
            callback.Call({
                Napi::Number::New(env, frame_payload->event),
                obj
            });
        });
        if (status != napi_ok) {
            std::lock_guard<std::mutex> vlock(video_state->mtx);
            video_state->scheduled = false;
            if (!alive->load(std::memory_order_acquire)) {
                video_state->latest.reset();
            }
        }
        tsfn.Release();
        return;
    } else if (event == CRP_EV_NEW_AUDIO) {
        if (data == nullptr) {
            tsfn.Release();
            return;
        }
        Frame* frame = (Frame*) data;
        payload->sample_rate = frame->sample_rate;
        payload->channels = frame->channels;
        payload->format = frame->format;
        payload->pts = frame->pts;
        if (frame->data[0] != nullptr && frame->stride[0] > 0) {
            size_t len = static_cast<size_t>(frame->stride[0]);
            payload->planes[0].assign(frame->data[0], frame->data[0] + len);
        }
        payload->stride[0] = frame->stride[0];
        payload->plane_count = 1;
    } else if (event == CRP_EV_VIDEO_EXTRADATA || event == CRP_EV_AUDIO_EXTRADATA) {
        if (data != nullptr) {
            EventData* ed = (EventData*) data;
            if (ed->extra_data.data != nullptr && ed->extra_data.size > 0) {
                payload->extra_data.assign(
                    ed->extra_data.data,
                    ed->extra_data.data + static_cast<size_t>(ed->extra_data.size));
            }
        }
    } else {
        payload->event_code = reinterpret_cast<uintptr_t>(data);
    }

    napi_status status = tsfn.BlockingCall([payload, alive](Napi::Env env, Napi::Function callback) {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        if (payload->event == CRP_EV_NEW_AUDIO) {
            Napi::Object obj = Napi::Object::New(env);
            obj.DefineProperties({
                PropertyDescriptor::Value("sample_rate", Napi::Number::New(env, payload->sample_rate), napi_enumerable),
                PropertyDescriptor::Value("channels", Napi::Number::New(env, payload->channels), napi_enumerable),
                PropertyDescriptor::Value("format", Napi::Number::New(env, payload->format), napi_enumerable),
                PropertyDescriptor::Value("data", NewOwnedBuffer(env, payload->planes[0]), napi_enumerable),
                PropertyDescriptor::Value("stride", Napi::Number::New(env, payload->stride[0]), napi_enumerable),
                PropertyDescriptor::Value("pts", Napi::Number::New(env, payload->pts), napi_enumerable)
            });
            callback.Call({
                Napi::Number::New(env, payload->event),
                obj
            });
        } else if (payload->event == CRP_EV_VIDEO_EXTRADATA || payload->event == CRP_EV_AUDIO_EXTRADATA) {
            auto buffer = NewOwnedBuffer(env, payload->extra_data);
            callback.Call({
                Napi::Number::New(env, payload->event),
                buffer
            });
        } else {
            callback.Call({
                Napi::Number::New(env, payload->event),
                Napi::Number::New(env, payload->event_code)
            });
        }
    });
    (void) status;
    tsfn.Release();
}

Napi::Value Create(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    crp_handle handle = crp_create();
    return Napi::External<void>::New(env, handle);
}

void Destroy(const Napi::CallbackInfo& info) {
    crp_handle handle = GetHandle(info);
    if (handle == nullptr) {
        return;
    }
    crp_destroy(handle);
    Napi::ThreadSafeFunction tsfn;
    std::shared_ptr<std::atomic<bool>> alive;
    std::shared_ptr<VideoFrameState> video_state;
    bool has_tsfn = false;
    {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        auto it = g_callbacks.find(handle);
        if (it != g_callbacks.end()) {
            tsfn = it->second.tsfn;
            alive = it->second.alive;
            video_state = it->second.video_state;
            has_tsfn = true;
            g_callbacks.erase(it);
        }
    }
    if (alive) {
        alive->store(false, std::memory_order_release);
    }
    if (video_state) {
        std::lock_guard<std::mutex> vlock(video_state->mtx);
        video_state->latest.reset();
        video_state->scheduled = false;
    }
    if (has_tsfn) {
        tsfn.Abort();
    }
}

void Auth(const Napi::CallbackInfo& info) {
    crp_handle handle = GetHandle(info);
    if (handle == nullptr || info.Length() < 3 || !info[1].IsString() || !info[2].IsString()) {
        return;
    }
    std::string username = info[1].As<Napi::String>().Utf8Value();
    std::string password = info[2].As<Napi::String>().Utf8Value();
    bool is_md5 = (info.Length() >= 4 && info[3].IsBoolean())
        ? info[3].As<Napi::Boolean>().Value()
        : false;
    crp_auth(handle, username.c_str(), password.c_str(), is_md5);
}

void Play(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    crp_handle handle = GetHandle(info);
    if (handle == nullptr || info.Length() < 2 || !info[1].IsString()) {
        return;
    }
    std::string url = info[1].As<Napi::String>().Utf8Value();
    Option option{};
    if (info.Length() >= 3 && !info[2].IsUndefined() && !info[2].IsNull()) {
        if (!info[2].IsObject()) {
            Napi::TypeError::New(env, "option must be an object").ThrowAsJavaScriptException();
            return;
        }
        Napi::Object obj = info[2].As<Napi::Object>();
        Napi::Value v = obj.Get("transport");
        if (v.IsNumber()) {
            option.transport = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("width");
        if (v.IsNumber()) {
            option.video.width = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("height");
        if (v.IsNumber()) {
            option.video.height = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("video_format");
        if (v.IsNumber()) {
            option.video.format = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("hw_device");
        if (v.IsString()) {
            std::string hw_device = v.As<Napi::String>().Utf8Value();
            strncpy(option.video.hw_device, hw_device.c_str(), sizeof(option.video.hw_device) - 1);
            option.video.hw_device[sizeof(option.video.hw_device) - 1] = '\0';
        }
        v = obj.Get("enable_audio");
        if (v.IsBoolean()) {
            option.enable_audio = v.As<Napi::Boolean>().Value();
        }
        v = obj.Get("sample_rate");
        if (v.IsNumber()) {
            option.audio.sample_rate = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("channels");
        if (v.IsNumber()) {
            option.audio.channels = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("audio_format");
        if (v.IsNumber()) {
            option.audio.format = v.As<Napi::Number>().Int32Value();
        }
        v = obj.Get("timeout");
        if (v.IsNumber()) {
            option.timeout = v.As<Napi::Number>().Int64Value();
        }
    }

    bool has_callback = false;
    Napi::Function callback;
    if (info.Length() >= 4 && !info[3].IsUndefined() && !info[3].IsNull()) {
        if (!info[3].IsFunction()) {
            Napi::TypeError::New(env, "callback must be a function").ThrowAsJavaScriptException();
            return;
        }
        callback = info[3].As<Napi::Function>();
        has_callback = true;
    }

    crp_stop(handle);

    Napi::ThreadSafeFunction old_tsfn;
    std::shared_ptr<std::atomic<bool>> old_alive;
    std::shared_ptr<VideoFrameState> old_video_state;
    bool has_old = false;
    if (has_callback) {
        CallbackEntry entry;
        entry.tsfn = Napi::ThreadSafeFunction::New(
            env, callback, "AsyncCallback", 0, 1, [](Napi::Env) {});
        entry.alive = std::make_shared<std::atomic<bool>>(true);
        entry.video_state = std::make_shared<VideoFrameState>();
        entry.reffed = true;
        {
            std::lock_guard<std::mutex> lock(g_callbacks_mutex);
            auto it = g_callbacks.find(handle);
            if (it != g_callbacks.end()) {
                old_tsfn = it->second.tsfn;
                old_alive = it->second.alive;
                old_video_state = it->second.video_state;
                has_old = true;
                it->second = std::move(entry);
            } else {
                g_callbacks.emplace(handle, std::move(entry));
            }
        }
    } else {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        auto it = g_callbacks.find(handle);
        if (it != g_callbacks.end()) {
            old_tsfn = it->second.tsfn;
            old_alive = it->second.alive;
            old_video_state = it->second.video_state;
            has_old = true;
            g_callbacks.erase(it);
        }
    }
    if (old_alive) {
        old_alive->store(false, std::memory_order_release);
    }
    if (old_video_state) {
        std::lock_guard<std::mutex> vlock(old_video_state->mtx);
        old_video_state->latest.reset();
        old_video_state->scheduled = false;
    }
    if (has_old) {
        old_tsfn.Abort();
    }

    crp_play(handle, url.c_str(), &option, has_callback ? js_callback : nullptr, has_callback ? handle : nullptr);
}

void Replay(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    crp_handle handle = GetHandle(info);
    if (handle == nullptr) {
        return;
    }
    Napi::ThreadSafeFunction tsfn;
    bool should_ref = false;
    {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        auto it = g_callbacks.find(handle);
        if (it != g_callbacks.end() && !it->second.reffed) {
            tsfn = it->second.tsfn;
            it->second.reffed = true;
            should_ref = true;
        }
    }
    if (should_ref) {
        tsfn.Ref(env);
    }
    crp_replay(handle);
}

void Stop(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    crp_handle handle = GetHandle(info);
    if (handle == nullptr) {
        return;
    }
    crp_stop(handle);
    Napi::ThreadSafeFunction tsfn;
    std::shared_ptr<VideoFrameState> video_state;
    bool should_unref = false;
    {
        std::lock_guard<std::mutex> lock(g_callbacks_mutex);
        auto it = g_callbacks.find(handle);
        if (it != g_callbacks.end()) {
            video_state = it->second.video_state;
            if (it->second.reffed) {
                tsfn = it->second.tsfn;
                it->second.reffed = false;
                should_unref = true;
            }
        }
    }
    if (video_state) {
        std::lock_guard<std::mutex> vlock(video_state->mtx);
        video_state->latest.reset();
    }
    if (should_unref) {
        tsfn.Unref(env);
    }
}

Napi::Value VersionStr(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    const char* version = crp_version_str();
    return Napi::String::New(env, version);
}

Napi::Value VersionCode(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    int code = crp_version_code();
    return Napi::Number::New(env, code);
}

#ifdef __OHOS__
void render(const Napi::CallbackInfo& info) {
    if (info.Length() < 2 || !info[0].IsString() || !info[1].IsObject()) {
        return;
    }
    std::string surfaceIdStr = info[0].As<Napi::String>().Utf8Value();
    if (surfaceIdStr.empty() || surfaceIdStr[0] < '0' || surfaceIdStr[0] > '9') {
        return;
    }
    char* endptr = nullptr;
    errno = 0;
    unsigned long long parsed = std::strtoull(surfaceIdStr.c_str(), &endptr, 10);
    if (errno != 0 || endptr == surfaceIdStr.c_str() || *endptr != '\0') {
        return;
    }
    uint64_t surfaceId = static_cast<uint64_t>(parsed);
    Napi::Object frame = info[1].As<Napi::Object>();
    Napi::Value widthVal = frame.Get("width");
    Napi::Value heightVal = frame.Get("height");
    Napi::Value dataVal = frame.Get("data");
    Napi::Value strideVal = frame.Get("stride");
    if (!widthVal.IsNumber() || !heightVal.IsNumber() || !dataVal.IsArrayBuffer() || !strideVal.IsNumber()) {
        return;
    }
    int width = widthVal.As<Napi::Number>().Int32Value();
    int height = heightVal.As<Napi::Number>().Int32Value();
    int stride = strideVal.As<Napi::Number>().Int32Value();
    if (width <= 0 || height <= 0 || stride <= 0) {
        return;
    }
    Napi::ArrayBuffer data = dataVal.As<Napi::ArrayBuffer>();
    uint8_t* pData = static_cast<uint8_t*>(data.Data());
    if (pData == nullptr ||
        static_cast<size_t>(stride) > data.ByteLength() / static_cast<size_t>(height)) {
        return;
    }

    OHNativeWindow* nativeWindow = nullptr;
    if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(surfaceId, &nativeWindow) != 0 ||
        nativeWindow == nullptr) {
        return;
    }

    OH_NativeWindow_NativeWindowHandleOpt(nativeWindow, SET_BUFFER_GEOMETRY, width, height);
    OH_NativeWindow_NativeWindowHandleOpt(nativeWindow, SET_FORMAT, NATIVEBUFFER_PIXEL_FMT_RGBA_8888);
    uint64_t usage = 0;
    OH_NativeWindow_NativeWindowHandleOpt(nativeWindow, GET_USAGE, &usage);
    usage |= (NATIVEBUFFER_USAGE_CPU_READ | NATIVEBUFFER_USAGE_CPU_WRITE);
    OH_NativeWindow_NativeWindowHandleOpt(nativeWindow, SET_USAGE, usage);

    OHNativeWindowBuffer* nativeWindowBuffer = nullptr;
    int32_t fenceFd = -1;
    if (OH_NativeWindow_NativeWindowRequestBuffer(nativeWindow, &nativeWindowBuffer, &fenceFd) != 0 ||
        nativeWindowBuffer == nullptr) {
        if (fenceFd >= 0) {
            close(fenceFd);
        }
        OH_NativeWindow_DestroyNativeWindow(nativeWindow);
        return;
    }

    BufferHandle* bufferHandle = OH_NativeWindow_GetBufferHandleFromNative(nativeWindowBuffer);
    if (bufferHandle == nullptr || bufferHandle->size <= 0 || bufferHandle->stride <= 0) {
        if (fenceFd >= 0) {
            close(fenceFd);
        }
        OH_NativeWindow_NativeWindowAbortBuffer(nativeWindow, nativeWindowBuffer);
        OH_NativeWindow_DestroyNativeWindow(nativeWindow);
        return;
    }

    void* mapped = mmap(bufferHandle->virAddr, bufferHandle->size, PROT_READ | PROT_WRITE, MAP_SHARED, bufferHandle->fd, 0);
    if (mapped == MAP_FAILED || mapped == nullptr) {
        if (fenceFd >= 0) {
            close(fenceFd);
        }
        OH_NativeWindow_NativeWindowAbortBuffer(nativeWindow, nativeWindowBuffer);
        OH_NativeWindow_DestroyNativeWindow(nativeWindow);
        return;
    }
    uint8_t* dstBuffer = static_cast<uint8_t*>(mapped);

    if (fenceFd >= 0) {
        struct pollfd pollfds{};
        pollfds.fd = fenceFd;
        pollfds.events = POLLIN;
        int ret = -1;
        do {
            ret = poll(&pollfds, 1, 3000);
        } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
        close(fenceFd);
        fenceFd = -1;
    }

    size_t srcLineSize = static_cast<size_t>(stride);
    size_t dstLineSize = static_cast<size_t>(bufferHandle->stride);
    size_t maxRows = static_cast<size_t>(bufferHandle->size) / dstLineSize;
    size_t rows = std::min(static_cast<size_t>(height), maxRows);
    size_t copyBytes = std::min(srcLineSize, dstLineSize);
    for (size_t i = 0; i < rows; ++i) {
        memcpy(dstBuffer + i * dstLineSize, pData + i * srcLineSize, copyBytes);
    }

    Region region{};
    OH_NativeWindow_NativeWindowFlushBuffer(nativeWindow, nativeWindowBuffer, -1, region);

    munmap(dstBuffer, bufferHandle->size);
    OH_NativeWindow_DestroyNativeWindow(nativeWindow);
}
#endif

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    exports.Set(Napi::String::New(env, "create"), Napi::Function::New(env, Create));
    exports.Set(Napi::String::New(env, "destroy"), Napi::Function::New(env, Destroy));
    exports.Set(Napi::String::New(env, "auth"), Napi::Function::New(env, Auth));
    exports.Set(Napi::String::New(env, "play"), Napi::Function::New(env, Play));
    exports.Set(Napi::String::New(env, "replay"), Napi::Function::New(env, Replay));
    exports.Set(Napi::String::New(env, "stop"), Napi::Function::New(env, Stop));
    exports.Set(Napi::String::New(env, "versionStr"), Napi::Function::New(env, VersionStr));
    exports.Set(Napi::String::New(env, "versionCode"), Napi::Function::New(env, VersionCode));
#ifdef __OHOS__
    exports.Set(Napi::String::New(env, "renderYUVOnSurface"), Napi::Function::New(env, render));
#endif
    return exports;
}

#ifndef __OHOS__
NODE_API_MODULE(NODE_GYP_MODULE_NAME, Init)
#else
NODE_API_MODULE(crp_ohos, Init)
#endif
