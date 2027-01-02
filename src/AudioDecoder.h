#pragma once

#include <functional>
#include <string>
extern "C"
{
#include "libavcodec/avcodec.h"
#include "libswresample/swresample.h"
}
#include "coralreefplayer.h"

class AudioDecoder
{
public:
    using FrameCallback = std::function<void(Frame*)>;

    AudioDecoder(const AVCodec* codec, Format format, int sampleRate, int channels, int bitsPerCodedSample = 0);
    virtual ~AudioDecoder();
    bool isValid() const;
    bool processPacket(AVPacket* packet);
    virtual bool processPacket(AVPacket* packet, const FrameCallback& onFrame);
    void initParameters(int sampleRate, int channels);
    bool addExtraData(const uint8_t* data, int size);
    const uint8_t* getExtraData(int& size);
    Frame* getFrame();
    static AudioDecoder* createNew(const std::string& codecName, Format format, int sampleRate, int channels);

private:
    void resetOutput();

    AVCodecContext* codecCtx;
    AVFrame* frame;
    SwrContext* swrCtx;
    int state = 0;

    int reqSampleRate;
    int reqChannels;
    int srcSampleRate;
    int srcChannels;
    AVSampleFormat srcSampleFmt;
    int outMaxSamples;
    bool ownOutBuffer;
    bool initialized;
    int bitsPerCodedSample;

    Frame outFrame;
};
