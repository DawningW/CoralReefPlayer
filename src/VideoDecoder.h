#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavutil/hwcontext.h"
#include "libswscale/swscale.h"
}
#include "coralreefplayer.h"

extern const uint8_t startCode3[3];
extern const uint8_t startCode4[4];
extern const uint8_t jpegStartCode[2];
extern const uint8_t jpegEndCode[2];

class VideoDecoder
{
public:
    using FrameCallback = std::function<void(const Frame&, std::shared_ptr<void>)>;

    VideoDecoder(const AVCodec* codec, AVHWDeviceType deviceType, const std::string& device,
                    Format format, int width, int height);
    virtual ~VideoDecoder();
    virtual bool isValid() const;
    bool processPacket(AVPacket* packet);
    virtual bool processPacket(AVPacket* packet, const FrameCallback& onFrame);
    bool addExtraData(const uint8_t* data, int size);
    const uint8_t* getExtraData(int& size);
    AVPixelFormat getHwPixFormat() const { return hwPixFmt; }
    Frame* getFrame();
    static VideoDecoder* createNew(const std::string& codecName, Format format, int width, int height,
                                    const std::string& deviceName = "");

protected:
    struct FrameSlot
    {
        Frame frame{};
        uint8_t* buffer[4] = {nullptr, nullptr, nullptr, nullptr};
        int bufStride[4] = {0, 0, 0, 0};
        int bufWidth = 0;
        int bufHeight = 0;
        AVPixelFormat bufFmt = AV_PIX_FMT_NONE;
        AVFrame* heldRef = nullptr;
        std::atomic<bool> inUse{false};

        FrameSlot() = default;
        FrameSlot(const FrameSlot&) = delete;
        FrameSlot& operator=(const FrameSlot&) = delete;
        ~FrameSlot();

        void releaseBuffer();
        bool ensureBuffer(int width, int height, AVPixelFormat pixFmt);
    };

    void resetOutput();
    std::shared_ptr<FrameSlot> acquireSlot();

    AVCodecContext* codecCtx;
    AVBufferRef* hwDeviceCtx;
    AVPixelFormat hwPixFmt;
    AVFrame* hwFrame;
    AVFrame* frame;
    SwsContext* swsCtx;

    int reqWidth;
    int reqHeight;
    int srcWidth;
    int srcHeight;
    AVPixelFormat srcPixFmt;
    bool initialized;

    Frame outFrame;
    std::array<std::shared_ptr<FrameSlot>, 3> slots;
    std::shared_ptr<FrameSlot> lastSlot;
};

class H264VideoDecoder : public VideoDecoder
{
public:
    using VideoDecoder::VideoDecoder;
    using VideoDecoder::processPacket;
    bool processPacket(AVPacket* packet, const FrameCallback& onFrame) override;

private:
    int state = 0;
};

class H265VideoDecoder : public VideoDecoder
{
public:
    using VideoDecoder::VideoDecoder;
    using VideoDecoder::processPacket;
    bool processPacket(AVPacket* packet, const FrameCallback& onFrame) override;

private:
    int state = 0;
};

class MJPEGVideoDecoder : public VideoDecoder
{
public:
    MJPEGVideoDecoder(const AVCodec* codec, AVHWDeviceType deviceType, const std::string& device,
                        Format format, int width, int height);
    bool isValid() const override;

private:
    bool opened = false;
};
