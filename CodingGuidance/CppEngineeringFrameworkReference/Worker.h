#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <cstdio>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <utility>

// A single-worker adapter for a standalone example. Replace it with the
// project's executor if it provides FIFO submission, a drain barrier and join.
class Worker final {
public:
    using Task = std::function<void()>;

    Worker() : mThread([this] { loop(); }) {}
    ~Worker() { shutdown(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    static bool onWorkerThread() noexcept { return sCurrent != nullptr; }
    bool isCurrentWorker() const noexcept { return sCurrent == this; }

    bool isStopped() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return mStopping;
    }

    /// A false result means the task was never accepted.
    bool post(Task task)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!task || mStopping || mQueue.size() >= 1024) return false;
        mQueue.push_back(std::move(task));
        ++mSubmitted;
        mChanged.notify_one();
        return true;
    }

    /// Wait for tasks already accepted, including their captured resources.
    void drain()
    {
        if (isCurrentWorker()) throw std::logic_error("worker cannot drain itself");
        std::unique_lock<std::mutex> lock(mMutex);
        const auto target = mSubmitted;
        mDone.wait(lock, [this, target] { return mCompleted >= target; });
    }

    /// Called by the owner, outside any module lock.
    bool shutdown()
    {
        if (isCurrentWorker()) return false;
        std::lock_guard<std::mutex> join(mJoin);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mStopping = true;
        }
        mChanged.notify_one();
        if (mThread.joinable()) mThread.join();
        return true;
    }

private:
    void loop()
    {
        sCurrent = this;
        std::unique_lock<std::mutex> lock(mMutex);
        for (;;) {
            mChanged.wait(lock, [this] { return mStopping || !mQueue.empty(); });
            if (mQueue.empty()) break;
            auto task = std::move(mQueue.front());
            mQueue.pop_front();
            lock.unlock();
            try {
                task();
            } catch (...) {
                std::fputs("Unhandled worker exception outside the module\n", stderr);
            }
            task = {};
            lock.lock();
            ++mCompleted;
            mDone.notify_all();
        }
        sCurrent = nullptr;
    }

    inline static thread_local Worker* sCurrent{nullptr};
    mutable std::mutex mMutex;
    std::mutex mJoin;
    std::condition_variable mChanged, mDone;
    std::deque<Task> mQueue;
    std::size_t mSubmitted{0}, mCompleted{0};
    bool mStopping{false};
    std::thread mThread; // constructed last
};
