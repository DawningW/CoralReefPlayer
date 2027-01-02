#include "StreamPuller.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <regex>
#include <unordered_map>
#ifdef __EMSCRIPTEN__
#include <strings.h>
#include <emscripten.h>
#include <emscripten/fetch.h>
#endif
#include "SimpleRTPSource.hh"
#include "H264VideoRTPSource.hh" // for parseSPropParameterSets
#include "MPEG4LATMAudioRTPSource.hh" // for parseGeneralConfigStr
#include "MPEG2IndexFromTransportStream.hh" // for TRANSPORT_PACKET_SIZE
#include "MPEG2TransportStreamParser.hh" // internal header for PIDState_STREAM and StreamType
#include "H264VideoStreamFramer.hh"
#include "H265VideoStreamFramer.hh"
#include "Base64.hh"
#ifndef __EMSCRIPTEN__
#define CPPHTTPLIB_RECV_BUFSIZ size_t(32768u)
#include "httplib.h"
#endif
#include "StreamSink.h"

#ifdef _DEBUG
#define LOG_LEVEL 1
#else
#define LOG_LEVEL 0
#endif
#define DEFAULT_TIMEOUT_MS 1000

static const std::string USER_AGENT = std::string("CoralReefPlayer/") + crp_version_str();
static const unsigned MAX_TS_FRAME_SIZE = 7 * TRANSPORT_PACKET_SIZE;

static std::string safeHwDevice(const Option& option)
{
    const void* nul = memchr(option.video.hw_device, '\0', sizeof(option.video.hw_device));
    size_t len = nul ? static_cast<size_t>(static_cast<const char*>(nul) - option.video.hw_device)
                     : sizeof(option.video.hw_device);
    return std::string(option.video.hw_device, len);
}

class OurRTSPClient : public RTSPClient
{
public:
    static OurRTSPClient* createNew(UsageEnvironment& env, char const* rtspURL, int verbosityLevel = 0,
        char const* applicationName = NULL, portNumBits tunnelOverHTTPPortNum = 0, int socketNumToServer = -1)
    {
        return new OurRTSPClient(env, rtspURL, verbosityLevel, applicationName, tunnelOverHTTPPortNum, socketNumToServer);
    }

protected:
    using RTSPClient::RTSPClient;

public:
    StreamPuller* parent = nullptr;
};

class MPEG2TransportStreamSource : public SimpleRTPSource
{
public:
    static MPEG2TransportStreamSource* createNew(UsageEnvironment& env, Groupsock* RTPgs,
        unsigned char rtpPayloadFormat, unsigned rtpTimestampFrequency = 90000)
    {
        return new MPEG2TransportStreamSource(env, RTPgs, rtpPayloadFormat, rtpTimestampFrequency, "video/MP2T", 0, False);
    }

protected:
    using SimpleRTPSource::SimpleRTPSource;

public:
    virtual unsigned maxFrameSize() const
    {
        // Must specify maxFrameSize, or fCurParserIndex + numBytesNeeded > BANK_SIZE never becomes true
        // causing StreamParser can't swap bank and run out of memory eventually.
        // http://lists.live555.com/pipermail/live-devel/2021-March/021907.html
        return MAX_TS_FRAME_SIZE;
    }
};

StreamPuller::StreamPuller()
    : protocol(CRP_UNKNOWN), option{}, userData(nullptr),
      stopRequested(true), running(false), stoppingInProgress(false), workerThreadId{},
      hasAuth(false), authUseMD5(false),
      watchExit(1), watchAvailable(0),
      activeScheduler(nullptr), stopTrigger(0), stopTriggerFired(false),
#ifndef __EMSCRIPTEN__
      activeHttpClient(nullptr),
#endif
      scheduler(nullptr), environment(nullptr), rtspClient(nullptr),
      session(nullptr), subsession(nullptr), iter(nullptr), demuxer(nullptr),
      livenessCheckTask(nullptr), videoDecoder(nullptr), audioDecoder(nullptr),
      videoExtraDataSent(false), audioExtraDataSent(false)
{
    videoCallback = [this](AVPacket* packet)
    {
        noteLiveness();
        if (stopRequested.load() || videoDecoder == nullptr)
            return;

        auto onFrame = [this](const Frame& frame, std::shared_ptr<void> owner) {
            if (stopRequested.load())
                return;
            if (!videoExtraDataSent)
            {
                videoExtraDataSent = true;
                int size = 0;
                const uint8_t* extraData = videoDecoder->getExtraData(size);
                if (extraData && size > 0)
                {
                    EventData eventData{};
                    eventData.extra_data.data = extraData;
                    eventData.extra_data.size = size;
                    callback.invokeSync(CRP_EV_VIDEO_EXTRADATA, &eventData, userData);
                }
            }
            if (!stopRequested.load())
            {
                callback.invokeWithOwner(std::move(owner), CRP_EV_NEW_FRAME,
                                         const_cast<Frame*>(&frame), userData);
            }
        };

        videoDecoder->processPacket(packet, onFrame);
    };

    audioCallback = [this](AVPacket* packet)
    {
        noteLiveness();
        if (stopRequested.load() || audioDecoder == nullptr)
            return;

        auto onFrame = [this](Frame* frame) {
            if (stopRequested.load())
                return;
            if (!audioExtraDataSent)
            {
                audioExtraDataSent = true;
                int size = 0;
                const uint8_t* extraData = audioDecoder->getExtraData(size);
                if (extraData && size > 0)
                {
                    EventData eventData{};
                    eventData.extra_data.data = extraData;
                    eventData.extra_data.size = size;
                    callback.invokeSync(CRP_EV_AUDIO_EXTRADATA, &eventData, userData);
                }
            }
            if (!stopRequested.load())
            {
                // Synchronized calls are required to ensure proper processing
                // because multiple frames of audio data may be received simultaneously.
                callback.invokeSync(CRP_EV_NEW_AUDIO, frame, userData);
            }
        };

        audioDecoder->processPacket(packet, onFrame);
    };
}

StreamPuller::~StreamPuller()
{
    stop();
}

void StreamPuller::authenticate(const char* username, const char* password, bool useMD5)
{
    std::lock_guard<CRPMutex> lock(apiMutex);
    authUsername = username ? username : "";
    authPassword = password ? password : "";
    authUseMD5 = useMD5;
    hasAuth = true;
}

bool StreamPuller::start(const char* url, const Option* option, Callback cb, void* userData)
{
    if (url == nullptr)
        return false;

    std::string newUrl(url);
    Protocol newProtocol = parseUrl(newUrl);
    if (newProtocol == CRP_UNKNOWN)
        return false;

    Option newOption = (option != nullptr) ? *option : Option{};
    if (newOption.timeout == 0)
        newOption.timeout = DEFAULT_TIMEOUT_MS;

    CRPThread finishedThread;
    {
        std::unique_lock<CRPMutex> lock(apiMutex);
        if (stoppingInProgress)
        {
            if (callback.isOnCallbackThread() ||
                (workerThreadId != CRPThreadId() && crp_current_thread_id() == workerThreadId))
                return false;
            stateCv.wait(lock, [this] { return !stoppingInProgress; });
        }
        if (running)
            return false;
        if (thread.joinable())
        {
            finishedThread = std::move(thread);
            workerThreadId = CRPThreadId();
        }
    }
    if (finishedThread.joinable())
        finishedThread.join();

    bool startFailed = false;
    {
        std::lock_guard<CRPMutex> lock(apiMutex);
        if (running || stoppingInProgress)
            return false;

        this->url = std::move(newUrl);
        this->protocol = newProtocol;
        this->option = newOption;
        this->userData = userData;
        this->callback.setCallback(std::move(cb));
        this->callback.ensureStarted();

        if (!startLocked())
        {
            stoppingInProgress = true;
            startFailed = true;
        }
    }
    if (startFailed)
    {
        callback.finish();
        {
            std::lock_guard<CRPMutex> lock(apiMutex);
            stoppingInProgress = false;
            stateCv.notify_all();
        }
        return false;
    }
    return true;
}

bool StreamPuller::restart()
{
    {
        std::lock_guard<CRPMutex> lock(apiMutex);
        if (protocol == CRP_UNKNOWN)
            return false;
        if (workerThreadId != CRPThreadId() && crp_current_thread_id() == workerThreadId)
            return false;
    }

    stop();

    bool startFailed = false;
    {
        std::lock_guard<CRPMutex> lock(apiMutex);
        if (running || stoppingInProgress || protocol == CRP_UNKNOWN)
            return false;

        callback.ensureStarted();
        if (!startLocked())
        {
            stoppingInProgress = true;
            startFailed = true;
        }
    }
    if (startFailed)
    {
        callback.finish();
        {
            std::lock_guard<CRPMutex> lock(apiMutex);
            stoppingInProgress = false;
            stateCv.notify_all();
        }
        return false;
    }
    return true;
}

void StreamPuller::signalStop()
{
    stopRequested.store(true);
    {
        std::lock_guard<CRPMutex> lock(controlMutex);
        if (activeScheduler != nullptr && stopTrigger != 0 && !stopTriggerFired)
        {
            stopTriggerFired = true;
            activeScheduler->triggerEvent(stopTrigger, this);
        }
#ifndef __EMSCRIPTEN__
        if (activeHttpClient != nullptr)
        {
            activeHttpClient->stop();
        }
#endif
    }
}

void StreamPuller::stop()
{
    CRPThread toJoin;
    Callback stopCb;
    void* stopUserData = nullptr;
    bool shouldEmitStop = false;

    {
        std::unique_lock<CRPMutex> lock(apiMutex);
        if (workerThreadId != CRPThreadId() && crp_current_thread_id() == workerThreadId)
        {
            lock.unlock();
            signalStop();
            return;
        }
        if (stoppingInProgress)
        {
            if (callback.isOnCallbackThread())
            {
                lock.unlock();
                signalStop();
                return;
            }
            stateCv.wait(lock, [this] { return !stoppingInProgress; });
            lock.unlock();
            callback.waitForRetiredWorkers();
            return;
        }
        if (!running)
        {
            if (thread.joinable())
            {
                toJoin = std::move(thread);
                workerThreadId = CRPThreadId();
            }
            lock.unlock();
            if (toJoin.joinable())
                toJoin.join();
            callback.waitForRetiredWorkers();
            return;
        }

        running = false;
        stoppingInProgress = true;
        stopCb = callback.copyCallback();
        stopUserData = userData;
        shouldEmitStop = true;
        toJoin = std::move(thread);
        workerThreadId = CRPThreadId();
    }

    signalStop();

    if (toJoin.joinable())
        toJoin.join();

    callback.finish();

    delete videoDecoder;
    videoDecoder = nullptr;
    delete audioDecoder;
    audioDecoder = nullptr;
    videoExtraDataSent = false;
    audioExtraDataSent = false;

    {
        std::lock_guard<CRPMutex> lock(apiMutex);
        stoppingInProgress = false;
        stateCv.notify_all();
    }

    if (shouldEmitStop && stopCb)
    {
        stopCb(CRP_EV_STOP, nullptr, stopUserData);
    }
}

bool StreamPuller::startLocked()
{
    videoDecoder = nullptr;
    audioDecoder = nullptr;
    videoExtraDataSent = false;
    audioExtraDataSent = false;
    stopRequested.store(false);
    workerThreadId = CRPThreadId();

    try
    {
        if (protocol == CRP_RTSP)
            thread = CRPThread(&StreamPuller::runRTSP, this);
        else if (protocol == CRP_SDP)
            thread = CRPThread(&StreamPuller::runSDP, this);
        else if (protocol == CRP_RTP)
            thread = CRPThread(&StreamPuller::runRTP, this);
        else if (protocol == CRP_HTTP)
            thread = CRPThread(&StreamPuller::runHTTP, this);
    }
    catch (const std::exception&)
    {
        stopRequested.store(true);
        return false;
    }

    if (!thread.joinable())
    {
        stopRequested.store(true);
        return false;
    }

    workerThreadId = thread.get_id();
    running = true;
    return true;
}

void StreamPuller::stopTriggerHandler(void* clientData)
{
    StreamPuller* self = static_cast<StreamPuller*>(clientData);
    self->watchExit = 1;
    self->watchAvailable = 1;
}

EventTriggerId StreamPuller::registerStopTrigger(TaskScheduler* sched)
{
    watchExit = 0;
    watchAvailable = 0;
    EventTriggerId trigger = sched->createEventTrigger(&StreamPuller::stopTriggerHandler);
    std::lock_guard<CRPMutex> lock(controlMutex);
    if (stopRequested.load())
    {
        watchExit = 1;
        watchAvailable = 1;
    }
    else
    {
        activeScheduler = sched;
        stopTrigger = trigger;
        stopTriggerFired = false;
    }
    return trigger;
}

void StreamPuller::unregisterStopTrigger(TaskScheduler* sched, EventTriggerId trigger)
{
    {
        std::lock_guard<CRPMutex> lock(controlMutex);
        activeScheduler = nullptr;
        stopTrigger = 0;
        stopTriggerFired = false;
    }
    if (trigger != 0)
        sched->deleteEventTrigger(trigger);
}

void StreamPuller::runRTSP()
{
    scheduler = BasicTaskScheduler::createNew();
    environment = BasicUsageEnvironment::createNew(*scheduler);
    EventTriggerId trigger = registerStopTrigger(scheduler);
    rtspClient = OurRTSPClient::createNew(*environment, url.c_str(), LOG_LEVEL, USER_AGENT.c_str());
    session = NULL;
    subsession = NULL;
    iter = NULL;
    demuxer = NULL;
    livenessCheckTask = NULL;

    if (!watchExit)
    {
        callback.invokeSync(CRP_EV_START, nullptr, userData);
    }

    if (!watchExit && !stopRequested.load())
    {
        static_cast<OurRTSPClient*>(rtspClient)->parent = this;
        bool useAuth = false;
        std::string user, pass;
        bool md5 = false;
        {
            std::lock_guard<CRPMutex> lock(apiMutex);
            useAuth = hasAuth;
            user = authUsername;
            pass = authPassword;
            md5 = authUseMD5;
        }
        Authenticator localAuth(user.c_str(), pass.c_str(), md5);
        rtspClient->sendDescribeCommand([](RTSPClient* client, int resultCode, char* resultString)
            {
                static_cast<OurRTSPClient*>(client)->parent->continueAfterDESCRIBE(client, resultCode, resultString);
                delete[] resultString;
            }, useAuth ? &localAuth : NULL);
        environment->taskScheduler().doEventLoop(&watchExit);
    }

    shutdownStream(rtspClient);
    unregisterStopTrigger(scheduler, trigger);
    environment->reclaim();
    environment = NULL;
    delete scheduler;
    scheduler = NULL;
}

static bool parseSDP(const std::string& url, std::string& sdp)
{
    size_t pos = url.find("://");
    if (pos == std::string::npos || pos == 0)
        return false;

    std::string schema = url.substr(0, pos);
    std::string payload = url.substr(pos + 3);
    if (payload.empty())
        return false;

    if (schema == "sdp+base64")
    {
        unsigned dataSize = 0;
        unsigned char* data = base64Decode(payload.c_str(), static_cast<unsigned>(payload.length()), dataSize, true);
        if (data == nullptr || dataSize == 0)
        {
            delete[] data;
            sdp.clear();
            return false;
        }
        sdp.assign(reinterpret_cast<const char*>(data), dataSize);
        delete[] data;
    }
    else if (schema == "sdp")
    {
        sdp = std::move(payload);
    }
    else
    {
        sdp.clear();
        return false;
    }
    return !sdp.empty();
}

void StreamPuller::runSDP()
{
    std::string sdp;
    if (!parseSDP(url, sdp))
    {
        fprintf(stderr, "Invalid SDP description: %s\n", url.c_str());
        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        return;
    }

    scheduler = BasicTaskScheduler::createNew();
    environment = BasicUsageEnvironment::createNew(*scheduler);
    EventTriggerId trigger = registerStopTrigger(scheduler);
    rtspClient = NULL;
    session = NULL;
    subsession = NULL;
    iter = NULL;
    demuxer = NULL;
    livenessCheckTask = NULL;

    if (!watchExit)
    {
        callback.invokeSync(CRP_EV_START, nullptr, userData);
    }
    if (!watchExit && !stopRequested.load())
    {
        continueAfterDESCRIBE(NULL, 0, sdp.c_str());
        if (!watchExit && !stopRequested.load())
        {
            environment->taskScheduler().doEventLoop(&watchExit);
        }
    }

    shutdownStream(NULL);
    unregisterStopTrigger(scheduler, trigger);
    environment->reclaim();
    environment = NULL;
    delete scheduler;
    scheduler = NULL;
}

static bool parseRTPUrl(const std::string& url, std::string& host, int& port)
{
    static const std::regex regex(R"(rtp://(\[[^\]]+\]|[^:/]+):(\d+))");
    std::smatch match;
    if (!std::regex_match(url, match, regex))
        return false;

    try
    {
        int parsedPort = std::stoi(match[2].str());
        if (parsedPort < 1 || parsedPort > 65535)
            return false;
        host = match[1].str();
        if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
            host = host.substr(1, host.size() - 2);
        port = parsedPort;
        return !host.empty();
    }
    catch (const std::exception&)
    {
        return false;
    }
}

void StreamPuller::runRTP()
{
    std::string host;
    int port = 0;
    if (!parseRTPUrl(url, host, port))
    {
        fprintf(stderr, "Invalid RTP multicast url: %s\n", url.c_str());
        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        return;
    }

    scheduler = BasicTaskScheduler::createNew();
    environment = BasicUsageEnvironment::createNew(*scheduler);
    EventTriggerId trigger = registerStopTrigger(scheduler);
    rtspClient = NULL;
    session = NULL;
    subsession = NULL;
    iter = NULL;
    demuxer = NULL;
    livenessCheckTask = NULL;

    if (!watchExit)
    {
        callback.invokeSync(CRP_EV_START, nullptr, userData);
    }

    if (!watchExit && !stopRequested.load())
    {
#if ANDROID || __OHOS__
        // Android and HarmonyOS can't receive multicast from all interfaces at the same time
        // So we have to specify one, usually the "wlan0" interface
        ReceivingInterfaceAddr = ourIPv4Address(*environment);
        memcpy(ReceivingInterfaceAddr6.s6_addr, ourIPv6Address(*environment), sizeof(ipv6AddressBits));
#endif
        NetAddressList sessionAddresses(host.c_str());
        if (sessionAddresses.numAddresses() == 0)
        {
            *environment << "Failed to resolve RTP address: " << host.c_str() << "\n";
            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        }
        else
        {
            struct sockaddr_storage sessionAddress{};
            copyAddress(sessionAddress, sessionAddresses.firstAddress());
            Port rtpPort(static_cast<portNumBits>(port));

            {
                Groupsock rtpSocket(*environment, sessionAddress, rtpPort, 1);
                if (rtpSocket.socketNum() < 0)
                {
                    *environment << "Failed to create RTP socket\n";
                    callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                }
                else
                {
                    unsigned char payloadType = 0;
                    bool gotValidPacket = false;
                    FramedSource* source = NULL;
                    MediaSink* sink = NULL;

                    while (!watchExit && !stopRequested.load() && !gotValidPacket)
                    {
                        unsigned char packet[1500];
                        unsigned packetSize = 0;
                        struct sockaddr_storage fromAddress{};
                        *environment << "Waiting for first RTP packet to determine payload type...\n";

                        if (watchExit || stopRequested.load())
                            break;
                        watchAvailable = 0;

                        environment->taskScheduler().setBackgroundHandling(rtpSocket.socketNum(), SOCKET_READABLE,
                            [](void* clientData, int /*mask*/)
                            {
                                static_cast<StreamPuller*>(clientData)->watchAvailable = 1;
                            }, this);
                        environment->taskScheduler().doEventLoop(&watchAvailable);
                        environment->taskScheduler().disableBackgroundHandling(rtpSocket.socketNum());

                        if (watchExit || stopRequested.load())
                            break;

                        if (!rtpSocket.handleRead(packet, sizeof(packet), packetSize, fromAddress))
                        {
                            *environment << "Failed to read RTP packet\n";
                            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                            break;
                        }

                        if (packetSize < 12 || (packet[0] >> 6) != 2)
                        {
                            *environment << "Ignoring invalid RTP packet (size=" << packetSize << ")\n";
                            continue;
                        }

                        payloadType = packet[1] & 0x7F;
                        gotValidPacket = true;
                    }

                    if (gotValidPacket && !watchExit && !stopRequested.load())
                    {
                        bool ready = false;
                        if (payloadType == 33)
                        {
                            source = MPEG2TransportStreamSource::createNew(*environment, &rtpSocket, payloadType);
                            demuxer = MPEG2TransportStreamDemux::createNew(*environment, source,
                                [](PIDState_STREAM* pidState, StreamType& streamType, void* clientData)
                                {
                                    static_cast<StreamPuller*>(clientData)->createTransportStream(pidState, streamType);
                                }, this,
                                [](void* clientData)
                                {
                                    static_cast<StreamPuller*>(clientData)->demuxer = NULL;
                                }, this);
                            ready = (source != NULL && demuxer != NULL);
                        }
                        else if (payloadType >= 96 && payloadType <= 99)
                        {
                            source = H264VideoRTPSource::createNew(*environment, &rtpSocket, payloadType);

                            const char* codecName = "H264"; // only support H.264 now
                            videoDecoder = VideoDecoder::createNew(codecName,
                                static_cast<Format>(option.video.format), option.video.width, option.video.height, safeHwDevice(option));
                            videoExtraDataSent = false;
                            if (videoDecoder == nullptr)
                            {
                                *environment << "Failed to create H264 video decoder\n";
                                callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                            }
                            else
                            {
                                sink = StreamSink::createNew(*environment, "video", codecName, videoCallback);
                                *environment << "Created a video data sink for the RTP stream\n";
                                sink->startPlaying(*source, NULL, NULL);
                                ready = true;
                            }
                        }
                        else
                        {
                            *environment << "Unknown or unsupported RTP payload type: " << static_cast<int>(payloadType) << "\n";
                            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                        }

                        if (ready)
                        {
                            *environment << "Detected RTP payload type: " << source->MIMEtype()
                                         << " (" << static_cast<int>(payloadType) << ")\n";
                            callback.invokeSync(CRP_EV_PLAYING, nullptr, userData);
                            if (!watchExit && !stopRequested.load())
                            {
                                environment->taskScheduler().doEventLoop(&watchExit);
                            }
                        }

                        if (livenessCheckTask != NULL)
                        {
                            environment->taskScheduler().unscheduleDelayedTask(livenessCheckTask);
                        }
                        Medium::close(sink);
                        Medium::close(demuxer);
                        demuxer = NULL;
                        Medium::close(source);
                    }
                }
            } // rtpSocket destroyed BEFORE environment->reclaim() and delete scheduler
        }
    }

    unregisterStopTrigger(scheduler, trigger);
    environment->reclaim();
    environment = NULL;
    delete scheduler;
    scheduler = NULL;
}

static std::string parseBoundary(const char* contentType)
{
    /*
     * 在标准实现中，header 条目为 Content-Type: multipart/x-mixed-replace; boundary="boundaryValue"
     * 但在某些实现中，会有以下情况：
     * 1. 双引号消失：boundary=boundaryValue
     * 2. 多出分隔符：boundary="--boundaryValue"
     * 3. 其他
     * 此处提取的是最纯粹的 boundaryValue 部分
     *
     * JPEG 图片间标准实现的分隔符为 --boundaryValue
     * 为了防止某些实现中，--消失，本实现仅匹配 boundaryValue
     */
    if (contentType == nullptr)
        return "";
    static const std::regex regex(R"===(boundary="?(?:--)?([^\s";]+)"?)===", std::regex::icase);
    std::cmatch match;
    if (std::regex_search(contentType, match, regex))
    {
        return match[1].str();
    }
    return "";
}

void StreamPuller::runHTTP()
{
    scheduler = NULL;
    environment = NULL;

#ifndef __EMSCRIPTEN__
    static const std::regex urlRegex(R"(([a-zA-Z]+:\/\/[^/]*)(\/?.*))");
    std::string host, path;
    httplib::Client* localClient = nullptr;
    try
    {
        std::smatch m;
        if (!std::regex_match(url, m, urlRegex) || m[1].str().empty())
        {
            fprintf(stderr, "Invalid HTTP url: %s\n", url.c_str());
            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
            return;
        }
        host = m[1].str();
        path = m[2].str();
        if (path.empty()) path = "/";
        localClient = new httplib::Client(host);
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "Failed to create HTTP client: %s\n", e.what());
        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        return;
    }

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    localClient->enable_server_certificate_verification(false);
#endif
    localClient->set_follow_location(true);
    localClient->set_default_headers({
        {"User-Agent", USER_AGENT}
    });
    if (option.timeout > 0)
    {
        time_t sec = static_cast<time_t>(option.timeout / 1000);
        time_t usec = static_cast<time_t>((option.timeout % 1000) * 1000);
        localClient->set_connection_timeout(sec, usec);
        localClient->set_read_timeout(sec, usec);
        localClient->set_write_timeout(sec, usec);
    }

    {
        std::lock_guard<CRPMutex> lock(apiMutex);
        if (hasAuth)
        {
            localClient->set_basic_auth(authUsername, authPassword);
        }
    }

    bool alreadyStopped = false;
    {
        std::lock_guard<CRPMutex> lock(controlMutex);
        if (stopRequested.load())
        {
            alreadyStopped = true;
        }
        else
        {
            activeHttpClient = localClient;
        }
    }

    if (!alreadyStopped)
    {
        callback.invokeSync(CRP_EV_START, nullptr, userData);

        if (!stopRequested.load())
        {
            std::string errorBody;
            bool decoderInitFailed = false;
            HTTPSink sink(videoCallback);
#ifdef _DEBUG
            printf("> GET %s\n", url.c_str());
#endif
            httplib::Result res = localClient->Get(path,
                [&](const httplib::Response& rep)
                {
                    if (stopRequested.load())
                        return false;

#ifdef _DEBUG
                    printf("< %d %s\n", rep.status, rep.reason.c_str());
                    for (auto& header : rep.headers)
                    {
                        printf("< %s: %s\n", header.first.c_str(), header.second.c_str());
                    }
#endif
                    std::string boundary;
                    if (rep.has_header("Content-Type"))
                    {
                        std::string contentType = rep.get_header_value("Content-Type");
                        boundary = parseBoundary(contentType.c_str());
                    }
                    if (!boundary.empty())
                    {
                        sink.setBoundary(boundary);
                        videoDecoder = VideoDecoder::createNew("JPEG",
                            static_cast<Format>(option.video.format), option.video.width, option.video.height, safeHwDevice(option));
                        videoExtraDataSent = false;
                        if (videoDecoder == nullptr)
                        {
                            fprintf(stderr, "Failed to create JPEG video decoder.\n");
                            decoderInitFailed = true;
                            return false;
                        }
                        callback.invokeSync(CRP_EV_PLAYING, nullptr, userData);
                    }
                    return !stopRequested.load();
                },
                [&](const char* data, size_t length)
                {
                    if (stopRequested.load())
                        return false;

                    if (videoDecoder == nullptr)
                    {
                        static constexpr size_t MAX_ERROR_BODY_SIZE = 64 * 1024;
                        if (errorBody.size() < MAX_ERROR_BODY_SIZE)
                        {
                            size_t toAppend = (std::min)(length, MAX_ERROR_BODY_SIZE - errorBody.size());
                            errorBody.append(data, toAppend);
                        }
                        return !stopRequested.load();
                    }
                    sink.writeData(reinterpret_cast<const uint8_t*>(data), length);
                    return !stopRequested.load();
                });

            if (!stopRequested.load())
            {
                if (decoderInitFailed)
                {
                    callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                }
                else if (res.error() == httplib::Error::Success)
                {
                    if (videoDecoder != nullptr)
                    {
                        callback.invokeSync(CRP_EV_END, nullptr, userData);
                    }
                    else
                    {
                        fprintf(stderr, "Invalid response with status %d %s:\n", res.value().status, res.value().reason.c_str());
                        fputs(errorBody.c_str(), stderr);
                        fputc('\n', stderr);
                        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                    }
                }
                else if (res.error() != httplib::Error::Canceled)
                {
                    fprintf(stderr, "Request failed: %s\n", httplib::to_string(res.error()).c_str());
                    callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
                }
            }
        }
    }

    {
        std::lock_guard<CRPMutex> lock(controlMutex);
        activeHttpClient = nullptr;
    }
    delete localClient;
#else
    callback.invokeSync(CRP_EV_START, nullptr, userData);
    if (stopRequested.load())
        return;

    std::string usernameCopy;
    std::string passwordCopy;
    bool useAuth = false;
    {
        std::lock_guard<CRPMutex> lock(apiMutex);
        if (hasAuth)
        {
            useAuth = true;
            usernameCopy = authUsername;
            passwordCopy = authPassword;
        }
    }

    struct FetchData {
        bool cancelled;
        StreamPuller* puller;
        std::string body;
        HTTPSink sink;
        emscripten_fetch_t* fetch;
    } data = { false, this, std::string(), HTTPSink(videoCallback), NULL };
    emscripten_fetch_attr_t attr;
    emscripten_fetch_attr_init(&attr);
    strcpy(attr.requestMethod, "GET");
    attr.userData = &data;
    attr.onsuccess = [](emscripten_fetch_t* fetch)
        {
            FetchData* data = (FetchData*) fetch->userData;
            if (!data->cancelled && !data->puller->stopRequested.load())
            {
                if (data->puller->videoDecoder != nullptr)
                {
                    data->puller->callback.invokeSync(CRP_EV_END, nullptr, data->puller->userData);
                }
                else
                {
                    fprintf(stderr, "Invalid response with status %d %s:\n", fetch->status, fetch->statusText);
                    fputs(data->body.c_str(), stderr);
                    fputc('\n', stderr);
                    data->puller->callback.invokeSync(CRP_EV_ERROR, (void*) 0, data->puller->userData);
                }
            }
            data->cancelled = true;
        };
    attr.onerror = [](emscripten_fetch_t* fetch)
        {
            FetchData* data = (FetchData*) fetch->userData;
            if (!data->cancelled && !data->puller->stopRequested.load())
            {
                printf("Fetch failed: %d %s\n", fetch->status, fetch->statusText);
                data->puller->callback.invokeSync(CRP_EV_ERROR, (void*) 0, data->puller->userData);
                data->cancelled = true;
            }
        };
    attr.onprogress = [](emscripten_fetch_t* fetch)
        {
            FetchData* data = (FetchData*) fetch->userData;
            if (data->cancelled || data->puller->stopRequested.load())
                return;
            if (data->puller->videoDecoder == nullptr)
            {
                static constexpr size_t MAX_ERROR_BODY_SIZE = 64 * 1024;
                if (data->body.size() < MAX_ERROR_BODY_SIZE)
                {
                    size_t toAppend = (std::min)(static_cast<size_t>(fetch->numBytes), MAX_ERROR_BODY_SIZE - data->body.size());
                    data->body.append(fetch->data, toAppend);
                }
                return;
            }
            data->sink.writeData(reinterpret_cast<const uint8_t*>(fetch->data), static_cast<size_t>(fetch->numBytes));
        };
    attr.onreadystatechange = [](emscripten_fetch_t* fetch)
        {
            FetchData* data = (FetchData*) fetch->userData;
#ifdef _DEBUG
            printf("< Ready State: %d\n", fetch->readyState);
#endif
            if (fetch->readyState == 2) // HEADERS_RECEIVED
            {
#ifdef _DEBUG
                printf("< %d %s\n", fetch->status, fetch->statusText);
#endif
                std::string boundary;
                size_t headers_length = emscripten_fetch_get_response_headers_length(fetch);
                char* headers_str = new char[headers_length + 1];
                emscripten_fetch_get_response_headers(fetch, headers_str, headers_length + 1);
                char** headers = emscripten_fetch_unpack_response_headers(headers_str);
                for (char** header = headers; *header != NULL && *(header + 1) != NULL; header += 2)
                {
                    char* key = *header;
                    char* value = *(header + 1);
#ifdef _DEBUG
                    printf("< %s: %s\n", key, value);
#endif
                    if (strcasecmp(key, "Content-Type") == 0)
                    {
                        boundary = parseBoundary(value);
                    }
                }
                emscripten_fetch_free_unpacked_response_headers(headers);
                delete[] headers_str;
                if (!boundary.empty())
                {
                    Option& option = data->puller->option;
                    data->sink.setBoundary(boundary);
                    data->puller->videoDecoder = VideoDecoder::createNew("JPEG",
                        static_cast<Format>(option.video.format), option.video.width, option.video.height, safeHwDevice(option));
                    data->puller->videoExtraDataSent = false;
                    if (data->puller->videoDecoder != nullptr)
                    {
                        data->puller->callback.invokeSync(CRP_EV_PLAYING, nullptr, data->puller->userData);
                    }
                    else
                    {
                        fprintf(stderr, "Failed to create JPEG video decoder.\n");
                        if (!data->puller->stopRequested.load())
                        {
                            data->puller->callback.invokeSync(CRP_EV_ERROR, (void*) 0, data->puller->userData);
                        }
                        data->cancelled = true;
                    }
                }
            }
        };
    attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY | EMSCRIPTEN_FETCH_STREAM_DATA;
    if (useAuth)
    {
        attr.userName = usernameCopy.c_str();
        attr.password = passwordCopy.c_str();
    }
#ifdef _DEBUG
    printf("> %s %s\n", attr.requestMethod, url.c_str());
#endif
    data.fetch = emscripten_fetch(&attr, url.c_str());
#ifdef __EMSCRIPTEN_PTHREADS__
    emscripten_set_main_loop_arg([](void* arg)
    {
        FetchData* data = (FetchData*) arg;
        if (!data->cancelled && !data->puller->stopRequested.load())
            return;
        emscripten_fetch_close(data->fetch);
        emscripten_cancel_main_loop();
    }, &data, 0, true);
#else
    while (!data.cancelled && !stopRequested.load())
    {
        emfiber_pthread_yield();
    }
    emscripten_fetch_close(data.fetch);
#endif
#endif
}

void StreamPuller::shutdownStream(RTSPClient* client)
{
    if (environment == NULL)
        return;

    UsageEnvironment& env = *environment;

    if (livenessCheckTask != NULL)
    {
        env.taskScheduler().unscheduleDelayedTask(livenessCheckTask);
    }

    Boolean someSubsessionsWereActive = False;
    if (demuxer != NULL)
    {
        Medium::close(demuxer);
        demuxer = NULL;
        someSubsessionsWereActive = True;
    }

    if (session != NULL)
    {
        MediaSubsessionIterator subIter(*session);
        MediaSubsession* sub;

        while ((sub = subIter.next()) != NULL)
        {
            if (sub->sink != NULL)
            {
                Medium::close(sub->sink);
                sub->sink = NULL;
                if (sub->rtcpInstance() != NULL)
                {
                    sub->rtcpInstance()->setByeHandler(NULL, NULL);
                }
                someSubsessionsWereActive = True;
            }
        }

        if (client != NULL && someSubsessionsWereActive)
        {
            client->sendTeardownCommand(*session, NULL);
        }

        Medium::close(session);
        session = NULL;
    }

    delete iter;
    iter = NULL;
    subsession = NULL;

    if (client != NULL)
    {
        env << "Closing the stream\n";
        Medium::close(client);
        if (client == this->rtspClient)
            this->rtspClient = NULL;
    }
}

void StreamPuller::continueAfterDESCRIBE(RTSPClient* client, int resultCode, const char* resultString)
{
    UsageEnvironment& env = *environment;

    if (resultCode != 0)
    {
        env << "Failed to get a SDP description: " << (resultString ? resultString : "") << "\n";
        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        goto end;
    }
    {
        const char* sdpDescription = resultString ? resultString : "";
        env << "Got a SDP description:\n" << sdpDescription << "\n";

        session = MediaSession::createNew(env, sdpDescription);
        if (session == NULL)
        {
            env << "Failed to create a MediaSession object from the SDP description: " << env.getResultMsg() << "\n";
            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
            goto end;
        }
        else if (!session->hasSubsessions())
        {
            env << "This session has no media subsessions (i.e., no \"m=\" lines)\n";
            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
            goto end;
        }

        iter = new MediaSubsessionIterator(*session);
        setupNextSubsession(client);
        return;
    }

end:
    shutdownStream(client);
    watchExit = 1;
}

void StreamPuller::continueAfterSETUP(RTSPClient* client, int resultCode, char* resultString)
{
    UsageEnvironment& env = *environment;
    const char* mediumName;
    const char* codecName;

    if (resultCode != 0)
    {
        env << "Failed to set up the subsession: " << (resultString ? resultString : "") << "\n";
        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        goto end;
    }

    env << "Set up the subsession (";
    if (subsession->rtcpIsMuxed())
        env << "client port " << subsession->clientPortNum();
    else
        env << "client ports " << subsession->clientPortNum() << "-" << subsession->clientPortNum() + 1;
    env << ")\n";
    mediumName = subsession->mediumName();
    codecName = subsession->codecName();

    if (strcmp(codecName, "MP2T") == 0)
    {
        if (demuxer != NULL)
        {
            env << "MP2T demuxer already initialized, skipping additional MP2T track\n";
            goto end;
        }
        subsession->readSource()->setMaxFrameSize(MAX_TS_FRAME_SIZE); // See note in MPEG2TransportStreamSource::maxFrameSize()
        demuxer = MPEG2TransportStreamDemux::createNew(env, subsession->readSource(),
            [](PIDState_STREAM* pidState, StreamType& streamType, void* clientData)
            {
                static_cast<StreamPuller*>(clientData)->createTransportStream(pidState, streamType);
            }, this,
            [](void* clientData)
            {
                static_cast<StreamPuller*>(clientData)->demuxer = NULL;
            }, this);
    }
    else if (strcmp(mediumName, "video") == 0)
    {
        if (videoDecoder != nullptr)
        {
            env << "Video track already initialized, skipping additional video track: " << codecName << "\n";
            goto end;
        }

        videoDecoder = VideoDecoder::createNew(codecName,
            static_cast<Format>(option.video.format), option.video.width, option.video.height, safeHwDevice(option));
        videoExtraDataSent = false;
        if (videoDecoder == nullptr)
        {
            env << "Not support video codec: " << codecName << "\n";
            goto end;
        }

        if (strcmp(codecName, "H264") == 0)
        {
            const char* sprops = subsession->fmtp_spropparametersets();
            if (sprops != nullptr && sprops[0] != '\0')
            {
                unsigned spropCount = 0;
                SPropRecord* spropRecords = parseSPropParameterSets(sprops, spropCount);
                if (spropRecords != nullptr && spropCount == 2)
                {
                    for (unsigned i = 0; i < spropCount; i++)
                    {
                        SPropRecord& record = spropRecords[i];
                        videoDecoder->addExtraData(startCode4, sizeof(startCode4));
                        videoDecoder->addExtraData(record.sPropBytes, static_cast<int>(record.sPropLength));
                    }
                    env << "Get H264 SPropRecords\n";
                }
                delete[] spropRecords;
            }
        }
        else if (strcmp(codecName, "H265") == 0)
        {
            const char* sprops = subsession->fmtp_spropparametersets();
            const char* spropVps = subsession->fmtp_spropvps();
            if (sprops != nullptr && sprops[0] != '\0')
            {
                unsigned spropCount = 0;
                SPropRecord* spropRecords = parseSPropParameterSets(sprops, spropCount);
                if (spropRecords != nullptr && spropCount == 3)
                {
                    for (unsigned i = 0; i < spropCount; i++)
                    {
                        SPropRecord& record = spropRecords[i];
                        videoDecoder->addExtraData(startCode4, sizeof(startCode4));
                        videoDecoder->addExtraData(record.sPropBytes, static_cast<int>(record.sPropLength));
                    }
                    env << "Get H265 SPropRecords\n";
                }
                delete[] spropRecords;
            }
            else if (spropVps != nullptr && spropVps[0] != '\0')
            {
                unsigned spropCounts[3] = {0, 0, 0};
                SPropRecord* spropRecords[3] = {nullptr, nullptr, nullptr};
                spropRecords[0] = parseSPropParameterSets(spropVps, spropCounts[0]);
                spropRecords[1] = parseSPropParameterSets(subsession->fmtp_spropsps(), spropCounts[1]);
                spropRecords[2] = parseSPropParameterSets(subsession->fmtp_sproppps(), spropCounts[2]);
                for (int i = 0; i < 3; i++)
                {
                    if (spropRecords[i] != nullptr && spropCounts[i] > 0)
                    {
                        SPropRecord& record = spropRecords[i][0];
                        videoDecoder->addExtraData(startCode4, sizeof(startCode4));
                        videoDecoder->addExtraData(record.sPropBytes, static_cast<int>(record.sPropLength));
                    }
                    delete[] spropRecords[i];
                }
                env << "Get H265 SPropRecords\n";
            }
        }

        subsession->sink = SessionStreamSink::createNew(env, *subsession, videoCallback);
    }
    else if (strcmp(mediumName, "audio") == 0)
    {
        if (!option.enable_audio)
        {
            env << "Audio decode is not enabled\n";
            goto end;
        }

        if (audioDecoder != nullptr)
        {
            env << "Audio track already initialized, skipping additional audio track: " << codecName << "\n";
            goto end;
        }

        audioDecoder = AudioDecoder::createNew(codecName,
            static_cast<Format>(option.audio.format), option.audio.sample_rate, option.audio.channels);
        audioExtraDataSent = false;
        if (audioDecoder == nullptr)
        {
            env << "Not support audio codec: " << codecName << "\n";
            goto end;
        }

        if (strcmp(codecName, "MPEG4-GENERIC") == 0 || strcmp(codecName, "OPUS") == 0)
        {
            const char* fmtpConfig = subsession->fmtp_config();
            if (fmtpConfig != nullptr && fmtpConfig[0] != '\0')
            {
                unsigned configSize = 0;
                unsigned char* config = parseGeneralConfigStr(fmtpConfig, configSize);
                if (config != nullptr && configSize > 0)
                {
                    audioDecoder->addExtraData(config, static_cast<int>(configSize));
                    env << "Get AAC or OPUS config\n";
                }
                delete[] config;
            }
        }
        else if (strcmp(codecName, "PCMA") == 0 || strcmp(codecName, "PCMU") == 0)
        {
            audioDecoder->initParameters(static_cast<int>(subsession->rtpTimestampFrequency()),
                                         static_cast<int>(subsession->numChannels()));
        }
        else if (strncmp(codecName, "G726", 4) == 0)
        {
            int sr = static_cast<int>(subsession->rtpTimestampFrequency());
            int ch = static_cast<int>(subsession->numChannels());
            audioDecoder->initParameters(sr > 0 ? sr : 8000, ch > 0 ? ch : 1);
        }

        subsession->sink = SessionStreamSink::createNew(env, *subsession, audioCallback);
    }
    else
    {
        env << "Not support medium: " << mediumName << "\n";
        goto end;
    }

    subsession->miscPtr = this;
    if (subsession->sink != NULL)
    {
        env << "Created a " << mediumName << " data sink for the subsession\n";
        subsession->sink->startPlaying(*(subsession->readSource()), [](void* clientData)
            {
                MediaSubsession* sub = static_cast<MediaSubsession*>(clientData);
                static_cast<StreamPuller*>(sub->miscPtr)->subsessionAfterPlaying(sub);
            }, subsession);
    }
    if (subsession->rtcpInstance() != NULL)
    {
        subsession->rtcpInstance()->setByeWithReasonHandler([](void* clientData, char const* reason)
            {
                MediaSubsession* sub = static_cast<MediaSubsession*>(clientData);
                static_cast<StreamPuller*>(sub->miscPtr)->subsessionByeHandler(sub, reason);
                delete[] reason;
            }, subsession);
    }

end:
    setupNextSubsession(client);
}

void StreamPuller::continueAfterPLAY(RTSPClient* client, int resultCode, char* resultString)
{
    UsageEnvironment& env = *environment;

    if (resultCode != 0)
    {
        env << "Failed to start playing session: " << (resultString ? resultString : "") << "\n";
        callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
        goto end;
    }

    env << "Started playing session...\n";
    callback.invokeSync(CRP_EV_PLAYING, nullptr, userData);
    noteLiveness();
    return;

end:
    shutdownStream(client);
    watchExit = 1;
}

void StreamPuller::setupNextSubsession(RTSPClient* client)
{
    if (iter == NULL)
        return;

    UsageEnvironment& env = *environment;

    subsession = iter->next();
    if (subsession != NULL)
    {
        if (!subsession->initiate())
        {
            env << "Failed to initiate the subsession: " << env.getResultMsg() << "\n";
            callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
            setupNextSubsession(client);
        }
        else
        {
            env << "Initiated the subsession (";
            if (subsession->rtcpIsMuxed())
                env << "client port " << subsession->clientPortNum();
            else
                env << "client ports " << subsession->clientPortNum() << "-" << subsession->clientPortNum() + 1;
            env << ")\n";
            if (client != NULL)
            {
                client->sendSetupCommand(*subsession, [](RTSPClient* rtspCli, int resultCode, char* resultString)
                    {
                        static_cast<OurRTSPClient*>(rtspCli)->parent->continueAfterSETUP(rtspCli, resultCode, resultString);
                        delete[] resultString;
                    }, False, option.transport == CRP_TCP);
            }
            else
            {
                continueAfterSETUP(NULL, 0, NULL);
            }
        }
        return;
    }

    if (client != NULL)
    {
        client->sendPlayCommand(*session, [](RTSPClient* rtspCli, int resultCode, char* resultString)
            {
                static_cast<OurRTSPClient*>(rtspCli)->parent->continueAfterPLAY(rtspCli, resultCode, resultString);
                delete[] resultString;
            });
    }
    else
    {
        continueAfterPLAY(NULL, 0, NULL);
    }
}

void StreamPuller::subsessionAfterPlaying(MediaSubsession* sub)
{
    Medium::close(sub->sink);
    sub->sink = NULL;

    MediaSession& parentSession = sub->parentSession();
    MediaSubsessionIterator subIter(parentSession);
    while ((sub = subIter.next()) != NULL)
    {
        if (sub->sink != NULL)
            return;
    }

    shutdownStream(rtspClient);
    callback.invokeSync(CRP_EV_END, nullptr, userData);
    watchExit = 1;
}

void StreamPuller::subsessionByeHandler(MediaSubsession* sub, char const* reason)
{
    UsageEnvironment& env = *environment;

    env << "Received RTCP \"BYE\"";
    if (reason != NULL)
        env << " (reason: \"" << reason << "\")";
    env << " on subsession\n";

    subsessionAfterPlaying(sub);
}

void StreamPuller::createTransportStream(PIDState_STREAM* pidState, StreamType& streamType)
{
    static const std::unordered_map<uint8_t, const char*> STREAM_TYPE_CODEC_MAP =
    {
        {0x0F, "MPEG4-GENERIC"},
        {0x1B, "H264"},
        {0x24, "H265"},
    };

    UsageEnvironment& env = *environment;

    env << "Setup PES stream type " << static_cast<int>(pidState->stream_type)
        << " with PID " << static_cast<int>(pidState->PID) << "\n";
    const char* mediumName = streamType.dataType == StreamType::AUDIO ? "audio" :
                             streamType.dataType == StreamType::VIDEO ? "video" :
                             streamType.dataType == StreamType::DATA ? "data" :
                             streamType.dataType == StreamType::TEXT ? "text" :
                             "unknown";
    const char* codecName = STREAM_TYPE_CODEC_MAP.contains(pidState->stream_type) ?
                            STREAM_TYPE_CODEC_MAP.at(pidState->stream_type) : "";

    FramedSource* inputSource = pidState->streamSource;
    // Must specify maxFrameSize, as the same as subsession->readSource()->setMaxFrameSize(MAX_TS_FRAME_SIZE),
    // to prevent StreamParser from truncating packets when bank reaches the end of the buffer
    inputSource->setMaxFrameSize(TRANSPORT_PACKET_SIZE);
    if (streamType.dataType == StreamType::VIDEO && videoDecoder == nullptr)
    {
        videoDecoder = VideoDecoder::createNew(codecName,
            static_cast<Format>(option.video.format), option.video.width, option.video.height, safeHwDevice(option));
        videoExtraDataSent = false;
        if (videoDecoder == nullptr)
        {
            env << "Not support video codec: " << streamType.description << "\n";
            Medium::close(pidState->streamSource);
            pidState->streamSource = NULL;
            return;
        }

        if (strcmp(codecName, "H264") == 0)
        {
            inputSource = H264VideoStreamFramer::createNew(env, inputSource);
            pidState->streamFramer = inputSource;
        }
        else if (strcmp(codecName, "H265") == 0)
        {
            inputSource = H265VideoStreamFramer::createNew(env, inputSource);
            pidState->streamFramer = inputSource;
        }

        pidState->streamSink = StreamSink::createNew(env, "ts/video", codecName, videoCallback);
    }
    else
    {
        if (streamType.dataType == StreamType::VIDEO)
            env << "Video track already initialized, skipping additional PES video PID\n";
        else
            env << "Not support medium: " << mediumName << "\n";
        Medium::close(pidState->streamSource);
        pidState->streamSource = NULL;
        return;
    }

    env << "Created a " << mediumName << " data sink for the PES stream\n";
    pidState->streamSink->startPlaying(*inputSource, NULL, NULL);
}

void StreamPuller::timeoutHandler()
{
    livenessCheckTask = NULL;
    UsageEnvironment& env = *environment;

    env << "Receive stream timeout after " << static_cast<int>(option.timeout) << " ms\n";
    callback.invokeSync(CRP_EV_ERROR, (void*) 0, userData);
}

void StreamPuller::noteLiveness()
{
    if (environment == NULL) return;
    if (option.timeout > 0)
    {
        environment->taskScheduler().rescheduleDelayedTask(livenessCheckTask, option.timeout * 1000,
            [](void* clientData)
            {
                static_cast<StreamPuller*>(clientData)->timeoutHandler();
            }, this);
    }
}

StreamPuller::Protocol StreamPuller::parseUrl(const std::string& url)
{
    if (url.starts_with("rtsp"))
        return CRP_RTSP;
    else if (url.starts_with("sdp"))
        return CRP_SDP;
    else if (url.starts_with("rtp"))
        return CRP_RTP;
    else if (url.starts_with("http"))
        return CRP_HTTP;
    return CRP_UNKNOWN;
}
