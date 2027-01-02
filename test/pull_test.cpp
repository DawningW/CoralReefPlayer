#include <atomic>
#include <chrono>
#include <iostream>
#include <print>
#include <string>
#include <thread>
#include "coralreefplayer.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define crp_sleep(s) emscripten_sleep((s) * 1000)
#else
#define crp_sleep(s) std::this_thread::sleep_for(std::chrono::seconds(s))
#endif

const char *url = "rtsp://127.0.0.1:8554/test";

struct TestContext
{
    std::atomic<bool> hasFrame{false};
    int expectedVideoFormat = Format::CRP_YUV420P;
};

int main()
{
    std::println("CoralReefPlayer version: {} ({})", crp_version_str(), crp_version_code());
    TestContext ctx;
    crp_handle player = crp_create();
    if (!player) {
        std::println("failed to create player");
        return 1;
    }

    Option option = {};
    option.transport = Transport::CRP_UDP;
    option.video.format = Format::CRP_YUV420P;
    ctx.expectedVideoFormat = option.video.format;

    crp_play(player, url, &option, [](int event, void* data, void* userData) {
        auto* testCtx = static_cast<TestContext*>(userData);
        EventData* eventData = static_cast<EventData*>(data);
        if (event == Event::CRP_EV_NEW_FRAME) {
            if (!eventData) {
                std::println("received CRP_EV_NEW_FRAME with null data");
                return;
            }
            Frame& frame = eventData->frame;
            std::println("frame: {}x{}, format: {}, stride[0]: {}, pts: {}",
                frame.width, frame.height, frame.format, frame.stride[0], frame.pts);
            if (frame.width > 0 && frame.height > 0 &&
                frame.format == testCtx->expectedVideoFormat &&
                frame.data[0] != nullptr && frame.stride[0] > 0) {
                testCtx->hasFrame.store(true);
            }
        } else if (event == Event::CRP_EV_NEW_AUDIO) {
            if (!eventData) {
                std::println("received CRP_EV_NEW_AUDIO with null data");
                return;
            }
            Frame& frame = eventData->frame;
            std::println("audio: {}x{}, format: {}, stride[0]: {}, pts: {}",
                frame.sample_rate, frame.channels, frame.format, frame.stride[0], frame.pts);
            if (frame.sample_rate > 0 && frame.channels > 0 &&
                frame.data[0] != nullptr && frame.stride[0] > 0) {
                testCtx->hasFrame.store(true);
            }
        } else if (event == Event::CRP_EV_VIDEO_EXTRADATA || event == Event::CRP_EV_AUDIO_EXTRADATA) {
            if (!eventData) return;
            EventData::ExtraData& extraData = eventData->extra_data;
            std::string type = event == Event::CRP_EV_VIDEO_EXTRADATA ? "video" : "audio";
            std::println("received {} extra data, size: {}", type, extraData.size);
        } else if (event == CRP_EV_ERROR) {
            std::println("event: {}, data: {}", event, reinterpret_cast<uintptr_t>(data));
        }
    }, &ctx);

    for (int i = 0; i < 10; i++) {
        crp_sleep(1);
        if (ctx.hasFrame.load()) break;
    }

    bool ok = ctx.hasFrame.load();
    crp_stop(player);
    crp_destroy(player);

    if (!ok) {
        std::println("no frame received");
        return 1;
    }
    return 0;
}
