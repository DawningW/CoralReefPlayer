#include "AudioDecoder.h"
#include <cstdio>
#include <cstring>

// libavutil introduced a breaking change in version 57.28.100
// The channel_layout struct was removed and replaced with ch_layout
// This change is not reflected in the headers, so we need to check the version
#define HAVE_CH_LAYOUT (LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100))
#define EXTRADATA_CAPACITY 4096

static AVSampleFormat to_av_format(Format format)
{
    switch (format)
    {
        case CRP_U8: return AV_SAMPLE_FMT_U8;
        case CRP_S16: return AV_SAMPLE_FMT_S16;
        case CRP_S32: return AV_SAMPLE_FMT_S32;
        case CRP_F32: return AV_SAMPLE_FMT_FLT;
        default: break;
    }
    return AV_SAMPLE_FMT_NONE;
}

static int parseG726BitsPerSample(const std::string& codecName)
{
    if (codecName == "G726-16") return 2;
    if (codecName == "G726-24") return 3;
    if (codecName == "G726-32") return 4;
    if (codecName == "G726-40") return 5;
    return 4; // default 32 kbps
}

AudioDecoder* AudioDecoder::createNew(const std::string& codecName, Format format, int sampleRate, int channels)
{
    const AVCodec* codec = nullptr;
    int bitsPerSample = 0;
    bool isG726 = false;

    if (codecName == "MPEG4-GENERIC") // AAC
    {
        codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
    }
    else if (codecName == "OPUS")
    {
        codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
    }
    else if (codecName == "PCMA") // G711A
    {
        codec = avcodec_find_decoder(AV_CODEC_ID_PCM_ALAW);
    }
    else if (codecName == "PCMU") // G711U
    {
        codec = avcodec_find_decoder(AV_CODEC_ID_PCM_MULAW);
    }
    else if (codecName.starts_with("G726"))
    {
        codec = avcodec_find_decoder(AV_CODEC_ID_ADPCM_G726);
        bitsPerSample = parseG726BitsPerSample(codecName);
        isG726 = true;
    }
    if (codec == nullptr)
    {
        return nullptr;
    }

    AudioDecoder* decoder = new AudioDecoder(codec, format, sampleRate, channels, bitsPerSample);
    if (!decoder->isValid())
    {
        delete decoder;
        return nullptr;
    }
    if (isG726)
    {
        decoder->initParameters(8000, 1);
    }
    return decoder;
}

AudioDecoder::AudioDecoder(const AVCodec* codec, Format format, int sampleRate, int channels, int bitsPerCodedSample)
    : codecCtx(nullptr), frame(nullptr), swrCtx(nullptr), state(0),
      reqSampleRate(sampleRate), reqChannels(channels),
      srcSampleRate(0), srcChannels(0), srcSampleFmt(AV_SAMPLE_FMT_NONE),
      outMaxSamples(0), ownOutBuffer(false), initialized(false),
      bitsPerCodedSample(bitsPerCodedSample), outFrame{}
{
    if (codec == nullptr)
        return;

    codecCtx = avcodec_alloc_context3(codec);
    if (codecCtx == nullptr)
        return;

    codecCtx->extradata = static_cast<uint8_t*>(av_mallocz(EXTRADATA_CAPACITY + AV_INPUT_BUFFER_PADDING_SIZE));
    codecCtx->extradata_size = 0;
    if (this->bitsPerCodedSample > 0)
    {
        codecCtx->bits_per_coded_sample = this->bitsPerCodedSample;
    }

    frame = av_frame_alloc();

    outFrame.sample_rate = sampleRate;
    outFrame.channels = channels;
    outFrame.format = format;
}

AudioDecoder::~AudioDecoder()
{
    resetOutput();
    av_frame_free(&frame);
    avcodec_free_context(&codecCtx);
}

bool AudioDecoder::isValid() const
{
    return codecCtx != nullptr && codecCtx->extradata != nullptr && frame != nullptr;
}

void AudioDecoder::resetOutput()
{
    if (ownOutBuffer && outFrame.data[0] != nullptr)
    {
        av_freep(&outFrame.data[0]);
    }
    for (int i = 0; i < 4; i++)
    {
        outFrame.data[i] = nullptr;
        outFrame.stride[i] = 0;
    }
    ownOutBuffer = false;
    outMaxSamples = 0;
    if (swrCtx != nullptr)
    {
        swr_free(&swrCtx);
    }
    initialized = false;
    srcSampleRate = 0;
    srcChannels = 0;
    srcSampleFmt = AV_SAMPLE_FMT_NONE;
}

bool AudioDecoder::processPacket(AVPacket* packet)
{
    return processPacket(packet, nullptr);
}

bool AudioDecoder::processPacket(AVPacket* packet, const FrameCallback& onFrame)
{
    if (!isValid())
        return false;

    if (state == 0)
    {
        if (avcodec_open2(codecCtx, NULL, NULL) < 0)
        {
            return false;
        }
        state = 1;
    }

    bool hasFrame = false;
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
            int recvRet = avcodec_receive_frame(codecCtx, frame);
            if (recvRet == AVERROR(EAGAIN) || recvRet == AVERROR_EOF)
                break;
            if (recvRet < 0)
            {
                fprintf(stderr, "Receive audio frame error.\n");
                return hasFrame;
            }
            receivedAny = true;

            int curSampleRate = frame->sample_rate;
#if HAVE_CH_LAYOUT
            int curChannels = frame->ch_layout.nb_channels;
#else
            int curChannels = frame->channels;
#endif
            AVSampleFormat curSampleFmt = static_cast<AVSampleFormat>(frame->format);
            AVSampleFormat dstSampleFmt = to_av_format(static_cast<Format>(outFrame.format));

            int targetSampleRate = (reqSampleRate == 0) ? curSampleRate : reqSampleRate;
            int targetChannels = (reqChannels == 0) ? curChannels : reqChannels;

            if (dstSampleFmt == AV_SAMPLE_FMT_NONE || curSampleFmt == AV_SAMPLE_FMT_NONE ||
                curSampleRate <= 0 || curChannels <= 0 ||
                targetSampleRate <= 0 || targetChannels <= 0)
            {
                fprintf(stderr, "Invalid audio parameters.\n");
                continue;
            }

            if (!initialized || curSampleRate != srcSampleRate || curChannels != srcChannels ||
                curSampleFmt != srcSampleFmt || targetSampleRate != outFrame.sample_rate ||
                targetChannels != outFrame.channels)
            {
                resetOutput();
                outFrame.sample_rate = targetSampleRate;
                outFrame.channels = targetChannels;

                bool needConvert = (curSampleRate != outFrame.sample_rate) ||
                                   (curChannels != outFrame.channels) ||
                                   (curSampleFmt != dstSampleFmt);
                if (needConvert)
                {
#if HAVE_CH_LAYOUT
                    AVChannelLayout out_ch_layout{};
                    av_channel_layout_default(&out_ch_layout, outFrame.channels);

                    AVChannelLayout in_ch_layout{};
                    bool uninitInLayout = false;
                    const AVChannelLayout* inLayoutPtr = &frame->ch_layout;
                    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
                    {
                        av_channel_layout_default(&in_ch_layout, curChannels);
                        inLayoutPtr = &in_ch_layout;
                        uninitInLayout = true;
                    }

                    int ret = swr_alloc_set_opts2(&swrCtx,
                        &out_ch_layout, dstSampleFmt, outFrame.sample_rate,
                        inLayoutPtr, curSampleFmt, curSampleRate,
                        0, NULL);
                    av_channel_layout_uninit(&out_ch_layout);
                    if (uninitInLayout)
                        av_channel_layout_uninit(&in_ch_layout);

                    if (ret < 0 || swrCtx == nullptr)
                    {
                        fprintf(stderr, "Failed to set resampler options.\n");
                        swr_free(&swrCtx);
                        continue;
                    }
#else
                    uint64_t in_ch_layout = frame->channel_layout ? frame->channel_layout : av_get_default_channel_layout(curChannels);
                    swrCtx = swr_alloc_set_opts(nullptr,
                        av_get_default_channel_layout(outFrame.channels), dstSampleFmt, outFrame.sample_rate,
                        in_ch_layout, curSampleFmt, curSampleRate,
                        0, NULL);
                    if (swrCtx == nullptr)
                    {
                        fprintf(stderr, "Failed to allocate resampler.\n");
                        continue;
                    }
#endif
                    if (swr_init(swrCtx) < 0)
                    {
                        fprintf(stderr, "Failed to initialize resampler.\n");
                        swr_free(&swrCtx);
                        continue;
                    }
                }
                srcSampleRate = curSampleRate;
                srcChannels = curChannels;
                srcSampleFmt = curSampleFmt;
                initialized = true;
            }

            if (swrCtx != nullptr)
            {
                int maxOut = swr_get_out_samples(swrCtx, frame->nb_samples);
                if (maxOut <= 0)
                    continue;

                if (maxOut > outMaxSamples)
                {
                    if (ownOutBuffer && outFrame.data[0] != nullptr)
                    {
                        av_freep(&outFrame.data[0]);
                    }
                    for (int i = 0; i < 4; i++)
                    {
                        outFrame.data[i] = nullptr;
                        outFrame.stride[i] = 0;
                    }
                    ownOutBuffer = false;
                    outMaxSamples = 0;

                    if (av_samples_alloc(outFrame.data, outFrame.stride, outFrame.channels, maxOut, dstSampleFmt, 0) < 0)
                    {
                        fprintf(stderr, "Failed to allocate audio output buffer.\n");
                        continue;
                    }
                    ownOutBuffer = true;
                    outMaxSamples = maxOut;
                }

                int outSamples = swr_convert(swrCtx, outFrame.data, outMaxSamples,
                    const_cast<const uint8_t**>(frame->data), frame->nb_samples);
                if (outSamples <= 0)
                    continue;

                outFrame.stride[0] = outSamples * av_get_bytes_per_sample(dstSampleFmt) * outFrame.channels;
                outFrame.stride[1] = 0;
                outFrame.stride[2] = 0;
                outFrame.stride[3] = 0;
            }
            else
            {
                for (int i = 0; i < 4; i++)
                {
                    outFrame.data[i] = frame->data[i];
                    outFrame.stride[i] = 0;
                }
                outFrame.stride[0] = frame->nb_samples * av_get_bytes_per_sample(curSampleFmt) * outFrame.channels;
            }

            outFrame.pts = static_cast<uint64_t>(frame->pts);
            hasFrame = true;
            if (onFrame)
            {
                onFrame(&outFrame);
            }
        }

        if (!packetSent && !receivedAny)
            break;
    }

    return hasFrame;
}

void AudioDecoder::initParameters(int sampleRate, int channels)
{
    if (codecCtx == nullptr)
        return;

    if (sampleRate > 0)
        codecCtx->sample_rate = sampleRate;

    if (channels > 0)
    {
#if HAVE_CH_LAYOUT
        av_channel_layout_uninit(&codecCtx->ch_layout);
        av_channel_layout_default(&codecCtx->ch_layout, channels);
#else
        codecCtx->channels = channels;
        codecCtx->channel_layout = av_get_default_channel_layout(channels);
#endif
    }

    if (bitsPerCodedSample > 0)
        codecCtx->bits_per_coded_sample = bitsPerCodedSample;
}

bool AudioDecoder::addExtraData(const uint8_t* data, int size)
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

const uint8_t* AudioDecoder::getExtraData(int& size)
{
    if (codecCtx == nullptr)
    {
        size = 0;
        return nullptr;
    }
    size = codecCtx->extradata_size;
    return codecCtx->extradata;
}

Frame* AudioDecoder::getFrame()
{
    return &outFrame;
}
