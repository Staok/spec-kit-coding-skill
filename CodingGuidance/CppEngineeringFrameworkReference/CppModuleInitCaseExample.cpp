/** @file CppModuleInitCaseExample.cpp
 *  @brief Resource-binding lifecycle from RoverCtrl/mavsdk_bind/MAVSDKBind.h and MAVSDKBind.cpp.
 *  @note Supply the backend operations and resource types when adapting this excerpt.
 */
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include "ToolBox/Log.h"

/**
 * @brief State published by init() and deInit().
 */
enum class InitModuleState : int {
    Uninited,   ///< not connected (initial state)
    Initing,    ///< init() in progress (prevents concurrent re-entry)
    Inited,     ///< connected to the target system and usable
    DeIniting   ///< deInit() in progress (prevents concurrent re-entry)
};

/**
 * @brief Singleton binding whose discovery callback may outlive init().
 */
class InitModule
  : public std::enable_shared_from_this<InitModule>
{
public:

    InitModule();
    ~InitModule();

    // Deleted copy/move constructors and assignment operators
    InitModule(const InitModule&) = delete;
    InitModule& operator=(const InitModule&) = delete;
    InitModule(InitModule&&) = delete;
    InitModule& operator=(InitModule&&) = delete;

    /**
     * @brief Get the singleton instance
     * @return std::shared_ptr<InitModule> Shared pointer to the singleton instance
     */
    static std::shared_ptr<InitModule> getInstPtr();

    /** @brief Open the resource and wait for discovery.
     *  @param resourceName Backend-specific resource identifier.
     *  @return Zero on success, one if the lifecycle is busy or already initialized, negative on failure.
     */
    int32_t init(std::string resourceName);

    /**
     * @brief Check if InitModule is initialized
     * @return bool True if initialized, false otherwise
     */
    bool getIsInited();

    /**
     * @brief De-initialize InitModule
     */
    void deInit();

    struct Data;
    using DataCallback = std::function<void(const Data&)>;
    /** @brief Install the input callback for the initialized module.
     *  @return Zero on success, -ENODEV before initialization or -EIO for an empty callback.
     */
    int32_t setInputCallback(DataCallback fun);

private:
    struct Backend;
    struct Target;
    struct Component;

    /// Dependent resources are destroyed first, before the backend they use.
    struct SharedPtrsHolder {
        std::shared_ptr<Backend> backend;
        std::shared_ptr<Target> target;
        std::shared_ptr<Component> component;
    };
    SharedPtrsHolder mPtrs;
    // Move every backend shared_ptr into "out", leaving mPtrs empty. Call with
    // mMutex held; the caller destroys "out" after releasing it, because
    // ~Backend() joins workers that may be in our callbacks waiting on mMutex.
    void detachAllSharedPtrs(SharedPtrsHolder& out);

    // Single source of truth for the lifecycle; getIsInited() reads it.
    std::atomic<InitModuleState> mState{InitModuleState::Uninited};
    std::recursive_mutex mMutex;
    DataCallback mInputCallback, mOutputCallback;
    std::mutex mResetCbMutex;
    std::function<void()> mResetCallback;

    // Project-specific resource and subscription steps.
    void createCoreResources();
    void subscribeDiscovery(std::function<void(std::shared_ptr<Target>)> callback);
    int openResource(const std::string& resourceName);
    void createDependentResources();
    void subscribeEvents();
    void unsubscribeEvents();
};

InitModule::InitModule()
{
};

InitModule::~InitModule()
{
    deInit();
}

std::shared_ptr<InitModule> InitModule::getInstPtr() {
    // Never destroyed: the singletons call into each other while shutting
    // down, and static destruction order would let one touch a destroyed peer.
    // Shutdown is driven from outside; process exit reclaims this.
    static std::shared_ptr<InitModule>* instance = new std::shared_ptr<InitModule>(std::make_shared<InitModule>());
    return *instance;
}

int32_t InitModule::init(std::string resourceName)
{
    DEBUG_LOGI_SYS("Module init...");

    // One CAS covers both re-entrancy cases: a concurrent init(), and an
    // init() while already inited or deiniting.
    InitModuleState expected = InitModuleState::Uninited;
    if (!mState.compare_exchange_strong(expected, InitModuleState::Initing)) {
        if (expected == InitModuleState::Inited) {
            DEBUG_LOGE_SYS("already inited");
        } else {
            DEBUG_LOGE_SYS("init/deinit already in progress");
        }
        return 1;
    }

    // Reset project-specific session data only after claiming initialization.
    // every early return below must fall back to Uninited; only the success
    // path at the very bottom sets ok and publishes Inited
    struct StateGuard {
        std::atomic<InitModuleState>& mStateRef;
        bool mIsOk{false};
        ~StateGuard() {
            mStateRef.store(mIsOk ? InitModuleState::Inited : InitModuleState::Uninited);
        }
    } stateGuard{mState};

    std::unique_lock<std::recursive_mutex> lk(mMutex);

    int32_t result = 0;

    // Open the backend and wait for its first matching resource.
    {
        createCoreResources();

        mPtrs.target = nullptr;

        // shared_ptr captured by value: the subscription below outlives
        // init()'s stack frame (e.g. a backend reconnect fires it again later),
        // so a stack-local promise captured by reference would dangle
        auto discovered = std::make_shared<std::promise<void>>();
        std::future<void> ready = discovered->get_future();

        std::weak_ptr<InitModule> selfWeakPtr = shared_from_this();

        subscribeDiscovery([selfWeakPtr, discovered](std::shared_ptr<Target> target) {
            auto self = selfWeakPtr.lock();
            if (!self || !target) {
                return;
            }
            // The project backend selects the matching target before invoking this callback.
            bool isFirstTarget = false;
            {
                std::lock_guard<std::recursive_mutex> lk(self->mMutex);
                if (   self->mPtrs.backend
                    && self->mState.load() == InitModuleState::Initing
                    && !self->mPtrs.target) {
                    self->mPtrs.target = target;
                    isFirstTarget = true;
                }
            }
            if (isFirstTarget) {
                DEBUG_LOGI("First matching target discovered");
                // can fire again after init() returned; set_value() throws
                // std::future_error if the promise is already satisfied
                try {
                    discovered->set_value();
                } catch (const std::future_error&) {}
            }
        });

        if (openResource(resourceName) != 0) {
            result = -1;
            goto Exit;
        }

        // unlock while waiting: the discovery callback needs mMutex to store
        // the discovered system, holding it here would time out the wait
        lk.unlock();
        auto future_wait_result = ready.wait_for(std::chrono::seconds(10));
        lk.lock();
        switch (future_wait_result) {
            case std::future_status::ready:
                DEBUG_LOGI_SYS("Resource discovered!");
                break;
            case std::future_status::timeout:
                DEBUG_LOGE_SYS("Timeout on waiting for resource discovered!");
                result = -ETIMEDOUT;
                goto Exit;
            case std::future_status::deferred:
                DEBUG_LOGE_SYS("Future deferred?!");
                result = -ENODEV;
                goto Exit;
        }
    }

    if(!mPtrs.target) {
        DEBUG_LOGE_SYS("No resource found: %s", resourceName.c_str());
        result = -ENODEV;
        goto Exit;
    }

    createDependentResources();

    subscribeEvents(); // still under mMutex, dependent resources exist now

    stateGuard.mIsOk = true;

    DEBUG_LOGI_SYS("Module init finished...\n");
    return 0;

    // On failure detach under the lock, destroy after unlocking: ~Backend()
    // joins worker threads that may be inside our callbacks waiting on mMutex.
    // Same pattern as deInit().
Exit:
    lk.unlock();
    {
        SharedPtrsHolder dying;
        {
            std::lock_guard<std::recursive_mutex> exitLk(mMutex);
            detachAllSharedPtrs(dying);
        }
        // "dying" destroyed here, outside mMutex
    }
    return result;
}

bool InitModule::getIsInited()
{
    return (mState.load() == InitModuleState::Inited);
}

void InitModule::deInit()
{
    InitModuleState expected = InitModuleState::Inited;
    if (!mState.compare_exchange_strong(expected, InitModuleState::DeIniting)) {
        // not inited, or another thread is already tearing down
        return;
    }

    DEBUG_LOGI_SYS("Module deInit...");

    // Detach under mMutex, destroy after unlocking: ~Backend() joins worker
    // threads that may be inside our callbacks waiting on mMutex.
    // Drop event subscriptions first and WITHOUT the lock:
    // Unsubscribing waits for an in-flight callback, which takes it.
    unsubscribeEvents();

    SharedPtrsHolder dying;
    DataCallback dyingInput, dyingOutput;
    std::function<void()> dyingReset;
    {
        std::lock_guard<std::recursive_mutex> lk(mMutex);
        detachAllSharedPtrs(dying);
        // Per-session callbacks may hold a strong
        // reference to a worker pool, which the singleton would
        // otherwise keep alive after its owner cleared it.
        dyingInput = std::exchange(mInputCallback, nullptr);
        dyingOutput = std::exchange(mOutputCallback, nullptr);
    }
    {
        std::lock_guard<std::mutex> lk(mResetCbMutex);
        dyingReset = std::exchange(mResetCallback, nullptr);
    }
    // The locals release their handles on function exit, outside mMutex.

    mState.store(InitModuleState::Uninited);

    DEBUG_LOGI_SYS("Module deInit finished...");
}

void InitModule::detachAllSharedPtrs(SharedPtrsHolder& out)
{
    // Call with mMutex held; the caller destroys "out" after releasing it.
    // Destruction runs the holder's declaration order in reverse, components
    // first: they unregister from the core. See the header.
    out = std::move(mPtrs);
    mPtrs = SharedPtrsHolder{};
}

int32_t InitModule::setInputCallback(DataCallback fun)
{
    if (!getIsInited()) {
        DEBUG_LOGE_SYS("not inited");
        return -ENODEV;
    }

    std::lock_guard<std::recursive_mutex> lk(mMutex);

    if(!fun) {
        DEBUG_LOGE("null fun");
        return -EIO;
    }
    mInputCallback = fun;
    return 0;
}
