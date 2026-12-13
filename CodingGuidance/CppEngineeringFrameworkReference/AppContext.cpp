#include "AppContext.h"
#include <cstdio>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace {

// A handler only marks its generation. It never locks, logs or re-arms a timer.
static_assert(std::atomic<unsigned>::is_always_lock_free);
std::atomic<unsigned> signalRun{0};

void onStopSignal(int)
{
    unsigned token = signalRun.load();
    if (token != 0) signalRun.compare_exchange_strong(token, token | 1U);
}

class SignalScope {
public:
    bool install(unsigned token)
    {
        signalRun.store(token);
        for (int signo : signals) {
#ifdef _WIN32
            auto old = std::signal(signo, onStopSignal);
            if (old == SIG_ERR) return false;
            previous[count++] = old;
#else
            struct sigaction action{};
            sigemptyset(&action.sa_mask);
            action.sa_handler = signo == SIGPIPE ? SIG_IGN : onStopSignal;
            action.sa_flags = SA_RESTART;
            if (sigaction(signo, &action, &previous[count]) != 0) return false;
            ++count;
#endif
        }
        return true;
    }

    ~SignalScope()
    {
        signalRun.store(0);
        while (count) {
            --count;
#ifdef _WIN32
            std::signal(signals[count], previous[count]);
#else
            sigaction(signals[count], &previous[count], nullptr);
#endif
        }
    }

private:
    unsigned count{0};
#ifdef _WIN32
    static constexpr int signals[] = {SIGINT, SIGTERM, SIGBREAK};
    using Handler = void (*)(int);
    Handler previous[std::size(signals)]{};
#else
    static constexpr int signals[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE};
    struct sigaction previous[std::size(signals)]{};
#endif
};

} // namespace

AppContext::AppContext() = default;

AppContext::~AppContext()
{
    if (stop() != 0) std::_Exit(EXIT_FAILURE);
}

AppContext& AppContext::inst()
{
    static AppContext instance;
    return instance;
}

int32_t AppContext::setArgcArgv(int argc, char** argv)
{
    if (argc <= 0 || !argv) return -EINVAL;
    std::vector<std::string> args;
    args.reserve(argc);
    for (int i = 0; i < argc; ++i) {
        if (!argv[i]) return -EINVAL;
        args.emplace_back(argv[i]);
    }
    std::lock_guard<std::mutex> lock(mConfigMutex);
    if (mInitRunState != AppState::Stopped) return -EBUSY;
    mArgs.swap(args);
    return 0;
}

int32_t AppContext::setLoopCallback(std::function<void()> cb)
{
    std::lock_guard<std::mutex> lock(mConfigMutex);
    if (mInitRunState != AppState::Stopped) return -EBUSY;
    mLoopCallback.swap(cb);
    return 0;
}

bool AppContext::stopping() const
{
    return mInitRunState == AppState::Stopping || (signalRun.load() & 1U);
}

bool AppContext::getIsRunning() const
{
    return mInitRunState == AppState::Started && !stopping();
}

void AppContext::fail(int32_t error)
{
    std::lock_guard<std::mutex> lock(mConfigMutex);
    if (mInitRunState == AppState::Stopped) return;
    if (mFailure == 0 && error < 0) mFailure = error;
    mInitRunState = AppState::Stopping;
    mChanged.notify_all();
}

void AppContext::requestStop()
{
    fail(0);
}

int32_t AppContext::stop()
{
    std::unique_lock<std::mutex> lock(mConfigMutex);
    if (mInitRunState == AppState::Stopped) return 0;
    const auto id = mRunId;
    mInitRunState = AppState::Stopping;
    mChanged.notify_all();
    if (mRunThreadId == std::this_thread::get_id() || Worker::onWorkerThread()) {
        return -EINPROGRESS;
    }
    return mChanged.wait_for(lock, std::chrono::seconds(kShutdownTimeoutS),
                             [this, id] { return mCompleted >= id; }) ? 0 : -ETIMEDOUT;
}

int32_t AppContext::run()
{
    {
        std::lock_guard<std::mutex> lock(mConfigMutex);
        if (mInitRunState != AppState::Stopped) return -EBUSY;
        if (mArgs.empty()) return -EINVAL;
        ++mRunId;
        mRunThreadId = std::this_thread::get_id();
        mFailure = 0;
        mInitRunState = AppState::Starting;
    }

    {
        SignalScope handlers;
        std::thread watchdog;
        bool finished = false;
        try {
            if (!handlers.install(2U * (1U + static_cast<unsigned>(mRunId % 0x7fffffffU)))) {
                fail(-EIO);
            } else {
                // The deadline belongs to this run and starts only once.
                watchdog = std::thread([this, &finished] {
                    std::unique_lock<std::mutex> lock(mConfigMutex);
                    while (!finished && !stopping()) {
                        mChanged.wait_for(lock, std::chrono::milliseconds(50));
                    }
                    if (!mChanged.wait_for(lock, std::chrono::seconds(kShutdownTimeoutS),
                                           [&finished] { return finished; })) {
                        std::_Exit(124);
                    }
                });

                const int rc = stopping() ? -ECANCELED : init();
                if (rc < 0 && !(rc == -ECANCELED && stopping())) fail(rc);
                AppState starting = AppState::Starting;
                if (rc == 0 && !stopping() &&
                    mInitRunState.compare_exchange_strong(starting, AppState::Started)) {
                    while (getIsRunning()) {
                        if (mLoopCallback) {
                            mLoopCallback();
                        } else {
                            std::unique_lock<std::mutex> lock(mConfigMutex);
                            mChanged.wait_for(lock, std::chrono::milliseconds(100),
                                              [this] { return stopping(); });
                        }
                    }
                }
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "Application failed: %s\n", e.what());
            fail(-EIO);
        } catch (...) {
            fail(-EIO);
        }

        requestStop();
        deinit();
        {
            std::lock_guard<std::mutex> lock(mConfigMutex);
            finished = true;
            mChanged.notify_all();
        }
        if (watchdog.joinable()) watchdog.join();
    }

    std::lock_guard<std::mutex> lock(mConfigMutex);
    mRunThreadId = {};
    mCompleted = mRunId;
    mInitRunState = AppState::Stopped;
    mChanged.notify_all();
    return mFailure;
}

int32_t AppContext::init()
{
    // Supply real endpoint adapters at the application boundary.
    const char* names[] = {"device", "control", "gateway"};
    for (size_t i = 0; i < Count; ++i) {
        if (stopping()) return -ECANCELED;
        auto& module = mModules[i];
        int32_t rc = module.setParas(names[i], 9000 + static_cast<int>(i));
        if (rc != 0) return rc;
        Module::Hooks hooks;
        hooks.fault = [this] { fail(-EIO); };
        hooks.ready = [this] { return getIsRunning(); };
        // Set hooks.start/stop/close here. Keep their resources in an adapter.
        if ((rc = module.setHooks(std::move(hooks))) != 0) return rc;
        mWorkers[i] = std::make_shared<Worker>();
        if ((rc = module.setThreadPoolInst(mWorkers[i])) != 0) return rc;
        ++mBound;
        if (stopping()) return -ECANCELED;
        if ((rc = module.run()) != 0) return rc;
    }
    return 0;
}

void AppContext::deinit()
{
    // Once the gateway drains, finish any device-specific safe-state commands
    // before stopping the control and device modules.
    for (size_t i = Count; i-- > 0;) {
        if (i < mBound && mModules[i].stop() != 0) fail(-EIO);
        if (mWorkers[i] && !mWorkers[i]->shutdown()) fail(-EIO);
        if (i < mBound && mModules[i].clearThreadPoolInst() != 0) fail(-EIO);
        mWorkers[i].reset();
    }
    mBound = 0;
}
