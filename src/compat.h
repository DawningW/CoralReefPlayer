#pragma once

#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

using CRPThread = std::thread;
using CRPThreadId = std::thread::id;
using CRPMutex = std::mutex;
using CRPCondVar = std::condition_variable;
using CRPFlag = std::atomic_flag;

inline CRPThreadId crp_current_thread_id() noexcept
{
    return std::this_thread::get_id();
}

#else

#include <exception>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <emscripten.h>
extern "C"
{
#include "emft-pthread.h"
}

class CRPThread
{
public:
    typedef emfiber_pthread_t native_handle_type;
    typedef emfiber_pthread_t id;

    CRPThread() noexcept : m_handle(nullptr) {}

    template <class F, class ...Args>
    explicit CRPThread(F&& f, Args&&... args) : m_handle(nullptr)
    {
        auto entry = new std::function<void()>;
        *entry = std::bind(std::forward<F>(f), std::forward<Args>(args)...);
        if (emfiber_pthread_create(&m_handle, nullptr, [](void* arg) -> void*
        {
            auto entry = static_cast<std::function<void()>*>(arg);
            (*entry)();
            delete entry;
            return nullptr;
        }, entry) != 0)
        {
            delete entry;
            m_handle = nullptr;
        }
    }

    ~CRPThread()
    {
        if (joinable())
        {
            std::terminate();
        }
    }

    CRPThread(const CRPThread&) = delete;
    CRPThread(CRPThread&& t) noexcept : m_handle(t.m_handle)
    {
        t.m_handle = nullptr;
    }

    CRPThread& operator=(const CRPThread&) = delete;
    CRPThread& operator=(CRPThread&& t) noexcept
    {
        if (joinable())
        {
            std::terminate();
        }
        m_handle = t.m_handle;
        t.m_handle = nullptr;
        return *this;
    }

    void swap(CRPThread& t) noexcept
    {
        std::swap(m_handle, t.m_handle);
    }

    bool joinable() const noexcept
    {
        return m_handle != nullptr;
    }

    id get_id() const noexcept
    {
        return m_handle;
    }

    void join()
    {
        if (!joinable())
        {
            throw std::runtime_error("Thread not joinable");
        }
        emfiber_pthread_join(m_handle, nullptr);
        m_handle = nullptr;
    }

    void detach()
    {
        if (!joinable())
        {
            throw std::runtime_error("Thread not joinable");
        }
        m_handle = nullptr;
    }

    native_handle_type native_handle()
    {
        return m_handle;
    }

private:
    native_handle_type m_handle;
};

using CRPThreadId = CRPThread::id;

inline CRPThreadId crp_current_thread_id() noexcept
{
    return emfiber_pthread_self();
}

class CRPMutex
{
public:
    CRPMutex() noexcept
    {
        emfiber_pthread_mutex_init(&m_mutex, nullptr);
    }

    ~CRPMutex()
    {
        emfiber_pthread_mutex_destroy(&m_mutex);
    }

    CRPMutex(const CRPMutex&) = delete;
    CRPMutex& operator=(const CRPMutex&) = delete;

    void lock()
    {
        if (emfiber_pthread_mutex_trylock(&m_mutex) != 0)
        {
            emfiber_pthread_mutex_lock(&m_mutex);
        }
    }

    bool try_lock()
    {
        return emfiber_pthread_mutex_trylock(&m_mutex) == 0;
    }

    void unlock()
    {
        emfiber_pthread_mutex_unlock(&m_mutex);
    }

    emfiber_pthread_mutex_t* native_handle() noexcept
    {
        return &m_mutex;
    }

private:
    emfiber_pthread_mutex_t m_mutex;
};

class CRPCondVar
{
public:
    CRPCondVar() noexcept
    {
        emfiber_pthread_cond_init(&m_cond, nullptr);
    }

    ~CRPCondVar()
    {
        emfiber_pthread_cond_destroy(&m_cond);
    }

    CRPCondVar(const CRPCondVar&) = delete;
    CRPCondVar& operator=(const CRPCondVar&) = delete;

    void notify_one() noexcept
    {
        emfiber_pthread_cond_signal(&m_cond);
    }

    void notify_all() noexcept
    {
        emfiber_pthread_cond_broadcast(&m_cond);
    }

    void wait(std::unique_lock<CRPMutex>& lock)
    {
        emfiber_pthread_cond_wait(&m_cond, lock.mutex()->native_handle());
    }

    template <typename Pred>
    void wait(std::unique_lock<CRPMutex>& lock, Pred pred)
    {
        while (!pred())
        {
            wait(lock);
        }
    }

private:
    emfiber_pthread_cond_t m_cond;
};

struct CRPFlag
{
    CRPFlag() noexcept : m_state(false)
    {
        emfiber_pthread_mutex_init(&m_mutex, nullptr);
        emfiber_pthread_cond_init(&m_cond, nullptr);
    }

    ~CRPFlag()
    {
        emfiber_pthread_cond_destroy(&m_cond);
        emfiber_pthread_mutex_destroy(&m_mutex);
    }

    CRPFlag(const CRPFlag&) = delete;
    CRPFlag& operator=(const CRPFlag&) = delete;

    bool test() noexcept
    {
        lockMutex();
        bool ret = m_state;
        emfiber_pthread_mutex_unlock(&m_mutex);
        return ret;
    }

    bool test_and_set() noexcept
    {
        lockMutex();
        bool ret = m_state;
        m_state = true;
        emfiber_pthread_mutex_unlock(&m_mutex);
        return ret;
    }

    void clear() noexcept
    {
        lockMutex();
        m_state = false;
        emfiber_pthread_mutex_unlock(&m_mutex);
        notify_all();
    }

    void wait(bool old) const noexcept
    {
        lockMutex();
        while (m_state == old)
        {
            emfiber_pthread_cond_wait(&m_cond, &m_mutex);
        }
        emfiber_pthread_mutex_unlock(&m_mutex);
    }

    void notify_one() noexcept
    {
        emfiber_pthread_cond_signal(&m_cond);
    }

    void notify_all() noexcept
    {
        emfiber_pthread_cond_broadcast(&m_cond);
    }

private:
    void lockMutex() const noexcept
    {
        if (emfiber_pthread_mutex_trylock(&m_mutex) != 0)
        {
            emfiber_pthread_mutex_lock(&m_mutex);
        }
    }

    bool m_state;
    mutable emfiber_pthread_mutex_t m_mutex;
    mutable emfiber_pthread_cond_t m_cond;
};

#undef ATOMIC_FLAG_INIT
#define ATOMIC_FLAG_INIT CRPFlag()

#endif
