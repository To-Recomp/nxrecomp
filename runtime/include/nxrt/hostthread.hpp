// Host thread with an explicit stack size (std::thread cannot set one). Guest recursion runs on the
// host stack, so guest threads need far more than the Windows default of 1 MiB.
#pragma once
#include <cstddef>
#include <functional>
#include <memory>

namespace nxrt {

class HostThread {
public:
    HostThread();
    ~HostThread();
    HostThread(const HostThread&) = delete;
    HostThread& operator=(const HostThread&) = delete;
    bool start(size_t stack_bytes, std::function<void()> fn);
    bool joinable() const { return started_ && !done_; }
    bool started() const { return started_; }
    void join();
    void detach();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool started_ = false, done_ = false;
};

} // namespace nxrt
