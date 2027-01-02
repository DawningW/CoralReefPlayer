#include "StreamSink.h"
#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include "VideoDecoder.h"

#define SINK_RECEIVE_BUFFER_SIZE 1000000
#define HTTP_RECEIVE_BUFFER_SIZE 1500000

StreamSink* StreamSink::createNew(UsageEnvironment& env, const char *mediumName, const char *codecName, Callback callback)
{
    return new StreamSink(env, mediumName, codecName, callback);
}

StreamSink::StreamSink(UsageEnvironment& env, const char *mediumName, const char *codecName, Callback callback)
    : MediaSink(env), fReceiveBuffer(nullptr), fPacket(av_packet_alloc()),
      fMediumName(mediumName), fCodecName(codecName), fCallback(std::move(callback))
{
    fReceiveBuffer = new u_int8_t[SINK_RECEIVE_BUFFER_SIZE + AV_INPUT_BUFFER_PADDING_SIZE];
    memcpy(fReceiveBuffer, startCode4, sizeof(startCode4));
    memset(fReceiveBuffer + SINK_RECEIVE_BUFFER_SIZE, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    fH264OrH265 = (codecName != nullptr) && (strcmp(codecName, "H264") == 0 || strcmp(codecName, "H265") == 0);
}

StreamSink::~StreamSink()
{
    av_packet_free(&fPacket);
    delete[] fReceiveBuffer;
}

void StreamSink::afterGettingFrame(void* clientData, unsigned frameSize, unsigned numTruncatedBytes,
    struct timeval presentationTime, unsigned durationInMicroseconds)
{
    StreamSink* sink = static_cast<StreamSink*>(clientData);
    sink->afterGettingFrame(frameSize, numTruncatedBytes, presentationTime, durationInMicroseconds);
}

void StreamSink::afterGettingFrame(unsigned frameSize, unsigned numTruncatedBytes,
    struct timeval presentationTime, unsigned durationInMicroseconds)
{
#ifdef _DEBUG
    printDebugInfo(frameSize, numTruncatedBytes, presentationTime, durationInMicroseconds);
    envir() << "\n";
#else
    (void)numTruncatedBytes;
    (void)durationInMicroseconds;
#endif

    if (frameSize > 0 && fPacket != nullptr && fCallback)
    {
        uint8_t* buffer = fReceiveBuffer + 4;
        memset(buffer + frameSize, 0, AV_INPUT_BUFFER_PADDING_SIZE);
        if (fH264OrH265)
        {
            bool hasStart4 = (frameSize >= sizeof(startCode4) && memcmp(buffer, startCode4, sizeof(startCode4)) == 0);
            bool hasStart3 = (frameSize >= sizeof(startCode3) && memcmp(buffer, startCode3, sizeof(startCode3)) == 0);
            if (!hasStart4 && !hasStart3)
            {
                buffer -= 4;
                frameSize += 4;
            }
        }
        av_packet_unref(fPacket);
        fPacket->data = buffer;
        fPacket->size = static_cast<int>(frameSize);
        fPacket->pts = static_cast<int64_t>(presentationTime.tv_sec) * 1000 + presentationTime.tv_usec / 1000;
        fPacket->dts = AV_NOPTS_VALUE;
        fCallback(fPacket);
        fPacket->data = nullptr;
        fPacket->size = 0;
    }

    if (!continuePlaying())
        onSourceClosure(this);
}

void StreamSink::printDebugInfo(unsigned frameSize, unsigned numTruncatedBytes,
    struct timeval presentationTime, unsigned durationInMicroseconds)
{
    (void)durationInMicroseconds;
    envir() << fMediumName << "/" << fCodecName << ":\tReceived " << frameSize << " bytes";
    if (numTruncatedBytes > 0) envir() << " (with " << numTruncatedBytes << " bytes truncated)";
    char uSecsStr[6 + 1]; // used to output the 'microseconds' part of the presentation time
    snprintf(uSecsStr, sizeof(uSecsStr), "%06u", static_cast<unsigned>(presentationTime.tv_usec));
    envir() << ".\tPresentation time: " << static_cast<int>(presentationTime.tv_sec) << "." << uSecsStr;
}

Boolean StreamSink::continuePlaying()
{
    if (fSource == NULL)
        return False;

    fSource->getNextFrame(fReceiveBuffer + 4, SINK_RECEIVE_BUFFER_SIZE - 4, afterGettingFrame, this, onSourceClosure, this);
    return True;
}

SessionStreamSink *SessionStreamSink::createNew(UsageEnvironment &env, MediaSubsession &subsession, Callback callback)
{
    return new SessionStreamSink(env, subsession, std::move(callback));
}

SessionStreamSink::SessionStreamSink(UsageEnvironment &env, MediaSubsession &subsession, Callback callback)
    : StreamSink(env, subsession.mediumName(), subsession.codecName(), std::move(callback)), fSubsession(subsession) {}

void SessionStreamSink::printDebugInfo(unsigned frameSize, unsigned numTruncatedBytes, timeval presentationTime, unsigned durationInMicroseconds)
{
    StreamSink::printDebugInfo(frameSize, numTruncatedBytes, presentationTime, durationInMicroseconds);
    if (fSubsession.rtpSource() != NULL && !fSubsession.rtpSource()->hasBeenSynchronizedUsingRTCP())
    {
        envir() << "!"; // mark the debugging output to indicate that this presentation time is not RTCP-synchronized
    }
    envir() << "\tNormal play time: " << fSubsession.getNormalPlayTime(presentationTime);
}

HTTPSink::HTTPSink(Callback onFrame) : onFrame(std::move(onFrame)), fPacket(av_packet_alloc()),
    startMatcher{ std::vector<uint8_t>(jpegStartCode, jpegStartCode + sizeof(jpegStartCode)) },
    endMatcher{ std::vector<uint8_t>(jpegEndCode, jpegEndCode + sizeof(jpegEndCode)) } {}

HTTPSink::~HTTPSink()
{
    av_packet_free(&fPacket);
}

void HTTPSink::setBoundary(const std::string& boundary)
{
#ifdef _DEBUG
    printf("MJPEG stream boundary: %s\n", boundary.c_str());
#endif
    boundaryMatcher = Matcher<uint8_t>(std::vector<uint8_t>(boundary.data(), boundary.data() + boundary.size()));
}

bool HTTPSink::writeData(const uint8_t* data, size_t size)
{
#ifdef _DEBUG
    printf("video/mjpeg:\tReceived %zu bytes.\n", size);
#endif

    if (data == nullptr || size == 0)
        return false;

    if (size > HTTP_RECEIVE_BUFFER_SIZE || buffer.size() > HTTP_RECEIVE_BUFFER_SIZE - size)
    {
        fprintf(stderr, "Received data had overflowed by %zu bytes\n",
            buffer.size() + size - HTTP_RECEIVE_BUFFER_SIZE);
        buffer.clear();
        return false;
    }

    buffer.insert(buffer.end(), data, data + size);

    constexpr size_t npos = static_cast<size_t>(-1);
    bool emittedAny = false;

    while (!buffer.empty())
    {
        boundaryMatcher.reset();
        startMatcher.reset();
        endMatcher.reset();

        size_t start = npos;
        size_t end = npos;
        size_t i = 0;

        while (i < buffer.size())
        {
            uint8_t byte = buffer[i];
            if (start == npos)
            {
                if (startMatcher.match(byte))
                {
                    start = i + 1 - startMatcher.size();
                }
            }
            else if (endMatcher.match(byte))
            {
                end = i + 1;
                break;
            }
            if (boundaryMatcher.match(byte))
            {
                buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(i + 1));
                start = npos;
                startMatcher.reset();
                endMatcher.reset();
                boundaryMatcher.reset();
                i = 0;
                continue;
            }
            i++;
        }

        if (start != npos && end != npos)
        {
            size_t frameLen = end - start;
            if (fPacket != nullptr && onFrame && frameLen <= static_cast<size_t>(INT_MAX))
            {
                av_packet_unref(fPacket);
                if (av_new_packet(fPacket, static_cast<int>(frameLen)) == 0)
                {
                    memcpy(fPacket->data, buffer.data() + start, frameLen);
                    fPacket->pts = AV_NOPTS_VALUE;
                    fPacket->dts = AV_NOPTS_VALUE;
                    onFrame(fPacket);
                    av_packet_unref(fPacket);
                    emittedAny = true;
                }
            }
            buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(end));
            continue;
        }

        if (start != npos)
        {
            if (start > 0)
                buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(start));
        }
        else
        {
            size_t maxMarker = (std::max)(boundaryMatcher.size(), startMatcher.size());
            size_t keep = maxMarker > 0 ? maxMarker - 1 : 0;
            if (buffer.size() > keep)
                buffer.erase(buffer.begin(), buffer.end() - static_cast<std::ptrdiff_t>(keep));
        }
        break;
    }

    return emittedAny;
}
