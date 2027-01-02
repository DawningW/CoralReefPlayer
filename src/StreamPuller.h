#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include "GroupsockHelper.hh"
#include "BasicUsageEnvironment.hh"
#include "RTSPClient.hh"
#include "MPEG2TransportStreamDemux.hh"
#include "compat.h"
#include "coralreefplayer.h"
#include "AsyncCallback.hpp"
#include "VideoDecoder.h"
#include "AudioDecoder.h"
#include "StreamSink.h"

#ifndef __EMSCRIPTEN__
namespace httplib { class Client; }
#endif

class StreamPuller
{
public:
    enum Protocol
    {
        CRP_UNKNOWN,
        CRP_RTSP,
        CRP_SDP,
        CRP_RTP,
        CRP_HTTP,
    };
    using Callback = std::function<void(int, void*, void*)>;

    StreamPuller();
    ~StreamPuller();
    void authenticate(const char* username, const char* password, bool useMD5 = false);
    bool start(const char* url, const Option* option, Callback callback, void* userData);
    bool restart();
    void stop();

private:
    bool startLocked();
    void signalStop();
    EventTriggerId registerStopTrigger(TaskScheduler* sched);
    void unregisterStopTrigger(TaskScheduler* sched, EventTriggerId trigger);
    static void stopTriggerHandler(void* clientData);
    void runRTSP();
    void runSDP();
    void runRTP();
    void runHTTP();
    void shutdownStream(RTSPClient* rtspClient);
    void continueAfterDESCRIBE(RTSPClient* rtspClient, int resultCode, const char* resultString);
    void continueAfterSETUP(RTSPClient* rtspClient, int resultCode, char* resultString);
    void continueAfterPLAY(RTSPClient* rtspClient, int resultCode, char* resultString);
    void setupNextSubsession(RTSPClient* rtspClient);
    void subsessionAfterPlaying(MediaSubsession* subsession);
    void subsessionByeHandler(MediaSubsession* subsession, char const* reason);
    void createTransportStream(PIDState_STREAM* pidState, StreamType& streamType);
    void timeoutHandler();
    void noteLiveness();
    static Protocol parseUrl(const std::string& url);

private:
    std::string url;
    Protocol protocol;
    Option option;
    AsyncCallback<int, void*, void*> callback;
    void* userData;

    mutable CRPMutex apiMutex;
    CRPCondVar stateCv;
    CRPMutex controlMutex;
    std::atomic<bool> stopRequested;
    bool running;
    bool stoppingInProgress;
    CRPThread thread;
    CRPThreadId workerThreadId;

    bool hasAuth;
    std::string authUsername;
    std::string authPassword;
    bool authUseMD5;

    char volatile watchExit;
    char volatile watchAvailable; // for reading RTP socket (Live555 thread only)
    TaskScheduler* activeScheduler;
    EventTriggerId stopTrigger;
    bool stopTriggerFired;
#ifndef __EMSCRIPTEN__
    httplib::Client* activeHttpClient;
#endif
    TaskScheduler* scheduler;
    UsageEnvironment* environment;
    RTSPClient* rtspClient;
    MediaSession* session;
    MediaSubsession* subsession;
    MediaSubsessionIterator* iter;
    MPEG2TransportStreamDemux* demuxer;
    TaskToken livenessCheckTask;
    VideoDecoder* videoDecoder;
    StreamSink::Callback videoCallback;
    AudioDecoder* audioDecoder;
    StreamSink::Callback audioCallback;
    bool videoExtraDataSent;
    bool audioExtraDataSent;
};
