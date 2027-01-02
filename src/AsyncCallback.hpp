#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include "compat.h"

template <typename... Args>
class AsyncCallback
{
public:
    using Callback = std::function<void(Args...)>;

    AsyncCallback() : state(std::make_shared<State>()) {}
    AsyncCallback(const AsyncCallback&) = delete;
    AsyncCallback& operator=(const AsyncCallback&) = delete;

    template <typename T, typename = std::enable_if_t<!std::is_same_v<std::decay_t<T>, AsyncCallback>>>
    AsyncCallback(T&& cb) : state(std::make_shared<State>())
    {
        setCallback(std::forward<T>(cb));
        ensureStarted();
    }

    ~AsyncCallback()
    {
        finish();
    }

    template <typename T, typename = std::enable_if_t<!std::is_same_v<std::decay_t<T>, AsyncCallback>>>
    AsyncCallback& operator=(T&& cb)
    {
        finish();
        setCallback(std::forward<T>(cb));
        ensureStarted();
        return *this;
    }

    template <typename T>
    void setCallback(T&& cb)
    {
        auto s = state;
        Callback oldCb;
        {
            std::lock_guard<CRPMutex> lock(s->mtx);
            oldCb = std::move(s->callback);
            s->callback = std::forward<T>(cb);
        }
    }

    Callback copyCallback() const
    {
        auto s = state;
        std::lock_guard<CRPMutex> lock(s->mtx);
        return s->callback;
    }

    void ensureStarted()
    {
        auto s = state;
        std::function<void()> oldNext;
        {
            std::lock_guard<CRPMutex> lock(s->mtx);
            if (!s->callback || thread.joinable())
                return;
            uint64_t myGen = ++s->generation;
            thread = CRPThread(&AsyncCallback::loop, s, myGen);
            if (thread.joinable())
            {
                CRPThreadId tid = thread.get_id();
                s->stopping = false;
                s->busy = false;
                oldNext = std::move(s->next);
                s->next = nullptr;
                s->workerThreadId = tid;
                s->liveWorkers.push_back({tid, myGen});
            }
            else
            {
                s->stopping = true;
                s->workerThreadId = CRPThreadId();
            }
        }
        oldNext = nullptr;
    }

    void finish()
    {
        auto s = state;
        CRPThread toJoin;
        std::function<void()> oldNext;
        bool toJoinIsSelf = false;
        bool onCallbackThread = false;
        {
            std::lock_guard<CRPMutex> lock(s->mtx);
            ++s->generation;
            s->stopping = true;
            s->busy = false;
            oldNext = std::move(s->next);
            s->next = nullptr;
            CRPThreadId self = crp_current_thread_id();
            toJoinIsSelf = (s->workerThreadId != CRPThreadId() && self == s->workerThreadId);
            onCallbackThread = isOnCallbackThreadLocked(*s);
            s->workerThreadId = CRPThreadId();
            toJoin = std::move(thread);
        }
        s->cv.notify_all();
        oldNext = nullptr;
        if (toJoin.joinable())
        {
            if (toJoinIsSelf)
                toJoin.detach();
            else
                toJoin.join();
        }
        if (!onCallbackThread)
        {
            std::unique_lock<CRPMutex> lock(s->mtx);
            s->cv.wait(lock, [&] { return !hasRetiredWorkersLocked(*s); });
        }
    }

    void waitForRetiredWorkers()
    {
        auto s = state;
        std::unique_lock<CRPMutex> lock(s->mtx);
        if (isOnCallbackThreadLocked(*s))
            return;
        s->cv.wait(lock, [&] { return !hasRetiredWorkersLocked(*s); });
    }

    template <typename... T>
    void invokeWithOwner(std::shared_ptr<void> owner, T&&... args)
    {
        auto s = state;
        auto bound = std::make_tuple(std::forward<T>(args)...);
        std::function<void()> oldNext;
        bool queued = false;
        {
            std::lock_guard<CRPMutex> lock(s->mtx);
            if (!s->stopping && s->callback)
            {
                Callback cbCopy = s->callback;
                auto task = [cb = std::move(cbCopy),
                             owner = std::move(owner),
                             bound = std::move(bound)]() mutable {
                    (void)owner;
                    std::apply(cb, std::move(bound));
                };
                oldNext = std::move(s->next);
                s->next = std::move(task);
                queued = true;
            }
        }
        // Destroy any overwritten task (and its owner) outside the lock before returning.
        oldNext = nullptr;
        if (queued)
            s->cv.notify_all();
    }

    template <typename... T>
    void invoke(T&&... args)
    {
        invokeWithOwner(nullptr, std::forward<T>(args)...);
    }

    template <typename... T>
    void invokeSync(T&&... args)
    {
        Callback cbCopy = copyCallback();
        if (!cbCopy)
            return;
        cbCopy(std::forward<T>(args)...);
    }

    template <typename... T>
    void operator()(T&&... args)
    {
        invoke(std::forward<T>(args)...);
    }

    void wait()
    {
        auto s = state;
        std::unique_lock<CRPMutex> lock(s->mtx);
        if (isOnCallbackThreadLocked(*s))
            return;
        s->cv.wait(lock, [&] { return !s->busy && (!s->next || s->stopping); });
    }

    bool isOnCallbackThread() const
    {
        auto s = state;
        std::lock_guard<CRPMutex> lock(s->mtx);
        return isOnCallbackThreadLocked(*s);
    }

private:
    struct LiveWorker
    {
        CRPThreadId tid;
        uint64_t gen;
    };

    struct State
    {
        mutable CRPMutex mtx;
        CRPCondVar cv;
        Callback callback;
        std::function<void()> next;
        bool busy = false;
        bool stopping = true;
        uint64_t generation = 0;
        CRPThreadId workerThreadId{};
        std::vector<LiveWorker> liveWorkers;
    };

    static bool isOnCallbackThreadLocked(const State& s)
    {
        CRPThreadId self = crp_current_thread_id();
        if (self == CRPThreadId())
            return false;
        for (const auto& w : s.liveWorkers)
        {
            if (w.tid == self)
                return true;
        }
        return false;
    }

    static bool hasRetiredWorkersLocked(const State& s)
    {
        for (const auto& w : s.liveWorkers)
        {
            if (s.stopping || w.gen != s.generation)
                return true;
        }
        return false;
    }

    static void loop(std::shared_ptr<State> s, uint64_t myGen)
    {
        struct WorkerExitGuard
        {
            std::shared_ptr<State> s;
            uint64_t gen;
            ~WorkerExitGuard()
            {
                CRPThreadId self = crp_current_thread_id();
                {
                    std::lock_guard<CRPMutex> lock(s->mtx);
                    for (auto it = s->liveWorkers.begin(); it != s->liveWorkers.end(); ++it)
                    {
                        if (it->tid == self && it->gen == gen)
                        {
                            s->liveWorkers.erase(it);
                            break;
                        }
                    }
                }
                s->cv.notify_all();
            }
        } exitGuard{s, myGen};

        while (true)
        {
            struct BusyGuard
            {
                std::shared_ptr<State> s;
                uint64_t gen;
                bool active = false;
                ~BusyGuard()
                {
                    if (!active)
                        return;
                    bool shouldNotify = false;
                    {
                        std::lock_guard<CRPMutex> lock(s->mtx);
                        if (s->generation == gen)
                        {
                            s->busy = false;
                            shouldNotify = true;
                        }
                    }
                    if (shouldNotify)
                        s->cv.notify_all();
                }
            } guard{s, myGen, false};

            std::function<void()> task;
            {
                std::unique_lock<CRPMutex> lock(s->mtx);
                s->cv.wait(lock, [&] {
                    return s->stopping || s->generation != myGen || static_cast<bool>(s->next);
                });
                if (s->stopping || s->generation != myGen)
                    break;
                task = std::move(s->next);
                s->next = nullptr;
                s->busy = true;
                guard.active = true;
            }
            task();
            // `task` is destroyed before `guard`, releasing any captured owner before clearing `busy`.
        }
    }

private:
    std::shared_ptr<State> state;
    CRPThread thread;
};
