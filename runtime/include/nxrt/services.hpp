// HLE service framework. A service is an `Interface` subclass that registers command handlers in its
// constructor; a handler pops its arguments from the IpcCall and pushes results:
//
//   class ISetSys : public Interface {
//   public:
//       explicit ISetSys(Process& p) : Interface(p, "set:sys") { cmd(3, "GetFirmwareVersion", &ISetSys::GetFirmwareVersion); }
//       Result GetFirmwareVersion(IpcCall& c) { /* write c.out_buf(0), c.push(...) */ return 0; }
//   };
//   proc.services["set:sys"] = [](Process& p) { return std::make_shared<ISetSys>(p); };
//
// Commands that are not registered abort the process with the service and command number.
#pragma once
#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "nxrt/kernel.hpp"

namespace nxrt {

struct BufRef {
    uint8_t* p = nullptr;
    uint64_t addr = 0, size = 0;
    explicit operator bool() const { return p != nullptr; }
};

class IpcCall {
public:
    IpcCall(Process& p, KThread& t, HleConn& conn, Interface& self, const IpcMessage& m, const CmifRequest& r)
        : proc(p), thread(t), conn(conn), self(self), msg(m), req(r), cmd_id(r.cmd_id) {}

    Process& proc;
    KThread& thread;
    HleConn& conn;
    Interface& self;
    const IpcMessage& msg;
    const CmifRequest& req;
    uint32_t cmd_id;

    // ---- arguments ----
    // Sequentially pop a plain struct/integer from the command payload (naturally aligned).
    template <class T> T pop() {
        static_assert(std::is_trivially_copyable_v<T>);
        in_pos_ = (in_pos_ + alignof(T) - 1) & ~size_t(alignof(T) - 1);
        if (in_pos_ + sizeof(T) > req.payload.size()) underflow_(sizeof(T));
        T v; std::memcpy(&v, req.payload.data() + in_pos_, sizeof(T)); in_pos_ += sizeof(T);
        return v;
    }
    size_t payload_size() const { return req.payload.size(); }
    bool has_pid() const { return msg.has_pid; }
    uint64_t pid() const { return msg.pid; }
    uint32_t copy_handle(size_t i) const;
    uint32_t move_handle(size_t i) const;
    size_t num_copy_handles() const { return msg.copy_handles.size(); }
    size_t num_move_handles() const { return msg.move_handles.size(); }
    std::shared_ptr<Interface> in_object(size_t i) const;   // domain: object id passed as argument
    // Buffers. in_buf: i-th among A (send) then X (pointer) descriptors; out_buf: B (receive) then C.
    BufRef in_a(size_t i) const { return ref_(msg.a, i); }
    BufRef in_x(size_t i) const { return ref_(msg.x, i); }
    BufRef out_b(size_t i) const { return ref_(msg.b, i); }
    BufRef out_c(size_t i) const { return ref_(msg.c, i); }
    // 'Auto-select' buffers arrive as an A/B descriptor plus an X/C descriptor of which one is empty; the
    // i-th buffer is the i-th non-empty descriptor of the A-then-X (B-then-C) sequence.
    BufRef in_buf(size_t i) const { return pick_(msg.a, msg.x, i); }
    BufRef out_buf(size_t i) const { return pick_(msg.b, msg.c, i); }
    size_t num_in_bufs() const { return msg.a.size() + msg.x.size(); }
    size_t num_out_bufs() const { return msg.b.size() + msg.c.size(); }

    // ---- results ----
    template <class T> void push(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        out_pos_align_(alignof(T));
        const uint8_t* b = reinterpret_cast<const uint8_t*>(&v);
        out.insert(out.end(), b, b + sizeof(T));
    }
    void push_bytes(const void* d, size_t n) { const uint8_t* b = static_cast<const uint8_t*>(d); out.insert(out.end(), b, b + n); }
    void out_copy_handle(uint32_t h) { resp.copy_handles.push_back(h); }
    void out_move_handle(uint32_t h) { resp.move_handles.push_back(h); }
    // Return a new service object: a move handle (plain session) or an object id (domain).
    void out_object(std::shared_ptr<Interface> o) { out_objects.push_back(std::move(o)); }

    // filled by the handlers, consumed by the dispatcher
    std::vector<uint8_t> out;
    IpcResponse resp;
    std::vector<std::shared_ptr<Interface>> out_objects;

private:
    [[noreturn]] void underflow_(size_t need) const;
    void out_pos_align_(size_t a) { while (out.size() % a) out.push_back(0); }
    BufRef ref_(const std::vector<IpcBufDesc>& v, size_t i) const;
    BufRef pick_(const std::vector<IpcBufDesc>& a, const std::vector<IpcBufDesc>& b, size_t i) const {
        size_t n = 0;
        for (const auto* v : {&a, &b})
            for (size_t k = 0; k < v->size(); k++) if ((*v)[k].size != 0 && n++ == i) return ref_(*v, k);
        return BufRef{};
    }
    size_t in_pos_ = 0;
};

class Interface {
public:
    Interface(Process& p, const char* name) : proc(p), name_(name) {}
    virtual ~Interface() = default;
    const char* name() const { return name_.c_str(); }
    // Look the command up and run it. Unknown command: abort naming service and command.
    virtual Result dispatch(IpcCall& c);
    const char* command_name(uint32_t id) const;
    Process& proc;

protected:
    template <class T> void cmd(uint32_t id, const char* nm, Result (T::*f)(IpcCall&)) {
        table_[id] = Entry{nm, [f](Interface* self, IpcCall& c) { return (static_cast<T*>(self)->*f)(c); }};
    }
private:
    struct Entry { const char* name; std::function<Result(Interface*, IpcCall&)> fn; };
    std::string name_;
    std::unordered_map<uint32_t, Entry> table_;
};

// Dispatch the message at guest address `buf` to the HLE session; writes the response back.
Result hle_session_request(Process& p, KThread& t, std::shared_ptr<HleConn>& conn, uint64_t buf, uint64_t size);

// Register every built-in service with the process (sm: port and the services behind it).
void services_register_all(Process& p);

} // namespace nxrt
