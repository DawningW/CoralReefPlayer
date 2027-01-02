#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "coralreefplayer.h"
#include "Matcher.hpp"
#include "AsyncCallback.hpp"
#include "VideoDecoder.h"
#include "AudioDecoder.h"
#include "StreamSink.h"
#include "httplib.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavutil/channel_layout.h"
#include "libavutil/frame.h"
#include "libavutil/imgutils.h"
#include "libavutil/opt.h"
int run_c_abi_tests(void);
}

#define CHECK(cond)                                                                         \
    do                                                                                      \
    {                                                                                       \
        if (!(cond))                                                                        \
        {                                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            return false;                                                                   \
        }                                                                                   \
    } while (0)

namespace
{

uint16_t allocateEphemeralUdpPort(bool requireEvenPair = false)
{
#ifdef _WIN32
    using UdpSocket = SOCKET;
    using SockLen = int;
    const UdpSocket kInvalidSocket = INVALID_SOCKET;
    auto closeUdpSocket = [](UdpSocket s) { closesocket(s); };
#else
    using UdpSocket = int;
    using SockLen = socklen_t;
    const UdpSocket kInvalidSocket = -1;
    auto closeUdpSocket = [](UdpSocket s) { close(s); };
#endif

    auto bindLoopback = [&](uint16_t requestedPort, uint16_t& boundPort) -> UdpSocket {
        UdpSocket sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock == kInvalidSocket)
            return kInvalidSocket;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(static_cast<uint32_t>(INADDR_LOOPBACK));
        addr.sin_port = htons(requestedPort);

        if (bind(sock, reinterpret_cast<const sockaddr*>(&addr), static_cast<SockLen>(sizeof(addr))) != 0)
        {
            closeUdpSocket(sock);
            return kInvalidSocket;
        }

        SockLen addrLen = static_cast<SockLen>(sizeof(addr));
        if (getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &addrLen) != 0)
        {
            closeUdpSocket(sock);
            return kInvalidSocket;
        }

        boundPort = ntohs(addr.sin_port);
        return sock;
    };

    std::vector<UdpSocket> held;
    uint16_t result = 0;

    const int maxAttempts = requireEvenPair ? 64 : 1;
    for (int attempt = 0; attempt < maxAttempts; attempt++)
    {
        uint16_t port = 0;
        UdpSocket sock1 = bindLoopback(0, port);
        if (sock1 == kInvalidSocket)
            break;

        if (!requireEvenPair)
        {
            closeUdpSocket(sock1);
            result = port;
            break;
        }

        if ((port & 1u) == 0 && port < 65535)
        {
            uint16_t rtcpPort = 0;
            UdpSocket sock2 = bindLoopback(static_cast<uint16_t>(port + 1), rtcpPort);
            if (sock2 != kInvalidSocket)
            {
                closeUdpSocket(sock2);
                closeUdpSocket(sock1);
                result = port;
                break;
            }
        }

        held.push_back(sock1);
    }

    for (UdpSocket s : held)
        closeUdpSocket(s);

    return result;
}

std::vector<uint8_t> encodeTestJpeg(int width, int height, AVPixelFormat pixFmt, uint8_t yVal)
{
    std::vector<uint8_t> out;
    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!enc)
        return out;

    AVCodecContext* ctx = avcodec_alloc_context3(enc);
    if (!ctx)
        return out;

    ctx->width = width;
    ctx->height = height;
    ctx->pix_fmt = pixFmt;
    ctx->time_base = AVRational{1, 25};
    ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;

    if (avcodec_open2(ctx, enc, nullptr) < 0)
    {
        avcodec_free_context(&ctx);
        return out;
    }

    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    if (frame && pkt)
    {
        frame->width = width;
        frame->height = height;
        frame->format = pixFmt;
        if (av_frame_get_buffer(frame, 32) == 0 && av_frame_make_writable(frame) == 0)
        {
            for (int r = 0; r < height; r++)
                memset(frame->data[0] + r * frame->linesize[0], yVal, static_cast<size_t>(width));
            int chromaW = (pixFmt == AV_PIX_FMT_YUVJ444P) ? width : width / 2;
            int chromaH = (pixFmt == AV_PIX_FMT_YUVJ420P) ? height / 2 : height;
            for (int r = 0; r < chromaH; r++)
            {
                memset(frame->data[1] + r * frame->linesize[1], 128, static_cast<size_t>(chromaW));
                memset(frame->data[2] + r * frame->linesize[2], 128, static_cast<size_t>(chromaW));
            }
            if (avcodec_send_frame(ctx, frame) == 0 && avcodec_receive_packet(ctx, pkt) == 0)
            {
                out.assign(pkt->data, pkt->data + pkt->size);
            }
        }
    }

    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    return out;
}

std::string base64Encode(const std::string& in)
{
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    for (size_t i = 0; i < in.size(); i += 3)
    {
        uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<uint8_t>(in[i + 1]) << 8;
        if (i + 2 < in.size()) v |= static_cast<uint8_t>(in[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < in.size()) ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < in.size()) ? kTable[v & 0x3F] : '=');
    }
    return out;
}

bool testCAbi()
{
    CHECK(run_c_abi_tests() == 0);
    return true;
}

bool testMatcher()
{
    // Empty pattern must not overflow f[1] = 0
    {
        Matcher<uint8_t> empty(std::vector<uint8_t>{});
        CHECK(empty.size() == 0);
        CHECK(!empty.match(0x00));
        CHECK(!empty.match(0x41));
        empty.reset();
        CHECK(!empty.match(0xFF));
    }

    // Single-element pattern repeated match
    {
        Matcher<uint8_t> single(std::vector<uint8_t>{0xAA});
        CHECK(single.size() == 1);
        CHECK(!single.match(0x00));
        CHECK(single.match(0xAA));
        CHECK(single.match(0xAA));
        CHECK(!single.match(0xBB));
    }

    // Overlapping KMP rollback: "aba" inside "ababa" must match at index 2 and 4 without OOB
    {
        std::string pat = "aba";
        Matcher<char> m(std::vector<char>(pat.begin(), pat.end()));
        std::string input = "ababaxaba";
        std::vector<size_t> hits;
        for (size_t i = 0; i < input.size(); i++)
        {
            if (m.match(input[i]))
                hits.push_back(i);
        }
        CHECK(hits.size() == 3);
        CHECK(hits[0] == 2);
        CHECK(hits[1] == 4);
        CHECK(hits[2] == 8);
    }

    // Continued matching after match without calling reset()
    {
        std::string pat = "BOUND";
        Matcher<char> m(std::vector<char>(pat.begin(), pat.end()));
        std::string input = "BOUNDBOUNDzBOUND";
        int count = 0;
        for (char c : input)
        {
            if (m.match(c))
                count++;
        }
        CHECK(count == 3);
    }

    return true;
}

bool testHTTPSink()
{
    std::vector<std::vector<uint8_t>> frames;
    bool paddingOk = true;

    HTTPSink sink([&](AVPacket* pkt) {
        if (!pkt || !pkt->data || pkt->size <= 0)
        {
            paddingOk = false;
            return;
        }
        for (int i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; i++)
        {
            if (pkt->data[pkt->size + i] != 0)
                paddingOk = false;
        }
        frames.emplace_back(pkt->data, pkt->data + pkt->size);
    });
    sink.setBoundary("myframe");

    // 1. Boundary immediately followed by 0xFF 0xD8 (no CRLF) + multi-frame in one chunk
    {
        std::vector<uint8_t> chunk;
        const std::string b = "--myframe";
        chunk.insert(chunk.end(), b.begin(), b.end());
        std::vector<uint8_t> jpg1 = {0xFF, 0xD8, 0x11, 0x22, 0xFF, 0xD9};
        std::vector<uint8_t> jpg2 = {0xFF, 0xD8, 0x33, 0x44, 0x55, 0xFF, 0xD9};
        chunk.insert(chunk.end(), jpg1.begin(), jpg1.end());
        chunk.insert(chunk.end(), b.begin(), b.end());
        chunk.insert(chunk.end(), jpg2.begin(), jpg2.end());

        CHECK(sink.writeData(chunk.data(), chunk.size()));
        CHECK(frames.size() == 2);
        CHECK(frames[0] == jpg1);
        CHECK(frames[1] == jpg2);
        CHECK(paddingOk);
    }

    // 2. Incomplete JPEG interrupted by boundary, followed by valid JPEG
    {
        frames.clear();
        std::vector<uint8_t> chunk = {0xFF, 0xD8, 0x99, 0x88};
        const std::string b = "myframe";
        chunk.insert(chunk.end(), b.begin(), b.end());
        std::vector<uint8_t> jpg = {0xFF, 0xD8, 0xAA, 0xBB, 0xFF, 0xD9};
        chunk.insert(chunk.end(), jpg.begin(), jpg.end());

        CHECK(sink.writeData(chunk.data(), chunk.size()));
        CHECK(frames.size() == 1);
        CHECK(frames[0] == jpg);
    }

    // 3. Split boundary, split SOI (0xFF | 0xD8), and split EOI (0xFF | 0xD9) across chunks
    {
        frames.clear();
        std::vector<uint8_t> c1 = {'x', 'y', 'm', 'y', 'f'};
        std::vector<uint8_t> c2 = {'r', 'a', 'm', 'e', 0xFF};
        std::vector<uint8_t> c3 = {0xD8, 0x01, 0x02, 0xFF};
        std::vector<uint8_t> c4 = {0xD9};

        CHECK(!sink.writeData(c1.data(), c1.size()));
        CHECK(!sink.writeData(c2.data(), c2.size()));
        CHECK(!sink.writeData(c3.data(), c3.size()));
        CHECK(sink.writeData(c4.data(), c4.size()));
        CHECK(frames.size() == 1);
        std::vector<uint8_t> expected = {0xFF, 0xD8, 0x01, 0x02, 0xFF, 0xD9};
        CHECK(frames[0] == expected);
    }

    // 4. Null / empty input
    CHECK(!sink.writeData(nullptr, 10));
    uint8_t b0 = 0;
    CHECK(!sink.writeData(&b0, 0));

    return true;
}

bool testAsyncCallback()
{
    // 1. Rapid construct & destroy (previously triggered std::terminate() / startup UAF)
    for (int i = 0; i < 150; i++)
    {
        AsyncCallback<int> cb([](int) {});
    }

    // 2. Rapid reassignment
    {
        AsyncCallback<int> cb;
        for (int i = 0; i < 50; i++)
        {
            cb = [](int) {};
        }
    }

    // 3. Concurrent slow invoke + wait + self-wait (no deadlock, no TSan race)
    {
        std::atomic<int> sum{0};
        std::atomic<bool> sawOnThread{false};
        std::mutex slowMtx;
        std::condition_variable slowCv;
        bool enteredSlow = false;

        AsyncCallback<int> cb;
        cb = [&](int v) {
            if (cb.isOnCallbackThread())
                sawOnThread.store(true);
            if (v == 100)
            {
                {
                    std::lock_guard<std::mutex> lock(slowMtx);
                    enteredSlow = true;
                }
                slowCv.notify_all();
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                // Calling wait() from callback thread must NOT deadlock
                cb.wait();
            }
            sum.fetch_add(v);
        };

        CHECK(!cb.isOnCallbackThread());
        cb.invoke(100);
        {
            std::unique_lock<std::mutex> lock(slowMtx);
            CHECK(slowCv.wait_for(lock, std::chrono::seconds(2), [&] { return enteredSlow; }));
        }
        // Spam invokes while busy; must not race on std::function `next`
        for (int i = 1; i <= 20; i++)
        {
            cb.invoke(i);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        cb.wait();
        CHECK(sawOnThread.load());
        CHECK(sum.load() >= 100);
    }

    // 4. invokeWithOwner destroys overwritten pending owner immediately before returning,
    //    and keeps in-flight owner alive throughout the callback.
    {
        std::mutex m;
        std::condition_variable cv;
        bool inFirst = false;
        bool releaseFirst = false;
        std::atomic<int> ranCount{0};
        std::atomic<bool> sawVal2{false};

        std::atomic<bool> owner0Alive{true};
        std::atomic<bool> owner1Alive{true};
        std::atomic<bool> owner2Alive{true};

        AsyncCallback<int> cb([&](int v) {
            ranCount.fetch_add(1);
            if (v == 0)
            {
                {
                    std::lock_guard<std::mutex> lock(m);
                    inFirst = true;
                }
                cv.notify_all();
                std::unique_lock<std::mutex> lock(m);
                cv.wait_for(lock, std::chrono::seconds(2), [&] { return releaseFirst; });
            }
            else if (v == 2)
            {
                sawVal2.store(true);
            }
        });

        auto makeOwner = [](std::atomic<bool>& flag) {
            return std::shared_ptr<void>(nullptr, [&flag](void*) {
                flag.store(false, std::memory_order_release);
            });
        };

        cb.invokeWithOwner(makeOwner(owner0Alive), 0);
        {
            std::unique_lock<std::mutex> lock(m);
            CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return inFirst; }));
        }
        CHECK(owner0Alive.load(std::memory_order_acquire));

        cb.invokeWithOwner(makeOwner(owner1Alive), 1);
        CHECK(owner1Alive.load(std::memory_order_acquire));

        // Overwriting pending task 1 with task 2 must release owner1 synchronously before returning
        cb.invokeWithOwner(makeOwner(owner2Alive), 2);
        CHECK(!owner1Alive.load(std::memory_order_acquire));
        CHECK(owner0Alive.load(std::memory_order_acquire));
        CHECK(owner2Alive.load(std::memory_order_acquire));

        {
            std::lock_guard<std::mutex> lock(m);
            releaseFirst = true;
        }
        cv.notify_all();
        cb.wait();

        CHECK(!owner0Alive.load(std::memory_order_acquire));
        CHECK(!owner2Alive.load(std::memory_order_acquire));
        CHECK(sawVal2.load());
        CHECK(ranCount.load() == 2);
    }

    // 5. Re-entrant finish() + restart (onSelf == true) and re-entrant destroy:
    //    zero zombie thread, zero UAF, new generation runs cleanly.
    {
        // 5a. finish() + setCallback() + ensureStarted() from inside callback
        {
            struct Ctx5a {
                std::mutex m;
                std::condition_variable cv;
                bool phase1Done = false;
                int phase2Sum = 0;
                std::thread::id t1Id{};
                std::thread::id t2Id{};
            };
            auto ctx = std::make_shared<Ctx5a>();

            AsyncCallback<int> cb;
            cb.setCallback([&, ctx](int v) {
                if (v == 1)
                {
                    {
                        std::lock_guard<std::mutex> lock(ctx->m);
                        ctx->t1Id = std::this_thread::get_id();
                    }
                    cb.finish();
                    cb.setCallback([ctx](int v2) {
                        std::lock_guard<std::mutex> lock(ctx->m);
                        ctx->t2Id = std::this_thread::get_id();
                        ctx->phase2Sum += v2;
                        ctx->cv.notify_all();
                    });
                    cb.ensureStarted();
                    {
                        std::lock_guard<std::mutex> lock(ctx->m);
                        ctx->phase1Done = true;
                        ctx->cv.notify_all();
                    }
                }
            });
            cb.ensureStarted();

            cb.invoke(1);
            {
                std::unique_lock<std::mutex> lock(ctx->m);
                CHECK(ctx->cv.wait_for(lock, std::chrono::seconds(2), [&] { return ctx->phase1Done; }));
            }

            cb.invoke(42);
            {
                std::unique_lock<std::mutex> lock(ctx->m);
                CHECK(ctx->cv.wait_for(lock, std::chrono::seconds(2), [&] { return ctx->phase2Sum == 42; }));
            }
            cb.wait();
            CHECK(ctx->t1Id != std::thread::id{});
            CHECK(ctx->t2Id != std::thread::id{});
            CHECK(ctx->t1Id != ctx->t2Id);
        }

        // 5b. Re-entrant operator= from inside callback (onSelf == true)
        {
            struct Ctx5b {
                std::mutex m;
                std::condition_variable cv;
                bool swapped = false;
                int phase2Val = 0;
            };
            auto ctx = std::make_shared<Ctx5b>();

            AsyncCallback<int> cb;
            cb = [&, ctx](int v) {
                if (v == 1)
                {
                    cb = [ctx](int v2) {
                        std::lock_guard<std::mutex> lock(ctx->m);
                        ctx->phase2Val = v2;
                        ctx->cv.notify_all();
                    };
                    {
                        std::lock_guard<std::mutex> lock(ctx->m);
                        ctx->swapped = true;
                        ctx->cv.notify_all();
                    }
                }
            };

            cb.invoke(1);
            {
                std::unique_lock<std::mutex> lock(ctx->m);
                CHECK(ctx->cv.wait_for(lock, std::chrono::seconds(2), [&] { return ctx->swapped; }));
            }
            cb.invoke(99);
            {
                std::unique_lock<std::mutex> lock(ctx->m);
                CHECK(ctx->cv.wait_for(lock, std::chrono::seconds(2), [&] { return ctx->phase2Val == 99; }));
            }
            cb.wait();
        }

        // 5c. Re-entrant destruction of AsyncCallback from inside its own callback
        {
            struct Ctx5c {
                std::mutex m;
                std::condition_variable cv;
                bool ownerReleased = false;
            };
            auto ctx = std::make_shared<Ctx5c>();

            auto cbPtr = std::make_unique<AsyncCallback<int>>();
            auto* rawPtr = cbPtr.get();
            rawPtr->setCallback([&cbPtr](int) {
                // Destroys AsyncCallback while running on its own worker thread (detaches T1)
                cbPtr.reset();
            });
            rawPtr->ensureStarted();

            auto owner = std::shared_ptr<void>(nullptr, [ctx](void*) {
                std::lock_guard<std::mutex> lock(ctx->m);
                ctx->ownerReleased = true;
                ctx->cv.notify_all();
            });
            rawPtr->invokeWithOwner(std::move(owner), 7);

            {
                std::unique_lock<std::mutex> lock(ctx->m);
                CHECK(ctx->cv.wait_for(lock, std::chrono::seconds(2), [&] { return ctx->ownerReleased; }));
            }
            // Allow detached worker thread a brief moment to finish unwinding exitGuard
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    return true;
}

bool testVideoDecoder()
{
    // 1. Unknown codec returns nullptr
    CHECK(VideoDecoder::createNew("NO_SUCH_CODEC", CRP_YUV420P, 0, 0) == nullptr);

    // 2. Malformed H.264 & H.265 packets (AVCC 0-len, 0xFFFFFFFF, truncated, bare start codes)
    for (const char* codecName : {"H264", "H265"})
    {
        VideoDecoder* dec = VideoDecoder::createNew(codecName, CRP_YUV420P, 0, 0, "nonexistent_hw");
        CHECK(dec != nullptr);

        // Extradata validation & zero padding
        uint8_t dummy[16] = {1, 2, 3, 4};
        CHECK(!dec->addExtraData(nullptr, 4));
        CHECK(!dec->addExtraData(dummy, 0));
        CHECK(!dec->addExtraData(dummy, -1));
        std::vector<uint8_t> huge(5000, 0x42);
        CHECK(!dec->addExtraData(huge.data(), static_cast<int>(huge.size())));

        std::vector<std::vector<uint8_t>> malformed = {
            {0x00, 0x00, 0x00, 0x00},
            {0xFF, 0xFF, 0xFF, 0xFF},
            {0x00, 0x00, 0x00, 0x10, 0x67},
            {0x00, 0x00, 0x00, 0x01},
            {0x00, 0x00, 0x01},
            {0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01},
            {0x00},
            {0x00, 0x00},
            {0x01, 0x02, 0x03},
        };

        AVPacket* pkt = av_packet_alloc();
        CHECK(pkt != nullptr);
        for (const auto& payload : malformed)
        {
            CHECK(av_new_packet(pkt, static_cast<int>(payload.size())) == 0);
            memcpy(pkt->data, payload.data(), payload.size());
            // Must not hang, crash, or trigger ASan/UBSan
            dec->processPacket(pkt);
            av_packet_unref(pkt);
        }

        // Oversized SPS/VPS must not advance state or overflow extradata
        std::vector<uint8_t> bigSps(4500, 0x55);
        bigSps[0] = 0x00; bigSps[1] = 0x00; bigSps[2] = 0x00; bigSps[3] = 0x01;
        bigSps[4] = (strcmp(codecName, "H264") == 0) ? 0x67 : (32 << 1);
        CHECK(av_new_packet(pkt, static_cast<int>(bigSps.size())) == 0);
        memcpy(pkt->data, bigSps.data(), bigSps.size());
        CHECK(!dec->processPacket(pkt));
        int extraSize = -1;
        dec->getExtraData(extraSize);
        CHECK(extraSize == 0);
        av_packet_unref(pkt);

        // Valid extradata keeps trailing AV_INPUT_BUFFER_PADDING_SIZE zeroed
        CHECK(dec->addExtraData(dummy, 4));
        const uint8_t* extra = dec->getExtraData(extraSize);
        CHECK(extra != nullptr && extraSize == 4);
        for (int i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; i++)
            CHECK(extra[extraSize + i] == 0);

        av_packet_free(&pkt);
        delete dec;
    }

    // 3. MJPEG decode: partial auto dimensions + mid-stream resolution & pixel format changes
    {
        auto jpg32x24 = encodeTestJpeg(32, 24, AV_PIX_FMT_YUVJ420P, 80);
        auto jpg64x48 = encodeTestJpeg(64, 48, AV_PIX_FMT_YUVJ422P, 160);
        auto jpg48x32 = encodeTestJpeg(48, 32, AV_PIX_FMT_YUVJ444P, 200);
        CHECK(!jpg32x24.empty() && !jpg64x48.empty() && !jpg48x32.empty());

        AVPacket* pkt = av_packet_alloc();
        CHECK(pkt != nullptr);

        // 3a. Auto dimensions with mid-stream resolution & pixfmt changes
        {
            VideoDecoder* dec = VideoDecoder::createNew("JPEG", CRP_RGB24, CRP_WIDTH_AUTO, CRP_HEIGHT_AUTO);
            CHECK(dec != nullptr);

            auto decodeAndCheck = [&](const std::vector<uint8_t>& jpg, int expW, int expH, int64_t pts) -> bool {
                CHECK(av_new_packet(pkt, static_cast<int>(jpg.size())) == 0);
                memcpy(pkt->data, jpg.data(), jpg.size());
                pkt->pts = pts;
                int cbCount = 0;
                bool ok = dec->processPacket(pkt, [&](const Frame& f, std::shared_ptr<void> owner) {
                    cbCount++;
                    if (owner != nullptr && f.width == expW && f.height == expH && f.data[0] != nullptr &&
                        f.stride[0] >= expW * 3 && f.pts == static_cast<uint64_t>(pts))
                    {
                        // Touch first and last byte to catch any buffer sizing issue under ASan
                        volatile uint8_t first = f.data[0][0];
                        volatile uint8_t last = f.data[0][(expH - 1) * f.stride[0] + expW * 3 - 1];
                        (void)first;
                        (void)last;
                    }
                    else
                    {
                        cbCount = -100;
                    }
                });
                av_packet_unref(pkt);
                CHECK(ok && cbCount == 1);
                return true;
            };

            CHECK(decodeAndCheck(jpg32x24, 32, 24, 100));
            CHECK(decodeAndCheck(jpg64x48, 64, 48, 200));
            CHECK(decodeAndCheck(jpg48x32, 48, 32, 300));
            delete dec;
        }

        // 3b. Partial auto size: fixed width, auto height
        {
            VideoDecoder* dec = VideoDecoder::createNew("JPEG", CRP_YUV420P, 64, CRP_HEIGHT_AUTO);
            CHECK(dec != nullptr);
            CHECK(av_new_packet(pkt, static_cast<int>(jpg32x24.size())) == 0);
            memcpy(pkt->data, jpg32x24.data(), jpg32x24.size());
            CHECK(dec->processPacket(pkt));
            CHECK(dec->getFrame()->width == 64);
            CHECK(dec->getFrame()->height == 24);
            CHECK(dec->getFrame()->data[0] != nullptr);
            av_packet_unref(pkt);
            delete dec;
        }

        // 3c. Partial auto size: auto width, fixed height
        {
            VideoDecoder* dec = VideoDecoder::createNew("JPEG", CRP_YUV420P, CRP_WIDTH_AUTO, 48);
            CHECK(dec != nullptr);
            CHECK(av_new_packet(pkt, static_cast<int>(jpg32x24.size())) == 0);
            memcpy(pkt->data, jpg32x24.data(), jpg32x24.size());
            CHECK(dec->processPacket(pkt));
            CHECK(dec->getFrame()->width == 32);
            CHECK(dec->getFrame()->height == 48);
            CHECK(dec->getFrame()->data[0] != nullptr);
            av_packet_unref(pkt);
            delete dec;
        }

        // 3d. Triple-buffered FrameSlot pool + zero-copy av_frame_ref (needConvert == false)
        //     and converted buffer (needConvert == true): frames remain valid even after delete dec!
        for (Format fmt : {CRP_YUV420P, CRP_RGB24})
        {
            VideoDecoder* dec = VideoDecoder::createNew("JPEG", fmt, CRP_WIDTH_AUTO, CRP_HEIGHT_AUTO);
            CHECK(dec != nullptr);

            struct HeldFrame {
                const Frame* frame;
                std::shared_ptr<void> owner;
            };
            std::vector<HeldFrame> held;

            // Hold 4 frames simultaneously (exercises all 3 pool slots + fallback slot)
            for (int i = 0; i < 4; i++)
            {
                const auto& jpg = (i % 2 == 0) ? jpg32x24 : jpg64x48;
                CHECK(av_new_packet(pkt, static_cast<int>(jpg.size())) == 0);
                memcpy(pkt->data, jpg.data(), jpg.size());
                pkt->pts = 1000 + i;
                bool ok = dec->processPacket(pkt, [&](const Frame& f, std::shared_ptr<void> owner) {
                    held.push_back({&f, std::move(owner)});
                });
                av_packet_unref(pkt);
                CHECK(ok);
            }
            CHECK(held.size() == 4);

            // Destroy decoder BEFORE reading held frames: FrameSlot owners must keep buffers alive!
            delete dec;

            for (int i = 0; i < 4; i++)
            {
                const Frame* f = held[static_cast<size_t>(i)].frame;
                int expW = (i % 2 == 0) ? 32 : 64;
                int expH = (i % 2 == 0) ? 24 : 48;
                CHECK(f->width == expW);
                CHECK(f->height == expH);
                CHECK(f->pts == static_cast<uint64_t>(1000 + i));
                CHECK(f->data[0] != nullptr);
                CHECK(f->stride[0] > 0);
                if (fmt == CRP_RGB24)
                {
                    volatile uint8_t b = f->data[0][(expH - 1) * f->stride[0] + expW * 3 - 1];
                    (void)b;
                }
                else
                {
                    CHECK(f->data[1] != nullptr && f->data[2] != nullptr);
                    volatile uint8_t y = f->data[0][(expH - 1) * f->stride[0] + expW - 1];
                    volatile uint8_t u = f->data[1][(expH / 2 - 1) * f->stride[1] + expW / 2 - 1];
                    volatile uint8_t v = f->data[2][(expH / 2 - 1) * f->stride[2] + expW / 2 - 1];
                    (void)y; (void)u; (void)v;
                }
            }
            held.clear();
        }

        av_packet_free(&pkt);
    }

    return true;
}

bool testAudioDecoder()
{
    AVPacket* pkt = av_packet_alloc();
    CHECK(pkt != nullptr);

    // 1. PCMA zero-copy passthrough (8000 Hz, 1 ch, S16 -> needConvert == false):
    //    Old code kept stale frame->data[0] from Frame 1 -> UAF on Frame 2+!
    {
        AudioDecoder* dec = AudioDecoder::createNew("PCMA", CRP_S16, 0, 0);
        CHECK(dec != nullptr);
        dec->initParameters(8000, 1);

        // Extradata validation
        uint8_t ed[4] = {0x11, 0x22, 0x33, 0x44};
        CHECK(!dec->addExtraData(nullptr, 4));
        CHECK(!dec->addExtraData(ed, 0));
        CHECK(dec->addExtraData(ed, 4));
        int edSize = 0;
        const uint8_t* edPtr = dec->getExtraData(edSize);
        CHECK(edPtr != nullptr && edSize == 4);
        for (int i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; i++)
            CHECK(edPtr[edSize + i] == 0);

        for (int frameIdx = 0; frameIdx < 6; frameIdx++)
        {
            const int numSamples = 160 + frameIdx * 40;
            CHECK(av_new_packet(pkt, numSamples) == 0);
            memset(pkt->data, 0x55 + frameIdx, static_cast<size_t>(numSamples));
            pkt->pts = frameIdx * 20;

            CHECK(dec->processPacket(pkt));
            Frame* f = dec->getFrame();
            CHECK(f->sample_rate == 8000);
            CHECK(f->channels == 1);
            CHECK(f->data[0] != nullptr);
            CHECK(f->stride[0] == numSamples * 2);
            CHECK(f->pts == static_cast<uint64_t>(frameIdx * 20));
            // Read all output bytes under ASan to prove no stale/freed pointer
            uint64_t checksum = 0;
            for (int b = 0; b < f->stride[0]; b++)
                checksum += f->data[0][b];
            (void)checksum;
            av_packet_unref(pkt);
        }
        delete dec;
    }

    // 2. Partial auto output: sample_rate=44100, channels=0 (old code left channels=0 -> swr_init(NULL) SIGSEGV!)
    {
        AudioDecoder* dec = AudioDecoder::createNew("PCMA", CRP_S16, 44100, 0);
        CHECK(dec != nullptr);
        dec->initParameters(8000, 1);

        CHECK(av_new_packet(pkt, 320) == 0);
        memset(pkt->data, 0xD5, 320);
        CHECK(dec->processPacket(pkt));
        Frame* f = dec->getFrame();
        CHECK(f->sample_rate == 44100);
        CHECK(f->channels == 1);
        CHECK(f->data[0] != nullptr && f->stride[0] > 0);
        av_packet_unref(pkt);
        delete dec;
    }

    // 3. Partial auto output: sample_rate=0, channels=2
    {
        AudioDecoder* dec = AudioDecoder::createNew("PCMA", CRP_F32, 0, 2);
        CHECK(dec != nullptr);
        dec->initParameters(8000, 1);

        CHECK(av_new_packet(pkt, 320) == 0);
        memset(pkt->data, 0xD5, 320);
        CHECK(dec->processPacket(pkt));
        Frame* f = dec->getFrame();
        CHECK(f->sample_rate == 8000);
        CHECK(f->channels == 2);
        CHECK(f->data[0] != nullptr && f->stride[0] == 320 * 4 * 2);
        av_packet_unref(pkt);
        delete dec;
    }

    // 4. Upsampling 8kHz -> 48kHz with >1024-sample input frames (old code overflowed 1024-sample heap buffer & leaked FIFO!)
    {
        AudioDecoder* dec = AudioDecoder::createNew("PCMA", CRP_S16, 48000, 1);
        CHECK(dec != nullptr);
        dec->initParameters(8000, 1);

        int totalInSamples = 0;
        int totalOutSamples = 0;
        for (int i = 0; i < 15; i++)
        {
            const int inSamples = 1600; // 1600 * 6 = 9600 output samples (> 1024!)
            CHECK(av_new_packet(pkt, inSamples) == 0);
            memset(pkt->data, 0x55, static_cast<size_t>(inSamples));
            CHECK(dec->processPacket(pkt));
            Frame* f = dec->getFrame();
            CHECK(f->sample_rate == 48000);
            CHECK(f->channels == 1);
            CHECK(f->data[0] != nullptr);
            CHECK(f->stride[0] > 0);
            // Touch last byte to catch any heap buffer overflow under ASan
            volatile uint8_t last = f->data[0][f->stride[0] - 1];
            (void)last;
            totalInSamples += inSamples;
            totalOutSamples += f->stride[0] / 2;
            av_packet_unref(pkt);
        }
        // Expect roughly 6x output samples (no unbounded FIFO accumulation)
        CHECK(totalOutSamples > totalInSamples * 5);
        CHECK(totalOutSamples <= totalInSamples * 6 + 512);
        delete dec;
    }

    // 5. G.726-32 decode
    {
        AudioDecoder* dec = AudioDecoder::createNew("G726-32", CRP_S16, 0, 0);
        CHECK(dec != nullptr);
        // 160 bytes at 4 bits/sample = 320 samples
        CHECK(av_new_packet(pkt, 160) == 0);
        memset(pkt->data, 0x12, 160);
        CHECK(dec->processPacket(pkt));
        Frame* f = dec->getFrame();
        CHECK(f->sample_rate == 8000);
        CHECK(f->channels == 1);
        CHECK(f->data[0] != nullptr);
        CHECK(f->stride[0] == 320 * 2);
        av_packet_unref(pkt);
        delete dec;
    }

    av_packet_free(&pkt);
    return true;
}

bool testStreamPullerRtpAndSdp()
{
    // 1. Rapid RTP start/stop (previously deadlocked on watchAvailable AND UAF'd Groupsock after delete scheduler!)
    {
        crp_handle player = crp_create();
        CHECK(player != nullptr);

        Option opt{};
        opt.video.format = CRP_YUV420P;
        opt.timeout = 500;
        // Fill hw_device without null terminator to test bounded string conversion
        memset(opt.video.hw_device, 'x', sizeof(opt.video.hw_device));

        for (int i = 0; i < 8; i++)
        {
            std::atomic<int> startCount{0};
            std::atomic<int> stopCount{0};
            struct Ctx { std::atomic<int>* starts; std::atomic<int>* stops; } ctx{&startCount, &stopCount};

            uint16_t port = allocateEphemeralUdpPort();
            CHECK(port != 0);
            std::string rtpUrl = "rtp://127.0.0.1:" + std::to_string(port);
            crp_play(player, rtpUrl.c_str(), &opt, [](int event, void*, void* ud) {
                auto* c = static_cast<Ctx*>(ud);
                if (event == CRP_EV_START) c->starts->fetch_add(1);
                else if (event == CRP_EV_STOP) c->stops->fetch_add(1);
            }, &ctx);

            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            crp_stop(player);
            CHECK(stopCount.load() == 1);
        }

        // Null option & null URL
        crp_play(player, nullptr, nullptr, nullptr, nullptr);
        uint16_t nullOptPort = allocateEphemeralUdpPort();
        CHECK(nullOptPort != 0);
        std::string nullOptUrl = "rtp://127.0.0.1:" + std::to_string(nullOptPort);
        crp_play(player, nullOptUrl.c_str(), nullptr, nullptr, nullptr);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        crp_stop(player);

        crp_destroy(player);
    }

    // 2. Invalid RTP ports (overflow, 0, >65535) must emit CRP_EV_ERROR without throwing
    {
        const char* badUrls[] = {
            "rtp://127.0.0.1:999999999999",
            "rtp://127.0.0.1:0",
            "rtp://127.0.0.1:70000",
        };
        for (const char* badUrl : badUrls)
        {
            crp_handle player = crp_create();
            std::mutex m;
            std::condition_variable cv;
            bool gotError = false;
            struct ErrCtx { std::mutex* m; std::condition_variable* cv; bool* gotError; } ctx{&m, &cv, &gotError};

            crp_play(player, badUrl, nullptr, [](int event, void*, void* ud) {
                auto* c = static_cast<ErrCtx*>(ud);
                if (event == CRP_EV_ERROR)
                {
                    {
                        std::lock_guard<std::mutex> lock(*c->m);
                        *c->gotError = true;
                    }
                    c->cv->notify_all();
                }
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(m);
                CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return gotError; }));
            }
            crp_stop(player);
            crp_destroy(player);
        }
    }

    // 3. Multi-line sdp:// and sdp+base64:// must parse cleanly (previously regex failed 100% on newlines!)
    {
        for (int idx = 0; idx < 2; idx++)
        {
            uint16_t sdpPort = allocateEphemeralUdpPort(true);
            CHECK(sdpPort != 0 && (sdpPort & 1u) == 0);
            const std::string sdpBody =
                "v=0\r\n"
                "o=- 0 0 IN IP4 127.0.0.1\r\n"
                "s=UnitTest\r\n"
                "c=IN IP4 127.0.0.1\r\n"
                "t=0 0\r\n"
                "m=video " + std::to_string(sdpPort) + " RTP/AVP 26\r\n";

            std::string sdpUrl = (idx == 0)
                ? ("sdp://" + sdpBody)
                : ("sdp+base64://" + base64Encode(sdpBody));
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_YUV420P;
            opt.timeout = 2000;

            std::mutex m;
            std::condition_variable cv;
            bool gotStart = false;
            bool gotPlaying = false;
            bool gotError = false;
            struct SdpCtx {
                std::mutex* m;
                std::condition_variable* cv;
                bool* gotStart;
                bool* gotPlaying;
                bool* gotError;
            } ctx{&m, &cv, &gotStart, &gotPlaying, &gotError};

            crp_play(player, sdpUrl.c_str(), &opt, [](int event, void*, void* ud) {
                auto* c = static_cast<SdpCtx*>(ud);
                std::lock_guard<std::mutex> lock(*c->m);
                if (event == CRP_EV_START) *c->gotStart = true;
                else if (event == CRP_EV_PLAYING) *c->gotPlaying = true;
                else if (event == CRP_EV_ERROR) *c->gotError = true;
                c->cv->notify_all();
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(m);
                CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return gotPlaying || gotError; }));
            }
            CHECK(gotStart);
            CHECK(gotPlaying);
            CHECK(!gotError);

            crp_stop(player);
            crp_destroy(player);
        }
    }

    return true;
}

bool testStreamPullerHttpMjpegAndFastStop()
{
    // 1. Local HTTP MJPEG server with quoted boundary + -- prefix + trailing param + mid-stream res change
    {
        auto jpg1 = encodeTestJpeg(32, 24, AV_PIX_FMT_YUVJ420P, 90);
        auto jpg2 = encodeTestJpeg(64, 48, AV_PIX_FMT_YUVJ420P, 180);
        CHECK(!jpg1.empty() && !jpg2.empty());

        auto makePart = [](const std::vector<uint8_t>& jpg) {
            std::string part = "--myframe\r\nContent-Type: image/jpeg\r\n\r\n";
            part.append(reinterpret_cast<const char*>(jpg.data()), jpg.size());
            part += "\r\n";
            return part;
        };
        std::string part1 = makePart(jpg1);
        std::string part2 = makePart(jpg2);

        std::mutex m;
        std::condition_variable cv;
        bool gotStart = false;
        bool gotPlaying = false;
        bool gotEnd = false;
        bool gotStop = false;
        bool saw32x24 = false;
        bool saw64x48 = false;
        bool serverStopping = false;
        int frameCount = 0;
        bool badFrame = false;

        httplib::Server svr;
        svr.Get("/mjpeg", [&](const httplib::Request&, httplib::Response& res) {
            res.set_chunked_content_provider(
                "multipart/x-mixed-replace; BOUNDARY=\"--myframe\"; charset=utf-8",
                [&](size_t, httplib::DataSink& sink) {
                    if (!sink.write(part1.data(), part1.size()))
                        return false;
                    {
                        std::unique_lock<std::mutex> lock(m);
                        cv.wait_for(lock, std::chrono::seconds(5), [&] { return saw32x24 || serverStopping; });
                        if (serverStopping)
                            return false;
                    }
                    if (!sink.write(part2.data(), part2.size()))
                        return false;
                    {
                        std::unique_lock<std::mutex> lock(m);
                        cv.wait_for(lock, std::chrono::seconds(5), [&] { return saw64x48 || serverStopping; });
                        if (serverStopping)
                            return false;
                    }
                    sink.done();
                    return true;
                });
        });

        int port = svr.bind_to_any_port("127.0.0.1");
        CHECK(port > 0);
        std::thread svrThread([&]() { svr.listen_after_bind(); });

        crp_handle player = crp_create();
        Option opt{};
        opt.video.format = CRP_RGB24;
        opt.video.width = CRP_WIDTH_AUTO;
        opt.video.height = CRP_HEIGHT_AUTO;
        opt.timeout = 5000;

        struct HttpCtx {
            std::mutex* m;
            std::condition_variable* cv;
            bool* gotStart;
            bool* gotPlaying;
            bool* gotEnd;
            bool* gotStop;
            bool* saw32x24;
            bool* saw64x48;
            int* frameCount;
            bool* badFrame;
        } ctx{&m, &cv, &gotStart, &gotPlaying, &gotEnd, &gotStop, &saw32x24, &saw64x48, &frameCount, &badFrame};

        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/mjpeg";
        crp_play(player, url.c_str(), &opt, [](int event, void* data, void* ud) {
            auto* c = static_cast<HttpCtx*>(ud);
            if (event == CRP_EV_NEW_FRAME)
            {
                auto* ev = static_cast<EventData*>(data);
                bool valid = ev != nullptr && ev->frame.data[0] != nullptr &&
                             ev->frame.stride[0] > 0 && ev->frame.format == CRP_RGB24;
                int w = valid ? ev->frame.width : 0;
                int h = valid ? ev->frame.height : 0;
                if (valid)
                {
                    // Read frame buffer while callback owns it
                    volatile uint8_t b = ev->frame.data[0][(h - 1) * ev->frame.stride[0] + w * 3 - 1];
                    (void)b;
                }
                std::lock_guard<std::mutex> lock(*c->m);
                if (!valid)
                    *c->badFrame = true;
                else
                {
                    (*c->frameCount)++;
                    if (w == 32 && h == 24) *c->saw32x24 = true;
                    if (w == 64 && h == 48) *c->saw64x48 = true;
                }
                c->cv->notify_all();
                return;
            }
            std::lock_guard<std::mutex> lock(*c->m);
            if (event == CRP_EV_START) *c->gotStart = true;
            else if (event == CRP_EV_PLAYING) *c->gotPlaying = true;
            else if (event == CRP_EV_END) *c->gotEnd = true;
            else if (event == CRP_EV_STOP) *c->gotStop = true;
            c->cv->notify_all();
        }, &ctx);

        bool waitedEnd = false;
        {
            std::unique_lock<std::mutex> lock(m);
            waitedEnd = cv.wait_for(lock, std::chrono::seconds(5), [&] { return gotEnd; });
        }

        crp_stop(player);
        crp_destroy(player);

        {
            std::lock_guard<std::mutex> lock(m);
            serverStopping = true;
            cv.notify_all();
        }
        svr.stop();
        svrThread.join();

        CHECK(waitedEnd);
        CHECK(gotStart);
        CHECK(gotPlaying);
        CHECK(gotEnd);
        CHECK(gotStop);
        CHECK(!badFrame);
        CHECK(frameCount >= 2);
        CHECK(saw32x24);
        CHECK(saw64x48);
    }

    // 2. Fast crp_stop() on stalled HTTP server (must abort immediately via httpClient->stop())
    {
        std::mutex svrMtx;
        std::condition_variable svrCv;
        bool clientConnected = false;
        bool releaseServer = false;

        httplib::Server svr;
        svr.Get("/stall", [&](const httplib::Request&, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lock(svrMtx);
                clientConnected = true;
            }
            svrCv.notify_all();

            std::unique_lock<std::mutex> lock(svrMtx);
            svrCv.wait_for(lock, std::chrono::seconds(5), [&] { return releaseServer; });
            res.set_content("bye", "text/plain");
        });

        int port = svr.bind_to_any_port("127.0.0.1");
        CHECK(port > 0);
        std::thread svrThread([&]() { svr.listen_after_bind(); });

        crp_handle player = crp_create();
        Option opt{};
        opt.video.format = CRP_RGB24;
        opt.timeout = 5000;

        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/stall";
        crp_play(player, url.c_str(), &opt, [](int, void*, void*) {}, nullptr);

        bool connected = false;
        {
            std::unique_lock<std::mutex> lock(svrMtx);
            connected = svrCv.wait_for(lock, std::chrono::seconds(2), [&] { return clientConnected; });
        }

        auto t0 = std::chrono::steady_clock::now();
        crp_stop(player);
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();

        crp_destroy(player);

        {
            std::lock_guard<std::mutex> lock(svrMtx);
            releaseServer = true;
        }
        svrCv.notify_all();
        svr.stop();
        svrThread.join();

        CHECK(connected);
        CHECK(elapsedMs < 1000);
    }

    // 3. Re-entrant crp_play() inside CRP_EV_STOP must NOT UAF newly created decoder
    //    and must match each session's CRP_EV_STOP callback + userData accurately.
    {
        crp_handle player = crp_create();
        Option opt{};
        opt.video.format = CRP_YUV420P;
        opt.timeout = 500;

        struct SecondCtx {
            std::atomic<int> stopCount{0};
            std::atomic<int> startCount{0};
        } ctx2;

        uint16_t port1 = allocateEphemeralUdpPort();
        uint16_t port2 = allocateEphemeralUdpPort();
        if (port2 == port1)
            port2 = allocateEphemeralUdpPort();
        CHECK(port1 != 0 && port2 != 0);
        std::string url1 = "rtp://127.0.0.1:" + std::to_string(port1);
        std::string url2 = "rtp://127.0.0.1:" + std::to_string(port2);

        struct ReenterCtx {
            crp_handle player;
            Option* opt;
            SecondCtx* ctx2;
            const char* secondUrl;
            std::atomic<int> stopCount{0};
            std::atomic<bool> restarted{false};
        } ctx{player, &opt, &ctx2, url2.c_str()};

        crp_play(player, url1.c_str(), &opt, [](int event, void*, void* ud) {
            auto* c = static_cast<ReenterCtx*>(ud);
            if (event == CRP_EV_STOP)
            {
                int n = c->stopCount.fetch_add(1);
                if (n == 0)
                {
                    c->restarted.store(true);
                    crp_play(c->player, c->secondUrl, c->opt, [](int ev2, void*, void* ud2) {
                        auto* c2 = static_cast<SecondCtx*>(ud2);
                        if (ev2 == CRP_EV_START) c2->startCount.fetch_add(1);
                        else if (ev2 == CRP_EV_STOP) c2->stopCount.fetch_add(1);
                    }, c->ctx2);
                }
            }
        }, &ctx);

        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        crp_stop(player); // triggers CRP_EV_STOP on ctx -> restarts on url2 with ctx2
        CHECK(ctx.restarted.load());
        CHECK(ctx.stopCount.load() == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        crp_stop(player); // stops the restarted stream cleanly -> triggers CRP_EV_STOP on ctx2
        CHECK(ctx.stopCount.load() == 1);
        CHECK(ctx2.stopCount.load() == 1);
        crp_destroy(player);
    }

    // 4. Re-entrant crp_stop() from inside CRP_EV_PLAYING (worker thread) and CRP_EV_NEW_FRAME (callback thread)
    {
        auto jpg = encodeTestJpeg(32, 24, AV_PIX_FMT_YUVJ420P, 120);
        CHECK(!jpg.empty());

        std::string payload;
        for (int i = 0; i < 6; i++)
        {
            payload += "--myframe\r\nContent-Type: image/jpeg\r\n\r\n";
            payload.append(reinterpret_cast<const char*>(jpg.data()), jpg.size());
            payload += "\r\n";
        }

        httplib::Server svr;
        svr.Get("/mjpeg", [&](const httplib::Request&, httplib::Response& res) {
            res.set_content(payload, "multipart/x-mixed-replace; boundary=\"--myframe\"");
        });
        int port = svr.bind_to_any_port("127.0.0.1");
        CHECK(port > 0);
        std::thread svrThread([&]() { svr.listen_after_bind(); });

        std::string url = "http://127.0.0.1:" + std::to_string(port) + "/mjpeg";

        // 4a. crp_stop() from CRP_EV_PLAYING (StreamPuller worker thread) must not EDEADLK
        {
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_RGB24;
            opt.timeout = 2000;

            std::mutex m;
            std::condition_variable cv;
            bool calledStop = false;
            struct PlayStopCtx { crp_handle player; std::mutex* m; std::condition_variable* cv; bool* calledStop; }
                ctx{player, &m, &cv, &calledStop};

            crp_play(player, url.c_str(), &opt, [](int event, void*, void* ud) {
                auto* c = static_cast<PlayStopCtx*>(ud);
                if (event == CRP_EV_PLAYING)
                {
                    crp_stop(c->player);
                    {
                        std::lock_guard<std::mutex> lock(*c->m);
                        *c->calledStop = true;
                    }
                    c->cv->notify_all();
                }
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(m);
                CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return calledStop; }));
            }
            crp_stop(player);
            crp_destroy(player);
        }

        // 4b. crp_stop() from CRP_EV_NEW_FRAME (AsyncCallback thread) must not deadlock or UAF
        {
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_RGB24;
            opt.timeout = 2000;

            std::mutex m;
            std::condition_variable cv;
            bool stoppedFromFrame = false;
            struct FrameStopCtx { crp_handle player; std::mutex* m; std::condition_variable* cv; bool* stopped; }
                ctx{player, &m, &cv, &stoppedFromFrame};

            crp_play(player, url.c_str(), &opt, [](int event, void*, void* ud) {
                auto* c = static_cast<FrameStopCtx*>(ud);
                if (event == CRP_EV_NEW_FRAME)
                {
                    crp_stop(c->player);
                    {
                        std::lock_guard<std::mutex> lock(*c->m);
                        *c->stopped = true;
                    }
                    c->cv->notify_all();
                }
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(m);
                CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return stoppedFromFrame; }));
            }
            crp_stop(player);
            crp_destroy(player);
        }

        // 4c. Re-entrant crp_stop() + crp_play() from inside CRP_EV_NEW_FRAME with a NEW callback & userData:
        //     must not deadlock, must deliver session 1's CRP_EV_STOP to cb1/ctx1 (no mismatch),
        //     and must deliver session 2's frames to cb2/ctx2 with zero UAF!
        {
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_RGB24;
            opt.timeout = 2000;

            struct Session2Ctx {
                std::mutex m;
                std::condition_variable cv;
                int frames = 0;
                int stops = 0;
                bool badFrame = false;
            } ctx2;

            struct Session1Ctx {
                crp_handle player;
                std::string url;
                Option* opt;
                Session2Ctx* ctx2;
                std::atomic<int> stops{0};
                std::atomic<bool> switched{false};
            } ctx1{player, url, &opt, &ctx2};

            crp_play(player, url.c_str(), &opt, [](int event, void* data, void* ud) {
                auto* c1 = static_cast<Session1Ctx*>(ud);
                if (event == CRP_EV_STOP)
                {
                    c1->stops.fetch_add(1);
                    return;
                }
                if (event == CRP_EV_NEW_FRAME)
                {
                    auto* ev = static_cast<EventData*>(data);
                    if (ev && ev->frame.data[0])
                    {
                        volatile uint8_t b = ev->frame.data[0][0];
                        (void)b;
                    }
                    bool expected = false;
                    if (c1->switched.compare_exchange_strong(expected, true))
                    {
                        crp_stop(c1->player);
                        // Session 1's frame buffer must still be readable after crp_stop() deleted VideoDecoder!
                        if (ev && ev->frame.data[0])
                        {
                            volatile uint8_t b2 = ev->frame.data[0][(ev->frame.height - 1) * ev->frame.stride[0]];
                            (void)b2;
                        }
                        crp_play(c1->player, c1->url.c_str(), c1->opt, [](int ev2, void* d2, void* ud2) {
                            auto* c2 = static_cast<Session2Ctx*>(ud2);
                            if (ev2 == CRP_EV_NEW_FRAME)
                            {
                                auto* e2 = static_cast<EventData*>(d2);
                                bool ok = e2 != nullptr && e2->frame.data[0] != nullptr &&
                                          e2->frame.width == 32 && e2->frame.height == 24 && e2->frame.stride[0] > 0;
                                if (ok)
                                {
                                    volatile uint8_t px = e2->frame.data[0][(e2->frame.height - 1) * e2->frame.stride[0]];
                                    (void)px;
                                }
                                {
                                    std::lock_guard<std::mutex> lock(c2->m);
                                    if (!ok) c2->badFrame = true;
                                    c2->frames++;
                                }
                                c2->cv.notify_all();
                            }
                            else if (ev2 == CRP_EV_STOP)
                            {
                                {
                                    std::lock_guard<std::mutex> lock(c2->m);
                                    c2->stops++;
                                }
                                c2->cv.notify_all();
                            }
                        }, c1->ctx2);
                    }
                }
            }, &ctx1);

            {
                std::unique_lock<std::mutex> lock(ctx2.m);
                CHECK(ctx2.cv.wait_for(lock, std::chrono::seconds(3), [&] { return ctx2.frames >= 1; }));
            }
            CHECK(ctx1.switched.load());
            CHECK(ctx1.stops.load() == 1);
            CHECK(!ctx2.badFrame);

            crp_stop(player);
            crp_destroy(player);
            CHECK(ctx2.stops == 1);
            CHECK(ctx1.stops.load() == 1);
        }

        // 4d. crp_replay() after crp_stop() must restart AsyncCallback worker and deliver frames
        {
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_RGB24;
            opt.timeout = 2000;

            struct ReplayCtx {
                std::mutex m;
                std::condition_variable cv;
                int frames = 0;
            } ctx;

            crp_play(player, url.c_str(), &opt, [](int event, void*, void* ud) {
                auto* c = static_cast<ReplayCtx*>(ud);
                if (event == CRP_EV_NEW_FRAME)
                {
                    {
                        std::lock_guard<std::mutex> lock(c->m);
                        c->frames++;
                    }
                    c->cv.notify_all();
                }
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(ctx.m);
                CHECK(ctx.cv.wait_for(lock, std::chrono::seconds(3), [&] { return ctx.frames >= 1; }));
            }
            crp_stop(player);

            int framesBeforeReplay = 0;
            {
                std::lock_guard<std::mutex> lock(ctx.m);
                framesBeforeReplay = ctx.frames;
            }
            crp_replay(player);
            {
                std::unique_lock<std::mutex> lock(ctx.m);
                CHECK(ctx.cv.wait_for(lock, std::chrono::seconds(3), [&] { return ctx.frames > framesBeforeReplay; }));
            }
            crp_stop(player);
            crp_destroy(player);
        }

        // 4e. Re-entrant crp_destroy() from inside CRP_EV_NEW_FRAME must not UAF FrameSlot or AsyncCallback::State
        {
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_RGB24;
            opt.timeout = 2000;

            struct SelfDestroyCtx {
                crp_handle player;
                std::mutex m;
                std::condition_variable cv;
                bool destroyed = false;
                bool frameReadableAfterDestroy = false;
            };
            SelfDestroyCtx ctx{player, {}, {}, false, false};

            crp_play(player, url.c_str(), &opt, [](int event, void* data, void* ud) {
                auto* c = static_cast<SelfDestroyCtx*>(ud);
                if (event == CRP_EV_NEW_FRAME)
                {
                    auto* ev = static_cast<EventData*>(data);
                    bool okBefore = (ev && ev->frame.data[0] && ev->frame.height > 0 && ev->frame.stride[0] > 0);
                    crp_destroy(c->player);
                    bool okAfter = false;
                    if (okBefore)
                    {
                        volatile uint8_t px = ev->frame.data[0][(ev->frame.height - 1) * ev->frame.stride[0]];
                        (void)px;
                        okAfter = true;
                    }
                    {
                        std::lock_guard<std::mutex> lock(c->m);
                        c->frameReadableAfterDestroy = okAfter;
                        c->destroyed = true;
                        c->cv.notify_all();
                    }
                }
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(ctx.m);
                CHECK(ctx.cv.wait_for(lock, std::chrono::seconds(3), [&] { return ctx.destroyed; }));
            }
            CHECK(ctx.frameReadableAfterDestroy);
            // Allow detached callback worker to finish unwinding after CRP_EV_NEW_FRAME returns
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }

        // 4f. Concurrent crp_stop() from main thread racing with crp_stop() inside CRP_EV_NEW_FRAME (must not deadlock)
        for (int iter = 0; iter < 5; iter++)
        {
            crp_handle player = crp_create();
            Option opt{};
            opt.video.format = CRP_RGB24;
            opt.timeout = 2000;

            struct RaceStopCtx {
                crp_handle player;
                std::mutex m;
                std::condition_variable cv;
                bool enteredFrame = false;
                bool callbackDone = false;
            };
            RaceStopCtx ctx{player, {}, {}, false, false};

            crp_play(player, url.c_str(), &opt, [](int event, void*, void* ud) {
                auto* c = static_cast<RaceStopCtx*>(ud);
                if (event == CRP_EV_NEW_FRAME)
                {
                    {
                        std::lock_guard<std::mutex> lock(c->m);
                        c->enteredFrame = true;
                        c->cv.notify_all();
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    crp_stop(c->player);
                    {
                        std::lock_guard<std::mutex> lock(c->m);
                        c->callbackDone = true;
                        c->cv.notify_all();
                    }
                }
            }, &ctx);

            {
                std::unique_lock<std::mutex> lock(ctx.m);
                CHECK(ctx.cv.wait_for(lock, std::chrono::seconds(3), [&] { return ctx.enteredFrame; }));
            }
            crp_stop(player);
            {
                std::unique_lock<std::mutex> lock(ctx.m);
                CHECK(ctx.cv.wait_for(lock, std::chrono::seconds(3), [&] { return ctx.callbackDone; }));
            }
            crp_destroy(player);
        }

        svr.stop();
        svrThread.join();
    }

    return true;
}

} // namespace

int main()
{
    struct TestCase
    {
        const char* name;
        bool (*fn)();
    };

    const TestCase tests[] = {
        {"c_abi", testCAbi},
        {"matcher", testMatcher},
        {"http_sink", testHTTPSink},
        {"async_callback", testAsyncCallback},
        {"video_decoder", testVideoDecoder},
        {"audio_decoder", testAudioDecoder},
        {"stream_puller_rtp_sdp", testStreamPullerRtpAndSdp},
        {"stream_puller_http_mjpeg_fast_stop", testStreamPullerHttpMjpegAndFastStop},
    };

    int failed = 0;
    for (const auto& tc : tests)
    {
        printf("[ RUN      ] %s\n", tc.name);
        fflush(stdout);
        auto t0 = std::chrono::steady_clock::now();
        bool ok = tc.fn();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        if (ok)
        {
            printf("[       OK ] %s (%lld ms)\n", tc.name, static_cast<long long>(ms));
        }
        else
        {
            printf("[  FAILED  ] %s (%lld ms)\n", tc.name, static_cast<long long>(ms));
            failed++;
        }
        fflush(stdout);
    }

    if (failed > 0)
    {
        fprintf(stderr, "%d test(s) failed.\n", failed);
        return 1;
    }
    printf("All %zu unit tests passed.\n", sizeof(tests) / sizeof(tests[0]));
    return 0;
}
