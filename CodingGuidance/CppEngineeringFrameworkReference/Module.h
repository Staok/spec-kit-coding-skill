#pragma once

#include "Worker.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

enum class ModuleState { Stopped, Starting, Started, Stopping };

/**
 * @brief Restartable service. One owner supplies workers and calls run/stop.
 * @note Worker callbacks request shutdown from the owner. They never join a pool.
 */
class Module final {
public:
    using Task = Worker::Task;
    using Submit = std::function<int32_t(Task)>;

    struct Hooks {
        // The source keeps this run's Submit callback. Return zero on success.
        std::function<int32_t(Submit)> start;
        Task stop;  // cancel producers, including after a partial start
        Task close; // release resources after workers drain
        Task fault; // nonblocking notification, e.g. AppContext::requestStop
        std::function<bool()> ready; // checked on the worker before executing
    };

    Module() = default;
    ~Module();
    Module(const Module&) = delete;
    Module& operator=(const Module&) = delete;
    static std::shared_ptr<Module> getInstPtr();

    /// Configure the example endpoint. Replace these values with your own options.
    int32_t setParas(const std::string& endpointName, int servicePort);
    int32_t setHooks(Hooks hooks);

    /// Workers are owned by AppContext. Optional upstream stages must be distinct.
    int32_t setThreadPoolInst(std::shared_ptr<Worker> work,
                              std::shared_ptr<Worker> dispatch = {},
                              std::shared_ptr<Worker> input = {});
    int32_t clearThreadPoolInst();

    /// Return after setup. On failure, cancel and close acquired resources.
    int32_t run();
    bool getIsRunning() const noexcept;
    /// Called by a management thread. Zero indicates completed cleanup.
    int32_t stop();

    /// Return a callback bound to the current run. It expires at stop().
    Submit sender() const;

private:
    struct Session;
    int32_t teardown();

    mutable std::mutex mLifecycle;
    std::atomic<ModuleState> mState{ModuleState::Stopped};
    std::shared_ptr<Session> mSession;
    std::shared_ptr<Worker> mWork, mDispatch, mInput;
    std::string mEndpoint;
    int mPort{0};
    Hooks mHooks;
};
