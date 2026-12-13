#include "AppContext.h"

#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <csignal>

using namespace std::chrono_literals;

static void require(bool value, const char* test)
{
    if (!value) throw std::runtime_error(test);
}

int main(int argc, char** argv)
{
    Module module;
    auto worker = std::make_shared<Worker>();
    require(module.setParas("example", 9000) == 0, "configure");
    require(module.setThreadPoolInst(worker) == 0, "attach");
    int closed = 0;
    Module::Hooks hooks;
    hooks.start = [](Module::Submit) -> int32_t { throw std::runtime_error("partial start"); };
    hooks.stop = [] { throw std::runtime_error("unsubscribe"); };
    hooks.close = [&] { ++closed; };
    require(module.setHooks(hooks) == 0 && module.run() < 0 && closed == 1, "rollback");
    hooks.start = {};
    hooks.stop = {};
    std::promise<void> fault;
    hooks.fault = [&] { fault.set_value(); };
    require(module.setHooks(hooks) == 0 && module.run() == 0, "retry");
    auto old = module.sender();
    std::promise<void> entered, release;
    auto ready = release.get_future();
    require(old([&] { entered.set_value(); ready.wait(); }) == 0, "accepted");
    require(entered.get_future().wait_for(2s) == std::future_status::ready, "entered");
    std::atomic<int> writes{0};
    require(old([&] { ++writes; }) == 0, "queued");
    auto stop = std::async(std::launch::async, [&] { return module.stop(); });
    const auto end = std::chrono::steady_clock::now() + 2s;
    while (module.getIsRunning() && std::chrono::steady_clock::now() < end) std::this_thread::yield();
    const bool held = !module.getIsRunning() && stop.wait_for(30ms) == std::future_status::timeout;
    release.set_value();
    require(held && stop.get() == 0 && closed == 2 && writes == 0, "drain before close");
    require(module.run() == 0 && old([] {}) < 0, "old sender expires");
    require(module.sender()([] { throw std::runtime_error("worker"); }) == 0, "worker submit");
    require(fault.get_future().wait_for(2s) == std::future_status::ready, "worker fault");
    require(!module.getIsRunning() && module.sender()([] {}) < 0, "a fault closes admission");
    require(module.stop() == 0 && worker->shutdown() && module.clearThreadPoolInst() == 0, "detach");

    auto& app = AppContext::inst();
    require(app.setArgcArgv(argc, argv) == 0, "argv");
    const auto previous = std::signal(SIGTERM, SIG_IGN);
    for (int cycle = 0; cycle < 12; ++cycle) {
        int ticks = 0;
        require(app.setLoopCallback([&] {
            if (++ticks < 4) return;
            if (cycle % 3 == 0) app.stop();
            if (cycle % 3 == 1) throw std::runtime_error("loop failure");
            if (cycle % 3 == 2) std::raise(SIGTERM);
        }) == 0, "configure loop");
        const int rc = app.run();
        require(ticks == 4 && (cycle % 3 == 1 ? rc < 0 : rc == 0)
                && !app.getIsRunning(), "loop and restart");
    }
    require(std::signal(SIGTERM, previous) == SIG_IGN, "restore handler");
    std::promise<void> running;
    require(app.setLoopCallback([&] {
        running.set_value();
        while (app.getIsRunning()) std::this_thread::yield();
    }) == 0, "external stop callback");
    auto run = std::async(std::launch::async, [&] { return app.run(); });
    require(running.get_future().wait_for(2s) == std::future_status::ready, "started");
    require(app.setLoopCallback({}) < 0 && app.run() < 0, "busy");
    require(app.stop() == 0 && run.get() == 0, "external stop");
    app.setLoopCallback({});
    std::puts("PASS: rollback, drain, generation, failure, signals, restart and external stop");
}
