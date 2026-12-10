/** @file CppModuleRunCaseExample.cpp
 *  @brief Lifecycle excerpt from RunModule/RunModule.h and RunModule.cpp.
 *  @note Supply the project-specific input, periodic-work and subscription helpers on adoption.
 */
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include "ToolBox/Log.h"
#include "ToolBox/ThreadPool/ThreadPoolEnh.h"

/**
 * @brief Lifecycle state observed by callbacks and public APIs.
 */
enum class RunModuleState : int {
    Stopped,    ///< Not running (initial state)
    Starting,   ///< Starting (prevents concurrent re-entry)
    Started,    ///< Running and ready to work
    Stopping    ///< Stopping (prevents concurrent re-entry)
};

/**
 * @brief Nonblocking module with owner-supplied pools and paired startup and cleanup steps.
 *  - Every public API may be called from any thread, in any order, at any time.
 *    run() and stop() hold mMutex end to end, so racing or repeating them only
 *    queues, and each start or stop is complete and clean.
 *  - The module's own init helpers come in pairs (initX()/deinitX(),
 *    runY()/unRunY()). A helper need not unwind itself when it fails: its
 *    partner tolerates a half-done or never-run start. run() undoes a failed
 *    start itself (the failed step's partner, then the earlier ones in reverse
 *    order), and stop() calls every partner in reverse order.
 */
class RunModule
  : public std::enable_shared_from_this<RunModule> {
public:

    RunModule();
    ~RunModule();

    // Deleted copy/move constructors and assignment operators
    RunModule(const RunModule&) = delete;
    RunModule& operator=(const RunModule&) = delete;
    RunModule(RunModule&&) = delete;
    RunModule& operator=(RunModule&&) = delete;

    /**
     * @brief Get the singleton instance
     * @return std::shared_ptr<RunModule> Shared pointer to the singleton instance
     */
    static std::shared_ptr<RunModule> getInstPtr();

    /**
     * @brief Set parameters for RunModule
     * Must set before run, and cannot set when running, if want to change, just stop it first then set, then run it again.
     * @param endpointName Nonempty input endpoint name.
     * @param servicePort Service port in the range 1 to 65535.
     * @return int32_t Return code (0 for success, neg for failed)
     */
    int32_t setParas(
        const std::string& endpointName,
        const int servicePort
    );

    /**
     * @brief Set the external ThreadPoolEnh{1} (one thread ThreadPoolEnh) instances to use.
     * @param workPool Worker for incoming work.
     * @param dispatchPool Worker for dispatch.
     * @param inputPool Worker for input.
     * @return int32_t 0 on success, negative on error
     * @note Only settable while stopped: the module then reads its copies
     *  without a lock, as they change only here and in clearThreadPoolInst().
     */
    int32_t setThreadPoolInst(
        std::shared_ptr<ThreadPoolEnh> workPool,
        std::shared_ptr<ThreadPoolEnh> dispatchPool,
        std::shared_ptr<ThreadPoolEnh> inputPool
    );

    /**
     * @brief Drop this module's copies of the thread pools (never destroys
     *  them: the owner holds its own references and shuts them down).
     * @return int32_t 0 on success, -ENOENT while running.
     * @note Call after stop() AND after the owner shut the pools down (every
     *  worker joined), and only while no other thread can be inside a public
     *  API: those read these members without a lock once past their
     *  getIsRunning() test. A later run() needs a new setThreadPoolInst().
     */
    int32_t clearThreadPoolInst();

    /**
     * @brief Run the RunModule
     * @note Non-blocking: returns once the RunModule is running in background.
     * @return int32_t 0 on success, negative on error
     * @note Safe in any order against stop() from any thread (same lock);
     *  calling it while already running is a no-op returning 0.
     * @note A failed run() unwinds itself back to stopped, so just retry it.
     */
    int32_t run();

    /**
     * @brief Check if the RunModule is running
     * @return true if running, false otherwise
     */
    bool getIsRunning() const;

    /**
     * @brief Stop the RunModule
     * @note Blocks until fully stopped. Safe in any order against run() from
     *  any thread: a concurrent run() completes first and is then torn down.
     */
    void stop();

private:

    std::atomic<RunModuleState> mRunState{RunModuleState::Stopped};

    // Mutex for protecting vals of this class private members
    // for convenience, use a recursive mutex to avoid deadlock when a function calls another function that also locks the mutex
    std::recursive_mutex mMutex;

    /// Input may arrive during startup, before ordinary work is admitted.
    bool canAcceptInput() const;

    struct Event;
    void setEventCallback(std::function<void(const Event&)> callback);
    void dispatchEvent(const Event& event);
    int32_t publishEvent(const Event& event);

    int startInput();
    int startPeriodicWork();
    /// Install the subscription after input and periodic work are ready.
    void startSubscription();

    void stopSubscription();
    void stopPeriodicWork();
    void stopInput();
    /// Release any sessions that survived a partially completed input step.
    void clearInputSessions();

    // Handed in by the owner, one set per run(); see setThreadPoolInst() for
    // why lock-free reads are valid. A callback outside the joined workers keeps its own copy.
    std::shared_ptr<ThreadPoolEnh> mWorkPool = nullptr;
    std::shared_ptr<ThreadPoolEnh> mDispatchPool = nullptr;
    std::shared_ptr<ThreadPoolEnh> mInputPool = nullptr;
    std::string mEndpointName;
    int mServicePort{-1};
};

static void quietly(const char* what, const std::function<void()>& fn)
{
    try {
        fn();
    } catch (const std::exception& e) {
        DEBUG_LOGE_SYS("%s failed: %s", what, e.what());
    } catch (...) {
        DEBUG_LOGE_SYS("%s failed", what);
    }
}

RunModule::RunModule()
  : mRunState(RunModuleState::Stopped)
{
    DEBUG_LOGI_SYS("RunModule constructor");
    DEBUG_LOGI_SYS("RunModule constructor finished");
}

RunModule::~RunModule()
{
    DEBUG_LOGI_SYS("RunModule destructor");
    // A destructor is noexcept, so anything stop() lets out would be an
    // immediate std::terminate rather than a shutdown.
    try {
        stop();
    } catch (const std::exception& e) {
        DEBUG_LOGE_SYS("RunModule stop() threw during destruction: %s", e.what());
    } catch (...) {
        DEBUG_LOGE_SYS("RunModule stop() threw during destruction");
    }
    DEBUG_LOGI_SYS("RunModule destructor finished");
}

std::shared_ptr<RunModule> RunModule::getInstPtr() {
    // Never destroyed: the singletons call into each other while shutting
    // down, and static destruction order would let one touch a destroyed peer.
    // Shutdown is driven from outside; process exit reclaims this.
    static std::shared_ptr<RunModule>* instance = new std::shared_ptr<RunModule>(std::make_shared<RunModule>());
    return *instance;
}

int32_t RunModule::setParas(
    const std::string& endpointName,
    const int servicePort
)
{
    if(endpointName.empty()) {
        DEBUG_LOGE("Invalid endpoint name");
        return -ENOENT;
    }
    if(servicePort <= 0 || servicePort > 65535) {
        DEBUG_LOGE("Invalid service port: %d", servicePort);
        return -ENOENT;
    }

    // take the lifecycle lock before testing the state, otherwise a run()
    // starting right after the test would pick up half-swapped parameters
    std::lock_guard<std::recursive_mutex> lock(mMutex);

    if(mRunState.load() != RunModuleState::Stopped) {
        DEBUG_LOGE("RunModule is not stopped, cannot set parameters");
        return -ENOENT;
    }

    mEndpointName = endpointName;
    mServicePort = servicePort;

    return 0;
}

int32_t RunModule::setThreadPoolInst(
    std::shared_ptr<ThreadPoolEnh> workPool,
    std::shared_ptr<ThreadPoolEnh> dispatchPool,
    std::shared_ptr<ThreadPoolEnh> inputPool
)
{
    if(!workPool || !dispatchPool || !inputPool) {
        DEBUG_LOGE("Invalid thread pool instance");
        return -ENOENT;
    }
    // A stopped pool refuses every submission, and run() would only find out
    // at its first blocking call: refuse it where the owner can act on it
    if(   workPool->isStopped()
       || dispatchPool->isStopped()
       || inputPool->isStopped()) {
        DEBUG_LOGE("a stopped thread pool cannot be handed over");
        return -EINVAL;
    }

    // the lock comes before the state test
    std::lock_guard<std::recursive_mutex> lock(mMutex);

    if(mRunState.load() != RunModuleState::Stopped) {
        DEBUG_LOGE("RunModule is not stopped, cannot change the thread pools");
        return -ENOENT;
    }

    mWorkPool = workPool;
    mDispatchPool = dispatchPool;
    mInputPool = inputPool;
    return 0;
}

int32_t RunModule::clearThreadPoolInst()
{
    std::lock_guard<std::recursive_mutex> lock(mMutex);

    if(mRunState.load() != RunModuleState::Stopped) {
        DEBUG_LOGE("RunModule is not stopped, cannot clear the thread pools");
        return -ENOENT;
    }

    mWorkPool    = nullptr;
    mDispatchPool = nullptr;
    mInputPool      = nullptr;
    return 0;
}

int32_t RunModule::run()
{
    // run() and stop() hold mMutex end to end, so any mix of them from any
    // thread queues instead of racing; mRunState only publishes the phase.
    std::lock_guard<std::recursive_mutex> lock(mMutex);

    if (mRunState.load() == RunModuleState::Started) {
        DEBUG_LOGW("already running, skipping run");
        return 0; // idempotent
    }
    // Starting/Stopping can never be seen here: they only exist while some
    // thread is inside run()/stop() holding mMutex, and we hold it now.

    // Checked (not assert()ed) because asserts compile away under NDEBUG.
    if (!mWorkPool || !mDispatchPool || !mInputPool) {
        DEBUG_LOGE_SYS("thread pools not set, call setThreadPoolInst() before run()");
        return -ENOENT;
    }
    if (mEndpointName.empty() || mServicePort <= 0) {
        DEBUG_LOGE_SYS("paras not set, call setParas() before run()");
        return -ENOENT;
    }

    mRunState.store(RunModuleState::Starting);

    DEBUG_LOGI_SYS("begin init and run...");

    // Failure ladder: each label undoes the steps above it, so run() can just
    // be retried. The catch turns a refused pool call (THREAD_POOL_EXEC_GET
    // throws) into the same unwind instead of terminating the node.
    int ret = -1;
    try {
        if ((ret = startInput()) != 0) {
            goto Exit_Input;
        }
        if ((ret = startPeriodicWork()) != 0) {
            goto Exit_Periodic;
        }
        startSubscription();
    } catch (const std::exception& e) {
        DEBUG_LOGE_SYS("run failed: %s", e.what());
        ret = -EIO;
        goto Exit_Subscription;
    } catch (...) {
        DEBUG_LOGE_SYS("run failed");
        ret = -EIO;
        goto Exit_Subscription;
    }

    mRunState.store(RunModuleState::Started);

    // all init done
    DEBUG_LOGI_SYS("init and run done");

    return 0;

Exit_Subscription:
    quietly("stopSubscription()", [this]{ stopSubscription(); });
Exit_Periodic:
    quietly("stopPeriodicWork()", [this]{ stopPeriodicWork(); });
Exit_Input:
    quietly("stopInput()", [this]{ stopInput(); });
    // unconditional: a throw above skips the tail clear in
    // stopInput(), and a Starting-time client must not outlive run()
    clearInputSessions();
    mRunState.store(RunModuleState::Stopped);
    return ret;
}

bool RunModule::getIsRunning() const
{
    return (mRunState.load() == RunModuleState::Started);
}

/// The input source can deliver its first event while run() still holds the lifecycle lock.
bool RunModule::canAcceptInput() const
{
    const auto state = mRunState.load();
    return (state == RunModuleState::Started) || (state == RunModuleState::Starting);
}

void RunModule::stop()
{
    // Same lock as run(), so a racing start-up finishes first and is then torn
    // down. stop() only returns once the module really is stopped.
    std::lock_guard<std::recursive_mutex> lock(mMutex);

    if (mRunState.load() != RunModuleState::Started) {
        // already stopped, or a failed run() already unwound itself
        return;
    }

    // publish it before tearing anything down: every input / timer callback
    // bails out on getIsRunning() == false, so this stops new work from starting
    mRunState.store(RunModuleState::Stopping);

    DEBUG_LOGI_SYS("begin stop and deinit...");

    // best effort, step by step: continue releasing resources after a failed step
    quietly("stopSubscription()", [this]{ stopSubscription(); });
    quietly("stopPeriodicWork()", [this]{ stopPeriodicWork(); });
    quietly("stopInput()", [this]{ stopInput(); });

    // unconditional: a throw above skips the tail clear in
    // stopInput(), and no input session may survive stop()
    clearInputSessions();

    // NOT reset here: in-flight callbacks dereference the pool ptrs without
    // mMutex (see the member comments in the header)

    mRunState.store(RunModuleState::Stopped);

    DEBUG_LOGI_SYS("stop and deinit finished");
}

int32_t RunModule::publishEvent(const Event& event)
{
    if(!getIsRunning()) {
        DEBUG_LOGE("RunModule not running");
        return -ENOENT;
    }
    dispatchEvent(event);
    return 0;
}

void RunModule::startSubscription()
{
    std::weak_ptr<RunModule> selfWeakPtr = shared_from_this();
    setEventCallback(
        [selfWeakPtr](const Event& event) {
            auto self = selfWeakPtr.lock();
            if(!self) {
                return;
            }
            (void)self->publishEvent(event);
        }
    );
}

void RunModule::stopSubscription()
{
    // An event copied out just before this may still arrive; publishEvent()
    // then refuses it on the Stopping state.
    setEventCallback(nullptr);
}
