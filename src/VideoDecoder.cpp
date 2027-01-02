#include "VideoDecoder.h"
#include <cstdio>
#include <cstring>
extern "C"
{
#include "libavutil/opt.h"
#include "libavutil/imgutils.h"
}

#define EXTRADATA_CAPACITY 4096

const uint8_t startCode3[3] = { 0x00, 0x00, 0x01 };
const uint8_t startCode4[4] = { 0x00, 0x00, 0x00, 0x01 };
const uint8_t jpegStartCode[2] = { 0xFF, 0xD8 };
const uint8_t jpegEndCode[2] = { 0xFF, 0xD9 };

static AVPixelFormat to_av_format(Format format)
{
    switch (format)
    {
        case CRP_YUV420P: return AV_PIX_FMT_YUV420P;
        case CRP_NV12: return AV_PIX_FMT_NV12;
        case CRP_NV21: return AV_PIX_FMT_NV21;
        case CRP_RGB24: return AV_PIX_FMT_RGB24;
        case CRP_BGR24: return AV_PIX_FMT_BGR24;
        case CRP_ARGB32: return AV_PIX_FMT_ARGB;
        case CRP_RGBA32: return AV_PIX_FMT_RGBA;
        case CRP_ABGR32: return AV_PIX_FMT_ABGR;
        case CRP_BGRA32: return AV_PIX_FMT_BGRA;
        default: break;
    }
    return AV_PIX_FMT_NONE;
}

static const AVCodec* find_hw_decoder(const std::string& codecName, const std::string& deviceName,
                                        AVHWDeviceType& deviceType, std::string& device)
{
    size_t sep = deviceName.find(':');
    std::string deviceTypeName = sep == std::string::npos ? deviceName : deviceName.substr(0, sep);
    device = sep == std::string::npos ? "" : deviceName.substr(sep + 1);
    deviceType = av_hwdevice_find_type_by_name(deviceTypeName.c_str());
    if (deviceType == AV_HWDEVICE_TYPE_NONE)
    {
        fprintf(stderr, "Hardware accel device %s not found.\n", deviceTypeName.c_str());
        return nullptr;
    }
    std::string decoderName = codecName + "_" + deviceTypeName;
    const AVCodec* codec = avcodec_find_decoder_by_name(decoderName.c_str());
    if (codec == nullptr)
    {
        fprintf(stderr, "Hardware decoder %s not found, use software decoder instead.\n", decoderName.c_str());
    }
    return codec;
}

static bool extractH264Or5Frame(const AVPacket* pkt, int& offset, int& size, int& markerSize)
{
    if (pkt == nullptr || pkt->data == nullptr || pkt->size <= 0)
        return false;
    if (offset < 0 || size < 0 || offset > pkt->size - size)
        return false;

    offset += size;
    while (offset < pkt->size)
    {
        int rem = pkt->size - offset;
        bool isStart4 = (rem >= 4 && memcmp(pkt->data + offset, startCode4, sizeof(startCode4)) == 0);
        bool isStart3 = (!isStart4 && rem >= 3 && memcmp(pkt->data + offset, startCode3, sizeof(startCode3)) == 0);

        // 两种起始码有可能混用, 所以需要同时判断
        if (isStart4 || isStart3)
        {
            markerSize = isStart4 ? static_cast<int>(sizeof(startCode4)) : static_cast<int>(sizeof(startCode3));
            int nextStart = pkt->size;
            for (int tempOffset = offset + markerSize; pkt->size - tempOffset >= 3; tempOffset++)
            {
                if ((pkt->size - tempOffset >= 4 && memcmp(pkt->data + tempOffset, startCode4, sizeof(startCode4)) == 0) ||
                    memcmp(pkt->data + tempOffset, startCode3, sizeof(startCode3)) == 0)
                {
                    nextStart = tempOffset;
                    break;
                }
            }
            size = nextStart - offset;
            if (size <= markerSize)
            {
                // Skip empty NALU (bare start code or back-to-back start codes)
                offset += size;
                size = 0;
                continue;
            }
            return true;
        }
        else
        {
            if (rem < 4)
                return false;
            const uint8_t* d = pkt->data + offset;
            uint32_t nalLen = (static_cast<uint32_t>(d[0]) << 24) |
                              (static_cast<uint32_t>(d[1]) << 16) |
                              (static_cast<uint32_t>(d[2]) << 8)  |
                              static_cast<uint32_t>(d[3]);
            if (nalLen == 0 || nalLen > static_cast<uint32_t>(rem - 4))
                return false;
            markerSize = 4;
            size = 4 + static_cast<int>(nalLen);
            return true;
        }
    }
    return false;
}

VideoDecoder* VideoDecoder::createNew(const std::string& codecName, Format format, int width, int height,
                                        const std::string& deviceName)
{
    const AVCodec* codec = nullptr;
    AVHWDeviceType deviceType = AV_HWDEVICE_TYPE_NONE;
    std::string device;
    VideoDecoder* decoder = nullptr;

    if (codecName == "H264")
    {
        if (!deviceName.empty())
            codec = find_hw_decoder("h264", deviceName, deviceType, device);
        if (codec == nullptr)
            codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (codec == nullptr)
            return nullptr;
        decoder = new H264VideoDecoder(codec, deviceType, device, format, width, height);
    }
    else if (codecName == "H265")
    {
        if (!deviceName.empty())
            codec = find_hw_decoder("hevc", deviceName, deviceType, device);
        if (codec == nullptr)
            codec = avcodec_find_decoder(AV_CODEC_ID_H265);
        if (codec == nullptr)
            return nullptr;
        decoder = new H265VideoDecoder(codec, deviceType, device, format, width, height);
    }
    else if (codecName == "JPEG")
    {
        if (!deviceName.empty())
            codec = find_hw_decoder("mjpeg", deviceName, deviceType, device);
        if (codec == nullptr)
            codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        if (codec == nullptr)
            return nullptr;
        decoder = new MJPEGVideoDecoder(codec, deviceType, device, format, width, height);
    }

    if (decoder != nullptr && !decoder->isValid())
    {
        delete decoder;
        return nullptr;
    }
    return decoder;
}

VideoDecoder::FrameSlot::~FrameSlot()
{
    releaseBuffer();
    if (heldRef != nullptr)
    {
        av_frame_free(&heldRef);
    }
}

void VideoDecoder::FrameSlot::releaseBuffer()
{
    if (buffer[0] != nullptr)
    {
        av_freep(&buffer[0]);
    }
    for (int i = 0; i < 4; i++)
    {
        buffer[i] = nullptr;
        bufStride[i] = 0;
    }
    bufWidth = 0;
    bufHeight = 0;
    bufFmt = AV_PIX_FMT_NONE;
}

bool VideoDecoder::FrameSlot::ensureBuffer(int width, int height, AVPixelFormat pixFmt)
{
    if (buffer[0] != nullptr && bufWidth == width && bufHeight == height && bufFmt == pixFmt)
        return true;

    releaseBuffer();
    if (av_image_alloc(buffer, bufStride, width, height, pixFmt, 1) < 0)
        return false;

    bufWidth = width;
    bufHeight = height;
    bufFmt = pixFmt;
    return true;
}

VideoDecoder::VideoDecoder(const AVCodec* codec, AVHWDeviceType deviceType, const std::string& device,
                            Format format, int width, int height)
    : codecCtx(nullptr), hwDeviceCtx(nullptr), hwPixFmt(AV_PIX_FMT_NONE),
        hwFrame(nullptr), frame(nullptr), swsCtx(nullptr),
        reqWidth(width), reqHeight(height), srcWidth(0), srcHeight(0),
        srcPixFmt(AV_PIX_FMT_NONE), initialized(false), outFrame{}
{
    if (codec == nullptr)
        return;

    if (deviceType != AV_HWDEVICE_TYPE_NONE)
    {
        const char* hwDeviceStr = device.empty() ? nullptr : device.c_str();
        if (av_hwdevice_ctx_create(&hwDeviceCtx, deviceType, hwDeviceStr, NULL, 0) < 0)
        {
            fprintf(stderr, "Open hardware device failed.\n");
            deviceType = AV_HWDEVICE_TYPE_NONE;
        }
        else
        {
            for (int i = 0; ; i++)
            {
                const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
                if (!config)
                    break;
                if (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX && config->device_type == deviceType)
                {
                    hwPixFmt = config->pix_fmt;
                    break;
                }
            }
            if (hwPixFmt == AV_PIX_FMT_NONE)
            {
                fprintf(stderr, "Decoder %s does not support device type %s.\n",
                    codec->name, av_hwdevice_get_type_name(deviceType));
                av_buffer_unref(&hwDeviceCtx);
                deviceType = AV_HWDEVICE_TYPE_NONE;
            }
        }
    }

    codecCtx = avcodec_alloc_context3(codec);
    if (codecCtx == nullptr)
        return;

    codecCtx->opaque = this;
    codecCtx->flags = AV_CODEC_FLAG_LOW_DELAY;
    //codecCtx->flags2 = AV_CODEC_FLAG2_CHUNKS; // BUG have bug when using drm on linux
    codecCtx->extradata = static_cast<uint8_t*>(av_mallocz(EXTRADATA_CAPACITY + AV_INPUT_BUFFER_PADDING_SIZE));
    codecCtx->extradata_size = 0;
    if (deviceType != AV_HWDEVICE_TYPE_NONE)
    {
        codecCtx->hw_device_ctx = av_buffer_ref(hwDeviceCtx);
        codecCtx->get_format = [](AVCodecContext* avctx, const AVPixelFormat* pix_fmts) -> AVPixelFormat
        {
            while (*pix_fmts != AV_PIX_FMT_NONE)
            {
                if (*pix_fmts == static_cast<VideoDecoder*>(avctx->opaque)->getHwPixFormat())
                {
                    return *pix_fmts;
                }
                pix_fmts++;
            }
            fprintf(stderr, "Failed to get hardware surface format.\n");
            return AV_PIX_FMT_NONE;
        };
        switch (deviceType)
        {
            case AV_HWDEVICE_TYPE_QSV:
                av_opt_set(codecCtx->priv_data, "async_depth", "1", 0);
                break;
            case AV_HWDEVICE_TYPE_CUDA:
                av_opt_set(codecCtx->priv_data, "delay", "0", 0);
                break;
            default:
                break;
        }
    }

    if (deviceType != AV_HWDEVICE_TYPE_NONE)
        hwFrame = av_frame_alloc();
    frame = av_frame_alloc();

    outFrame.width = width;
    outFrame.height = height;
    outFrame.format = format;
}

VideoDecoder::~VideoDecoder()
{
    resetOutput();
    av_frame_free(&frame);
    if (hwFrame != nullptr)
        av_frame_free(&hwFrame);
    // avcodec_free_context will delete extradata
    avcodec_free_context(&codecCtx);
    if (hwDeviceCtx != nullptr)
        av_buffer_unref(&hwDeviceCtx);
}

bool VideoDecoder::isValid() const
{
    return codecCtx != nullptr && codecCtx->extradata != nullptr && frame != nullptr &&
           (hwDeviceCtx == nullptr || hwFrame != nullptr);
}

void VideoDecoder::resetOutput()
{
    lastSlot.reset();
    for (int i = 0; i < 4; i++)
    {
        outFrame.data[i] = nullptr;
        outFrame.stride[i] = 0;
    }
    if (swsCtx != nullptr)
    {
        sws_freeContext(swsCtx);
        swsCtx = nullptr;
    }
    initialized = false;
    srcWidth = 0;
    srcHeight = 0;
    srcPixFmt = AV_PIX_FMT_NONE;
}

std::shared_ptr<VideoDecoder::FrameSlot> VideoDecoder::acquireSlot()
{
    for (auto& s : slots)
    {
        if (!s)
            s = std::make_shared<FrameSlot>();
        if (!s->inUse.exchange(true, std::memory_order_acq_rel))
            return s;
    }
    auto fallback = std::make_shared<FrameSlot>();
    fallback->inUse.store(true, std::memory_order_relaxed);
    return fallback;
}

bool VideoDecoder::processPacket(AVPacket* packet)
{
    return processPacket(packet, nullptr);
}

bool VideoDecoder::processPacket(AVPacket* packet, const FrameCallback& onFrame)
{
    if (!isValid() || !avcodec_is_open(codecCtx))
        return false;

    bool hasFrame = false;
    AVFrame* receivedFrame = hwDeviceCtx == nullptr ? frame : hwFrame;
    bool packetSent = false;

    while (!packetSent)
    {
        int sendRet = avcodec_send_packet(codecCtx, packet);
        if (sendRet == 0)
        {
            packetSent = true;
        }
        else if (sendRet != AVERROR(EAGAIN))
        {
            fprintf(stderr, "Decode Error.\n");
            return hasFrame;
        }

        bool receivedAny = false;
        while (true)
        {
            int recvRet = avcodec_receive_frame(codecCtx, receivedFrame);
            if (recvRet == AVERROR(EAGAIN) || recvRet == AVERROR_EOF)
                break;
            if (recvRet < 0)
            {
                fprintf(stderr, "Receive frame error.\n");
                return hasFrame;
            }
            receivedAny = true;

            if (hwDeviceCtx != nullptr)
            {
                av_frame_unref(frame);
                if (av_hwframe_transfer_data(frame, hwFrame, 0) < 0)
                {
                    fprintf(stderr, "Error transferring the data to system memory.\n");
                    continue;
                }
            }

            if (frame->width <= 0 || frame->height <= 0)
                continue;

            AVPixelFormat curSrcPixFmt;
            switch (frame->format)
            {
                case AV_PIX_FMT_YUVJ420P: curSrcPixFmt = AV_PIX_FMT_YUV420P; break;
                case AV_PIX_FMT_YUVJ422P: curSrcPixFmt = AV_PIX_FMT_YUV422P; break;
                case AV_PIX_FMT_YUVJ444P: curSrcPixFmt = AV_PIX_FMT_YUV444P; break;
                case AV_PIX_FMT_YUVJ440P: curSrcPixFmt = AV_PIX_FMT_YUV440P; break;
                default: curSrcPixFmt = static_cast<AVPixelFormat>(frame->format); break;
            }

            int targetWidth = (reqWidth == CRP_WIDTH_AUTO) ? frame->width : reqWidth;
            int targetHeight = (reqHeight == CRP_HEIGHT_AUTO) ? frame->height : reqHeight;
            AVPixelFormat dstPixFmt = to_av_format(static_cast<Format>(outFrame.format));
            if (dstPixFmt == AV_PIX_FMT_NONE || curSrcPixFmt == AV_PIX_FMT_NONE ||
                targetWidth <= 0 || targetHeight <= 0)
            {
                fprintf(stderr, "Invalid video output parameters.\n");
                continue;
            }

            bool hasNonPositiveLinesize = (frame->linesize[0] <= 0);
            for (int i = 1; i < 4; i++)
            {
                if (frame->data[i] != nullptr && frame->linesize[i] <= 0)
                    hasNonPositiveLinesize = true;
            }

            if (!initialized || frame->width != srcWidth || frame->height != srcHeight ||
                curSrcPixFmt != srcPixFmt || targetWidth != outFrame.width || targetHeight != outFrame.height ||
                (swsCtx == nullptr && hasNonPositiveLinesize))
            {
                resetOutput();
                outFrame.width = targetWidth;
                outFrame.height = targetHeight;

                bool needConvert = hasNonPositiveLinesize ||
                    frame->width != outFrame.width || frame->height != outFrame.height || curSrcPixFmt != dstPixFmt;
                if (needConvert)
                {
                    swsCtx = sws_getContext(frame->width, frame->height, curSrcPixFmt,
                                            outFrame.width, outFrame.height, dstPixFmt,
                                            SWS_FAST_BILINEAR, NULL, NULL, NULL);
                    if (swsCtx == nullptr)
                    {
                        fprintf(stderr, "Failed to create SwsContext.\n");
                        continue;
                    }
                }

                srcWidth = frame->width;
                srcHeight = frame->height;
                srcPixFmt = curSrcPixFmt;
                initialized = true;
            }

            std::shared_ptr<FrameSlot> slot = acquireSlot();
            std::shared_ptr<void> owner(slot.get(), [slot](void*) {
                slot->inUse.store(false, std::memory_order_release);
            });

            slot->frame.width = outFrame.width;
            slot->frame.height = outFrame.height;
            slot->frame.format = outFrame.format;
            for (int i = 0; i < 4; i++)
            {
                slot->frame.data[i] = nullptr;
                slot->frame.stride[i] = 0;
            }

            if (swsCtx != nullptr)
            {
                if (slot->heldRef != nullptr)
                {
                    av_frame_unref(slot->heldRef);
                }
                if (!slot->ensureBuffer(outFrame.width, outFrame.height, dstPixFmt))
                {
                    fprintf(stderr, "Failed to allocate output image buffer.\n");
                    continue;
                }
                sws_scale(swsCtx, frame->data, frame->linesize, 0, frame->height, slot->buffer, slot->bufStride);
                for (int i = 0; i < 4; i++)
                {
                    slot->frame.data[i] = slot->buffer[i];
                    slot->frame.stride[i] = slot->bufStride[i];
                }
            }
            else
            {
                if (slot->buffer[0] != nullptr)
                {
                    slot->releaseBuffer();
                }
                if (slot->heldRef == nullptr)
                {
                    slot->heldRef = av_frame_alloc();
                }
                if (slot->heldRef == nullptr)
                {
                    fprintf(stderr, "Failed to allocate frame reference.\n");
                    continue;
                }
                av_frame_unref(slot->heldRef);
                if (av_frame_ref(slot->heldRef, frame) < 0)
                {
                    fprintf(stderr, "Failed to reference decoded frame.\n");
                    continue;
                }
                for (int i = 0; i < 4; i++)
                {
                    slot->frame.data[i] = slot->heldRef->data[i];
                    slot->frame.stride[i] = slot->heldRef->linesize[i];
                }
            }

            slot->frame.pts = static_cast<uint64_t>(receivedFrame->pts);
            outFrame = slot->frame;
            lastSlot = slot;
            hasFrame = true;
            if (onFrame)
            {
                onFrame(slot->frame, std::move(owner));
            }
        }

        if (!packetSent && !receivedAny)
            break;
    }

    return hasFrame;
}

bool VideoDecoder::addExtraData(const uint8_t* data, int size)
{
    if (codecCtx == nullptr || codecCtx->extradata == nullptr || data == nullptr || size <= 0)
        return false;

    if (size > EXTRADATA_CAPACITY - codecCtx->extradata_size)
    {
        fprintf(stderr, "Decoder extradata overflowed.\n");
        return false;
    }
    memcpy(codecCtx->extradata + codecCtx->extradata_size, data, static_cast<size_t>(size));
    codecCtx->extradata_size += size;
    memset(codecCtx->extradata + codecCtx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    return true;
}

const uint8_t* VideoDecoder::getExtraData(int& size)
{
    if (codecCtx == nullptr)
    {
        size = 0;
        return nullptr;
    }
    size = codecCtx->extradata_size;
    return codecCtx->extradata;
}

Frame* VideoDecoder::getFrame()
{
    return lastSlot ? &lastSlot->frame : &outFrame;
}

bool H264VideoDecoder::processPacket(AVPacket* packet, const FrameCallback& onFrame)
{
    if (!isValid())
        return false;

    if (state != 3)
    {
        if (packet == nullptr || packet->data == nullptr || packet->size <= 0)
            return false;

        if (state == 0 && codecCtx->extradata_size > 0)
        {
            state = 2;
        }

        int offset = 0;
        int size = 0;
        int marker_size = 0;
        while (extractH264Or5Frame(packet, offset, size, marker_size))
        {
            if (offset + marker_size >= packet->size)
                continue;
            int nal_type = packet->data[offset + marker_size] & 0x1F;
            if (nal_type == 7) // SPS
            {
                if (state == 0)
                {
                    if (addExtraData(packet->data + offset, size))
                        state = 1;
                }
            }
            else if (nal_type == 8) // PPS
            {
                if (state == 1)
                {
                    if (addExtraData(packet->data + offset, size))
                        state = 2;
                }
            }
            else if (nal_type == 5) // IDR
            {
                if (state == 2)
                {
                    AVDictionary* opts = NULL;
                    av_dict_set(&opts, "preset", "ultrafast", 0);
                    av_dict_set(&opts, "tune", "zerolatency", 0);
                    //av_dict_set(&opts, "strict", "1", 0);
                    if (avcodec_open2(codecCtx, NULL, &opts) < 0)
                    {
                        av_dict_free(&opts);
                        return false;
                    }
                    av_dict_free(&opts);
                    state = 3;
                }
            }
        }

        if (state != 3)
        {
            printf("Waiting for the first keyframe, state: %d.\n", state);
            return false;
        }
    }

    codecCtx->has_b_frames = 0; // 丢帧使reordering buffer增大导致延迟变高
    return VideoDecoder::processPacket(packet, onFrame);
}

bool H265VideoDecoder::processPacket(AVPacket* packet, const FrameCallback& onFrame)
{
    if (!isValid())
        return false;

    if (state != 4)
    {
        if (packet == nullptr || packet->data == nullptr || packet->size <= 0)
            return false;

        if (state == 0 && codecCtx->extradata_size > 0)
        {
            state = 3;
        }

        int offset = 0;
        int size = 0;
        int marker_size = 0;
        while (extractH264Or5Frame(packet, offset, size, marker_size))
        {
            if (offset + marker_size >= packet->size)
                continue;
            int nal_type = (packet->data[offset + marker_size] & 0x7E) >> 1;
            if (nal_type == 32) // VPS
            {
                if (state == 0)
                {
                    if (addExtraData(packet->data + offset, size))
                        state = 1;
                }
            }
            else if (nal_type == 33) // SPS
            {
                if (state == 1)
                {
                    if (addExtraData(packet->data + offset, size))
                        state = 2;
                }
            }
            else if (nal_type == 34) // PPS
            {
                if (state == 2)
                {
                    if (addExtraData(packet->data + offset, size))
                        state = 3;
                }
            }
            else if (nal_type >= 16 && nal_type <= 21) // IDR_W_RADL 19 / IDR_N_LP 20
            {
                if (state == 3)
                {
                    AVDictionary* opts = NULL;
                    av_dict_set(&opts, "preset", "ultrafast", 0);
                    av_dict_set(&opts, "tune", "zerolatency", 0);
                    if (avcodec_open2(codecCtx, NULL, &opts) < 0)
                    {
                        av_dict_free(&opts);
                        return false;
                    }
                    av_dict_free(&opts);
                    state = 4;
                }
            }
        }

        if (state != 4)
        {
            printf("Waiting for the first keyframe, state: %d.\n", state);
            return false;
        }
    }

    codecCtx->has_b_frames = 0;
    return VideoDecoder::processPacket(packet, onFrame);
}

MJPEGVideoDecoder::MJPEGVideoDecoder(const AVCodec* codec, AVHWDeviceType deviceType, const std::string& device,
                                        Format format, int width, int height)
    : VideoDecoder(codec, deviceType, device, format, width, height)
{
    if (VideoDecoder::isValid())
    {
        opened = (avcodec_open2(codecCtx, NULL, NULL) == 0);
    }
}

bool MJPEGVideoDecoder::isValid() const
{
    return VideoDecoder::isValid() && opened;
}
