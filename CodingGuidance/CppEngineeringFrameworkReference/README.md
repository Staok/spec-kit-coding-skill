# C++17 lifecycle reference

[简体中文](README_zh-cn.md)

Build this directory with CMake, a C++17 compiler and the system thread library. The example opens no devices or network listeners.

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## Integration

1. In `main`, call `AppContext::inst().setArgcArgv(argc, argv)`, check the result and call `run()`. The app copies the arguments. Configure it while stopped. Keep loop callbacks short.
2. Adapt `AppContext::init()` in dependency order. Start the device, control and gateway roles. Record ownership only after each pool handoff succeeds. Unwind the acquired prefix on failure.
3. Bind resources through `Module::Hooks`. Register the supplied `Submit` in `start`, cancel producers and subscriptions in `stop`, and release resources in `close`. Cleanup must tolerate partial startup. Hooks must not recursively start or stop their module.
4. Retain the original `Submit` for each source. Calling `sender()` inside a late callback would attach it to a newer run. Zero means queued. The worker checks the session and readiness again before executing. Handle `-EAGAIN` and `-ECANCELED` explicitly and use completion callbacks when actual results matter.
5. Use `requestStop()` from callbacks and `stop()` from management threads. Send background failures to the owner through `fault`. Readiness and fault callbacks should be short and nonthrowing.
6. Close the gateway first and drain commands. Run device-specific safety actions before stopping control and device modules. Drain input, dispatch and work stages in order. Release resources after their last user, join workers and clear borrowed pools. When adapting libuv, drive the owning event loop through all close callbacks.

## Boundaries

- Application stop waits for a specific run. A self-request or a worker request returns `-EINPROGRESS`. External waits may return `-ETIMEDOUT`. Module lifecycle calls, worker joins and destruction belong to management threads.
- The application temporarily owns the process stop handlers. Fatal signals retain their original dispositions. The first stop request starts a 60-second watchdog. Expiration exits the process with code 124. Choose the production deadline based on dependency teardown times. Use one process-wide signal owner.
- `Worker.h` is a small FIFO adapter for this example. An existing executor can replace it if it preserves rejection reporting, worker identification, draining and joining. SDK requests and callbacks require their own cancellation and completion handling.
- `lifecycle_test.cpp` checks partial startup, throwing cleanup, draining, stale events, repeated runs, self-stop, loop exceptions, signal restoration and external waits. Add hardware and link-failure tests for a concrete integration.
