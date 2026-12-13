#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Module.h"
#include <array>

enum class AppState { Stopped, Starting, Started, Stopping };

/**
 * @brief Process owner. One run thread starts and releases the modules.
 * @note Configure while stopped. Other threads may request shutdown at any time.
 */
class AppContext {
public:
    static AppContext& inst();
    AppContext(const AppContext&) = delete;
    AppContext& operator=(const AppContext&) = delete;

    /// Copy arguments into the next run's configuration.
    int32_t setArgcArgv(int argc, char** argv);

    /// Set a short callback for the run thread. An empty callback selects idle waits.
    int32_t setLoopCallback(std::function<void()> cb);

    /// Block until shutdown. Return zero for a normal stop or a negative error.
    int32_t run();
    bool getIsRunning() const;

    /// Request shutdown without waiting. Safe from callbacks and owned workers.
    void requestStop();

    /**
     * @brief Request shutdown and wait for this run only.
     * @return 0 when stopped, -EINPROGRESS for a self-request, -ETIMEDOUT on timeout.
     */
    int32_t stop();
    static constexpr int kShutdownTimeoutS = 60;

private:
    AppContext();
    ~AppContext();

    std::mutex mConfigMutex;
    std::condition_variable mChanged;
    std::atomic<AppState> mInitRunState{AppState::Stopped};
    std::thread::id mRunThreadId{};
    uint64_t mRunId{0};
    uint64_t mCompleted{0};
    int32_t mFailure{0};
    std::vector<std::string> mArgs;
    std::function<void()> mLoopCallback;

    void fail(int32_t error);
    bool stopping() const;
    int32_t init();
    void deinit();

    // Owned in dependency order. Shutdown walks the successfully bound prefix backwards.
    enum Role : size_t { Device, Control, Gateway, Count };
    std::array<Module, Count> mModules;
    std::array<std::shared_ptr<Worker>, Count> mWorkers;
    size_t mBound{0};
};
