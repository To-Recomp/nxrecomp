// Kernel side of IPC: HLE session dispatch (CMIF/domain/control) and guest-served sessions.
#include "nxrt/services.hpp"
#include <algorithm>
#include <chrono>
#include <cinttypes>

namespace nxrt {

// ---- IpcCall -------------------------------------------------------------------------------------------------
void IpcCall::underflow_(size_t need) const {
    proc.fatal("service %s command %u: payload too short (needs %zu more bytes at offset %zu, payload is %zu bytes)",
               self.name(), cmd_id, need, in_pos_, req.payload.size());
}
uint32_t IpcCall::copy_handle(size_t i) const {
    if (i >= msg.copy_handles.size()) proc.fatal("service %s command %u: missing copy handle %zu", self.name(), cmd_id, i);
    return msg.copy_handles[i];
}
uint32_t IpcCall::move_handle(size_t i) const {
    if (i >= msg.move_handles.size()) proc.fatal("service %s command %u: missing move handle %zu", self.name(), cmd_id, i);
    return msg.move_handles[i];
}
BufRef IpcCall::ref_(const std::vector<IpcBufDesc>& v, size_t i) const {
    BufRef r;
    if (i >= v.size()) return r;
    r.addr = v[i].addr; r.size = v[i].size;
    if (r.size && !proc.mem.is_mapped(r.addr, r.size))
        proc.fatal("service %s command %u: IPC buffer 0x%" PRIx64 "+0x%" PRIx64 " is not mapped", self.name(), cmd_id, r.addr, r.size);
    r.p = proc.mem.host(r.addr);
    return r;
}
std::shared_ptr<Interface> IpcCall::in_object(size_t i) const {
    if (!conn.domain || i >= req.in_objects.size()) proc.fatal("service %s command %u: no input object %zu", self.name(), cmd_id, i);
    uint32_t id = req.in_objects[i];
    std::lock_guard<std::mutex> lk(conn.mtx);
    if (id == 0 || id > conn.objects.size() || !conn.objects[id - 1]) proc.fatal("service %s command %u: invalid input object id %u", self.name(), cmd_id, id);
    return conn.objects[id - 1];
}

Result Interface::dispatch(IpcCall& c) {
    auto it = table_.find(c.cmd_id);
    if (it == table_.end())
        proc.fatal("unimplemented IPC command: service '%s' command %u (add it to the service's constructor)", name(), c.cmd_id);
    if (proc.cfg.log_services) proc.log("ipc", "%s::%s (cmd %u)", name(), it->second.name, c.cmd_id);
    Result r;
    if (proc.cfg.dump_seconds > 0) {
        auto t0 = std::chrono::steady_clock::now();
        r = it->second.fn(this, c);
        proc.note_ipc(name(), it->second.name, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
    } else
        r = it->second.fn(this, c);
    proc.watch_check(name(), it->second.name);
    if (proc.cfg.log_services) proc.log("ipc", "  -> 0x%x", r);
    return r;
}
const char* Interface::command_name(uint32_t id) const {
    auto it = table_.find(id);
    return it == table_.end() ? "?" : it->second.name;
}

// ---- sessions ------------------------------------------------------------------------------------------------------
uint32_t Process::make_session(std::shared_ptr<Interface> root) {
    auto cs = std::make_shared<KClientSession>();
    cs->proc = this;
    cs->hle = std::make_shared<HleConn>();
    cs->hle->objects.push_back(std::move(root));
    return handles.add(cs);
}

static void write_response(Process& p, uint64_t buf, uint64_t size, const IpcResponse& r) {
    std::vector<uint8_t> tmp(size);
    size_t n = ipc_encode_response(r, buf, tmp.data(), tmp.size());
    if (!n) p.fatal("IPC response does not fit the %" PRIu64 "-byte message buffer", size);
    std::memcpy(p.mem.host(buf), tmp.data(), n);
}

static std::shared_ptr<KClientSession> new_client_for(Process& p, std::shared_ptr<Interface> root) {
    auto cs = std::make_shared<KClientSession>();
    cs->proc = &p;
    cs->hle = std::make_shared<HleConn>();
    cs->hle->objects.push_back(std::move(root));
    return cs;
}

Result hle_session_request(Process& p, KThread& t, std::shared_ptr<HleConn>& connp, uint64_t buf, uint64_t size) {
    HleConn& conn = *connp;
    std::lock_guard<std::mutex> req_lock(conn.req_mtx);
    if (!p.mem.is_accessible(buf, size, MP_RW)) return rc::InvalidAddress;
    IpcMessage m; std::string err;
    std::vector<uint8_t> in(p.mem.host(buf), p.mem.host(buf) + size);
    if (!ipc_parse(in.data(), in.size(), buf, m, err)) p.fatal("malformed IPC request: %s", err.c_str());
    IpcResponse resp;
    if (m.type == IPC_Close) return rc::Success;      // CloseSession message: no reply; the client closes its handle next
    if (m.type >= kTipcFirstType) {                // TIPC request: raw data = arguments, command id = type - 16
        CmifRequest treq;
        treq.cmd_id = m.type - kTipcFirstType;
        treq.payload = m.raw;
        std::shared_ptr<Interface> tobj;
        { std::lock_guard<std::mutex> lk(conn.mtx); tobj = conn.objects[0]; }
        IpcCall call(p, t, conn, *tobj, m, treq);
        Result r = tobj->dispatch(call);
        IpcResponse tr;
        if (r == rc::Success) {
            tr = call.resp;
            tr.raw = call.out;
            for (auto& o : call.out_objects) {
                uint32_t h = p.handles.add(new_client_for(p, o));
                if (!h) p.fatal("out of handles returning a session object from %s", tobj->name());
                tr.move_handles.push_back(h);
            }
        }
        std::vector<uint8_t> tmp(size);
        size_t n = ipc_encode_tipc_response(tr, m.type, r, tmp.data(), tmp.size());
        if (!n) p.fatal("TIPC response does not fit the message buffer");
        std::memcpy(p.mem.host(buf), tmp.data(), n);
        return rc::Success;
    }
    bool control = m.type == IPC_Control || m.type == IPC_ControlWithContext;
    if (m.type != IPC_Request && m.type != IPC_RequestWithContext && !control)
        p.fatal("unsupported IPC message type %u (only CMIF request/control are implemented)", m.type);

    CmifRequest req;
    if (!cmif_parse_request(m, control ? false : conn.domain, req, err)) {
        std::string words;
        for (size_t i = 0; i < 12 && 4 * i + 4 <= in.size(); i++) { char b[16]; uint32_t w; std::memcpy(&w, &in[4 * i], 4); std::snprintf(b, sizeof b, " %08x", w); words += b; }
        p.fatal("malformed CMIF request: %s (type %u, domain %d, raw %zu bytes, message words:%s)", err.c_str(), m.type, int(conn.domain), m.raw.size(), words.c_str());
    }

    if (control) {
        std::vector<uint8_t> payload;
        auto put32 = [&](uint32_t v) { uint8_t b[4]; std::memcpy(b, &v, 4); payload.insert(payload.end(), b, b + 4); };
        Result r = rc::Success;
        switch (req.cmd_id) {
        case CTRL_ConvertCurrentObjectToDomain: {
            std::lock_guard<std::mutex> lk(conn.mtx);
            conn.domain = true; put32(1); break; }
        case CTRL_CopyFromCurrentDomain: {
            uint32_t id = req.payload.size() >= 4 ? *reinterpret_cast<const uint32_t*>(req.payload.data()) : 0;
            std::shared_ptr<Interface> o;
            { std::lock_guard<std::mutex> lk(conn.mtx); if (conn.domain && id && id <= conn.objects.size()) o = conn.objects[id - 1]; }
            if (!o) p.fatal("CopyFromCurrentDomain: invalid object id %u", id);
            resp.move_handles.push_back(p.handles.add(new_client_for(p, o)));
            break; }
        case CTRL_CloneCurrentObject: case CTRL_CloneCurrentObjectEx: {
            // The clone is another session onto the same server state: a domain stays one domain (shared object table).
            auto cs = std::make_shared<KClientSession>();
            cs->proc = &p; cs->hle = connp;
            resp.move_handles.push_back(p.handles.add(cs));
            break; }
        case CTRL_QueryPointerBufferSize: {
            uint16_t s = uint16_t(conn.pointer_buffer_size); payload.resize(4, 0); std::memcpy(payload.data(), &s, 2); break; }
        default: p.fatal("unimplemented IPC control command %u", req.cmd_id);
        }
        cmif_build_response(resp, false, r, r ? std::vector<uint8_t>{} : payload, {});
        if (r) { resp.copy_handles.clear(); resp.move_handles.clear(); }
        write_response(p, buf, size, resp);
        return rc::Success;
    }

    if (req.domain && req.domain_cmd == DOMAIN_Close) {
        std::shared_ptr<Interface> dead;
        { std::lock_guard<std::mutex> lk(conn.mtx);
          if (req.object_id && req.object_id <= conn.objects.size()) { dead = std::move(conn.objects[req.object_id - 1]); conn.free_ids.push_back(req.object_id); } }
        dead.reset();
        cmif_build_response(resp, true, 0, {}, {});
        write_response(p, buf, size, resp);
        return rc::Success;
    }

    std::shared_ptr<Interface> obj;
    {
        std::lock_guard<std::mutex> lk(conn.mtx);
        uint32_t id = req.domain ? req.object_id : 1;
        if (id == 0 || id > conn.objects.size() || !conn.objects[id - 1]) p.fatal("IPC request to invalid domain object id %u", id);
        obj = conn.objects[id - 1];
    }
    IpcCall call(p, t, conn, *obj, m, req);
    Result r = obj->dispatch(call);
    std::vector<uint32_t> ids;
    if (r == rc::Success) {
        resp = call.resp;
        for (auto& o : call.out_objects) {
            if (conn.domain) {
                std::lock_guard<std::mutex> lk(conn.mtx);
                uint32_t id;
                if (!conn.free_ids.empty()) { id = conn.free_ids.back(); conn.free_ids.pop_back(); conn.objects[id - 1] = o; }
                else { conn.objects.push_back(o); id = uint32_t(conn.objects.size()); }
                ids.push_back(id);
            } else {
                uint32_t h = p.handles.add(new_client_for(p, o));
                if (!h) p.fatal("out of handles returning a session object from %s", obj->name());
                resp.move_handles.push_back(h);
            }
        }
        cmif_build_response(resp, conn.domain, 0, call.out, ids);
    } else {
        resp = IpcResponse{};
        cmif_build_response(resp, conn.domain, r, {}, {});
    }
    write_response(p, buf, size, resp);
    return rc::Success;
}

// ---- svc side ----------------------------------------------------------------------------------------------------------
Result Process::send_sync_request(KThread& t, uint32_t h, uint64_t buf, uint64_t size) {
    auto cs = handles.get_as<KClientSession>(h);
    if (!cs) return rc::InvalidHandle;
    if (cs->hle) return hle_session_request(*this, t, cs->hle, buf, size);
    // guest-served session: queue the request and wait for the server's reply
    if (!mem.is_accessible(buf, size, MP_RW)) return rc::InvalidAddress;
    GuestRequest rq;
    rq.client = &t; rq.client_buf = buf;
    rq.msg.assign(mem.host(buf), mem.host(buf) + size);
    std::unique_lock<std::mutex> lk(lock);
    if (terminating_) throw ProcessExit{0};
    cs->server->pending.push_back(&rq);
    notify_waiters(*cs->server);
    t.wait = WaitKind::Sync; t.woken = false;
    while (!rq.done) {
        if (terminating_) throw ProcessExit{0};
        t.woken = false;
        t.cv.wait(lk, [&] { return t.woken || rq.done || terminating_; });
    }
    t.wait = WaitKind::None;
    return rq.result;
}

Result Process::reply_and_receive(KThread& t, uint64_t buf, uint64_t size, const uint32_t* hs, uint32_t n, uint32_t reply_target, int64_t timeout, int32_t& index) {
    if (n > 0x40) return rc::OutOfRange;
    if (!mem.is_accessible(buf, size, MP_RW)) return rc::InvalidAddress;
    std::unique_lock<std::mutex> lk(lock);
    if (reply_target) {
        auto ss = handles.get_as<KServerSession>(reply_target);
        if (!ss) return rc::InvalidHandle;
        GuestRequest* cur = ss->current;
        if (!cur) return rc::InvalidState;
        size_t len = std::min<size_t>(size, cur->msg.size());
        std::memcpy(mem.host(cur->client_buf), mem.host(buf), len);
        ss->current = nullptr;
        cur->done = true; cur->result = rc::Success;
        cur->client->woken = true; cur->client->cv.notify_one();
    }
    std::vector<std::shared_ptr<KObject>> keep;
    std::vector<KSyncObject*> objs;
    lk.unlock();
    for (uint32_t i = 0; i < n; i++) {
        auto o = handles.get(hs[i]);
        auto* so = dynamic_cast<KSyncObject*>(o.get());
        if (!so || (so->type() != KType::ServerSession && so->type() != KType::ServerPort)) return rc::InvalidHandle;
        keep.push_back(o); objs.push_back(so);
    }
    lk.lock();
    bool registered = false;
    Result res = rc::Success;
    auto dl = timeout >= 0 && timeout < (int64_t(1) << 60) ? std::chrono::steady_clock::now() + std::chrono::nanoseconds(real_ns(timeout)) : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (terminating_) throw ProcessExit{0};
        if (t.cancel_sync) { t.cancel_sync = false; res = rc::Cancelled; break; }
        bool found = false;
        for (uint32_t i = 0; i < n && !found; i++) {
            if (objs[i]->type() == KType::ServerPort) { if (objs[i]->signaled()) { index = int32_t(i); found = true; } continue; }
            auto* ss = static_cast<KServerSession*>(objs[i]);
            if (!ss->pending.empty()) {
                GuestRequest* rq = ss->pending.front(); ss->pending.pop_front();
                ss->current = rq;
                size_t len = std::min<size_t>(size, rq->msg.size());
                std::memcpy(mem.host(buf), rq->msg.data(), len);
                index = int32_t(i); found = true;
            } else if (ss->client_closed) { index = int32_t(i); res = rc::SessionClosed; found = true; }
        }
        if (found) break;
        if (timeout == 0) { res = rc::TimedOut; break; }
        if (!registered) { for (auto* o : objs) o->waiters.push_back(&t); registered = true; }
        t.wait = WaitKind::Sync; t.woken = false;
        bool timed_out = false;
        while (!t.woken) {
            if (terminating_) throw ProcessExit{0};
            if (dl == std::chrono::steady_clock::time_point::max()) t.cv.wait(lk);
            else if (t.cv.wait_until(lk, dl) == std::cv_status::timeout && !t.woken) { timed_out = true; break; }
        }
        if (timed_out) { res = rc::TimedOut; break; }
    }
    if (registered) for (auto* o : objs) o->waiters.erase(std::remove(o->waiters.begin(), o->waiters.end(), &t), o->waiters.end());
    t.wait = WaitKind::None;
    if (res == rc::TimedOut) index = -1;
    return res;
}

} // namespace nxrt
