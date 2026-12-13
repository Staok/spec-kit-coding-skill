#include "Module.h"

#include <cerrno>
#include <utility>

struct Module::Session {
    std::atomic<bool> open{false};
    std::shared_ptr<Worker> work;
    Task fault;
    std::function<bool()> ready;

    static Submit bind(const std::shared_ptr<Session>& session)
    {
        return [weak = std::weak_ptr<Session>(session)](Task task) -> int32_t {
            auto run = weak.lock();
            if (!task) return -EINVAL;
            if (!run || !run->open) return -ECANCELED;
            if (run->ready && !run->ready()) return -EAGAIN;
            const bool accepted = run->work->post([weak, task = std::move(task)] {
                auto current = weak.lock();
                if (!current || !current->open) return;
                try {
                    if (!current->ready || current->ready()) task();
                } catch (...) {
                    current->open = false;
                    if (current->fault) {
                        try { current->fault(); } catch (...) { /* keep the worker joinable */ }
                    }
                }
            });
            return accepted ? 0 : -EAGAIN;
        };
    }
};

bool Module::getIsRunning() const noexcept
{
    auto session = std::atomic_load(&mSession);
    return mState == ModuleState::Started && session && session->open;
}

Module::~Module()
{
    stop();
}

std::shared_ptr<Module> Module::getInstPtr()
{
    static auto instance = std::make_shared<Module>();
    return instance;
}

int32_t Module::setParas(const std::string& endpointName, int servicePort)
{
    if (endpointName.empty() || servicePort <= 0 || servicePort > 65535) return -EINVAL;
    if (mState != ModuleState::Stopped) return -EBUSY;
    std::lock_guard<std::mutex> lock(mLifecycle);
    if (mState != ModuleState::Stopped) return -EBUSY;
    mEndpoint = endpointName;
    mPort = servicePort;
    return 0;
}

int32_t Module::setHooks(Hooks hooks)
{
    if (mState != ModuleState::Stopped) return -EBUSY;
    std::lock_guard<std::mutex> lock(mLifecycle);
    if (mState != ModuleState::Stopped) return -EBUSY;
    std::swap(mHooks, hooks);
    return 0;
}

int32_t Module::setThreadPoolInst(std::shared_ptr<Worker> work,
                                   std::shared_ptr<Worker> dispatch,
                                   std::shared_ptr<Worker> input)
{
    if (!work || work->isStopped() || (dispatch && dispatch->isStopped())
            || (input && input->isStopped()) || work == input || work == dispatch
            || (input && input == dispatch)) return -EINVAL;
    if (mState != ModuleState::Stopped) return -EBUSY;
    std::lock_guard<std::mutex> lock(mLifecycle);
    if (mState != ModuleState::Stopped) return -EBUSY;
    mWork.swap(work);
    mDispatch.swap(dispatch);
    mInput.swap(input);
    return 0;
}

int32_t Module::clearThreadPoolInst()
{
    if (mState != ModuleState::Stopped) return -EBUSY;
    std::lock_guard<std::mutex> lock(mLifecycle);
    if (mState != ModuleState::Stopped) return -EBUSY;
    if ((mWork && !mWork->isStopped()) || (mDispatch && !mDispatch->isStopped())
            || (mInput && !mInput->isStopped())) return -EBUSY;
    mInput.reset();
    mDispatch.reset();
    mWork.reset();
    return 0;
}

int32_t Module::run()
{
    if (Worker::onWorkerThread()) return -EDEADLK;
    std::lock_guard<std::mutex> lock(mLifecycle);
    if (mState == ModuleState::Started) return getIsRunning() ? 0 : -EIO;
    if (mEndpoint.empty() || !mWork || mWork->isStopped()
            || (mInput && mInput->isStopped()) || (mDispatch && mDispatch->isStopped())) {
        return -EINVAL;
    }
    mState = ModuleState::Starting;
    int32_t rc = -EIO;
    try {
        auto run = std::make_shared<Session>();
        run->work = mWork;
        run->fault = mHooks.fault;
        run->ready = mHooks.ready;
        std::atomic_store(&mSession, run);
        rc = mHooks.start ? mHooks.start(Session::bind(run)) : 0;
        if (rc == 0) {
            mState = ModuleState::Started;
            run->open = true;
            return 0;
        }
    } catch (...) {
        rc = -EIO;
    }
    teardown();
    return rc < 0 ? rc : -EIO;
}

Module::Submit Module::sender() const
{
    return Session::bind(std::atomic_load(&mSession));
}

int32_t Module::stop()
{
    if (Worker::onWorkerThread()) return -EDEADLK;
    std::lock_guard<std::mutex> lock(mLifecycle);
    if (mState == ModuleState::Stopped) return 0;
    return teardown();
}

int32_t Module::teardown()
{
    mState = ModuleState::Stopping;
    int32_t rc = 0;
    if (auto run = std::atomic_exchange(&mSession, std::shared_ptr<Session>{})) {
        run->open = false;
        try {
            if (mHooks.stop) mHooks.stop();
        } catch (...) {
            rc = -EIO;
        }
        if (mInput) mInput->drain();
        if (mDispatch) mDispatch->drain();
        mWork->drain();
        try {
            if (mHooks.close) mHooks.close();
        } catch (...) {
            rc = -EIO;
        }
    }
    mState = ModuleState::Stopped;
    return rc;
}
