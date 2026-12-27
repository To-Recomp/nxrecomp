// Small system services: lm (guest logger), set, apm, time:u, pctl, acc:u0, aoc:u, mm:u, csrng.
#include "nxrt/service_list.hpp"
#include <chrono>
#include <cinttypes>
#include <ctime>
#include <random>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef GetCurrentTime         // winbase.h macro, also the name of clock IPC commands
#endif

namespace nxrt {

namespace {

// ---------------------------------------------------------------- lm -------------------------------------------------
class ILogger : public Interface {
public:
    explicit ILogger(Process& p) : Interface(p, "nn::lm::ILogger") {
        cmd(0, "Log", &ILogger::Log);
        cmd(1, "SetDestination", &ILogger::SetDestination);
    }
    // LogPacketHeader: u64 pid, u64 tid, u8 flags (1 head, 2 tail), u8 pad, u8 severity, u8 verbosity, u32 payload size;
    // payload: TLV chunks {u8 type, u8 size, bytes}: 2 message, 3 line, 4 file, 5 function, 6 module, 7 thread, 10 program name
    Result Log(IpcCall& c) {
        BufRef b = c.in_buf(0);
        if (proc.cfg.log_services) proc.log("lm", "Log: A=%zu X=%zu size=%llu", c.msg.a.size(), c.msg.x.size(), (unsigned long long)b.size);
        if (!b || b.size < 0x18) return 0;
        uint8_t flags = b.p[16], sev = b.p[18];
        uint32_t psz; std::memcpy(&psz, b.p + 20, 4);
        if (0x18ull + psz > b.size) psz = uint32_t(b.size - 0x18);
        if (proc.cfg.log_services) proc.log("lm", "packet flags=0x%02x severity=%u payload=%u buffer=%llu", flags, sev, psz, (unsigned long long)b.size);
        const uint8_t* d = b.p + 0x18;
        for (uint32_t i = 0; i + 2 <= psz;) {
            uint8_t type = d[i], sz = d[i + 1];
            if (i + 2 + sz > psz) break;
            std::string s(reinterpret_cast<const char*>(d + i + 2), sz);
            switch (type) {
            case 2: msg_ += s; break;
            case 3: if (sz == 4) std::memcpy(&line_, d + i + 2, 4); break;
            case 4: file_ = s; break;
            case 6: module_ = s; break;
            case 7: thread_ = s; break;
            default: break;
            }
            i += 2 + sz;
        }
        if (flags & 2) {
            static const char* sevs[] = {"trace", "info", "warn", "error", "fatal"};
            while (!msg_.empty() && (msg_.back() == '\n' || msg_.back() == '\r')) msg_.pop_back();
            proc.log("guest-log", "%s %s%s%s: %s", sev < 5 ? sevs[sev] : "?", module_.c_str(), file_.empty() ? "" : " ", file_.c_str(), msg_.c_str());
            msg_.clear(); file_.clear(); module_.clear(); thread_.clear(); line_ = 0;
        }
        return 0;
    }
    Result SetDestination(IpcCall& c) { c.pop<uint32_t>(); return 0; }
private:
    std::string msg_, file_, module_, thread_; uint32_t line_ = 0;
};
class ILogService : public Interface {
public:
    explicit ILogService(Process& p) : Interface(p, "lm") { cmd(0, "OpenLogger", &ILogService::OpenLogger); }
    Result OpenLogger(IpcCall& c) { c.out_object(std::make_shared<ILogger>(proc)); return 0; }
};

// ---------------------------------------------------------------- set -------------------------------------------------
const char* kLangCodes[] = {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW", "en-GB", "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"};
constexpr int kNumLang = 18;
uint64_t lang_code(int i) { uint64_t v = 0; std::memcpy(&v, kLangCodes[i], std::strlen(kLangCodes[i])); return v; }

class ISet : public Interface {
public:
    explicit ISet(Process& p) : Interface(p, "set") {
        cmd(0, "GetLanguageCode", &ISet::GetLanguageCode);
        cmd(1, "GetAvailableLanguageCodes", &ISet::GetAvailable);
        cmd(2, "MakeLanguageCode", &ISet::MakeLanguageCode);
        cmd(3, "GetAvailableLanguageCodeCount", &ISet::GetCount);
        cmd(4, "GetRegionCode", &ISet::GetRegionCode);
        cmd(5, "GetAvailableLanguageCodes2", &ISet::GetAvailable);
        cmd(6, "GetAvailableLanguageCodeCount2", &ISet::GetCount);
    }
    Result GetLanguageCode(IpcCall& c) { c.push<uint64_t>(lang_code(proc.cfg.language)); return 0; }
    Result GetAvailable(IpcCall& c) {
        BufRef o = c.out_buf(0);
        int n = o ? int(std::min<uint64_t>(o.size / 8, kNumLang)) : 0;
        for (int i = 0; i < n; i++) { uint64_t v = lang_code(i); std::memcpy(o.p + 8 * i, &v, 8); }
        c.push<int32_t>(n);
        return 0;
    }
    Result MakeLanguageCode(IpcCall& c) { int32_t i = c.pop<int32_t>(); if (i < 0 || i >= kNumLang) return 0x1A0E; c.push<uint64_t>(lang_code(i)); return 0; }
    Result GetCount(IpcCall& c) { c.push<int32_t>(kNumLang); return 0; }
    Result GetRegionCode(IpcCall& c) { c.push<int32_t>(proc.cfg.region); return 0; }
};

// ---------------------------------------------------------------- apm -------------------------------------------------
class IApmSession : public Interface {
public:
    explicit IApmSession(Process& p) : Interface(p, "nn::apm::ISession") {
        cmd(0, "SetPerformanceConfiguration", &IApmSession::Set);
        cmd(1, "GetPerformanceConfiguration", &IApmSession::Get);
        cmd(2, "SetCpuOverclockEnabled", &IApmSession::Overclock);
    }
    Result Set(IpcCall& c) { uint32_t mode = c.pop<uint32_t>(), cfg = c.pop<uint32_t>(); if (mode < 2) conf_[mode] = cfg; return 0; }
    Result Get(IpcCall& c) { uint32_t mode = c.pop<uint32_t>(); c.push<uint32_t>(mode < 2 ? conf_[mode] : 0); return 0; }
    Result Overclock(IpcCall& c) { c.pop<uint8_t>(); return 0; }
private:
    uint32_t conf_[2] = {0x00010000, 0x00010000};
};
class IApmManager : public Interface {
public:
    explicit IApmManager(Process& p) : Interface(p, "apm") {
        cmd(0, "OpenSession", &IApmManager::OpenSession);
        cmd(1, "GetPerformanceMode", &IApmManager::GetPerformanceMode);
        cmd(6, "IsCpuOverclockEnabled", &IApmManager::IsOverclock);
    }
    Result OpenSession(IpcCall& c) { c.out_object(std::make_shared<IApmSession>(proc)); return 0; }
    Result GetPerformanceMode(IpcCall& c) { c.push<uint32_t>(0); return 0; }   // 0: normal (handheld clocks)
    Result IsOverclock(IpcCall& c) { c.push<uint8_t>(0); return 0; }
};

// ---------------------------------------------------------------- time -------------------------------------------------
struct Civil { int64_t y; unsigned m, d; };
Civil civil_from_days(int64_t z) {      // Howard Hinnant's days_from_civil inverse (proleptic Gregorian)
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = unsigned(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = int64_t(yoe) + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return Civil{y + (m <= 2), m, d};
}
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = unsigned(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + int64_t(doe) - 719468;
}
// Seconds east of UTC in the host's time zone at `t`; 0 when the host cannot convert it. Windows asks Win32 and not the CRT:
// the CRT misreads an IANA `TZ` such as the "Europe/Paris" that MSYS2 shells export.
int32_t host_utc_offset(int64_t t) {
#ifdef _WIN32
    const int64_t epoch = 11644473600ll, hz = 10000000ll;          // FILETIME: 100 ns since 1601
    if (t < -epoch) return 0;
    uint64_t u = uint64_t(t + epoch) * uint64_t(hz);
    FILETIME uf{DWORD(u), DWORD(u >> 32)}, lf{};
    SYSTEMTIME us{}, ls{};
    if (!FileTimeToSystemTime(&uf, &us) || !SystemTimeToTzSpecificLocalTime(nullptr, &us, &ls) || !SystemTimeToFileTime(&ls, &lf)) return 0;
    uint64_t l = uint64_t(lf.dwHighDateTime) << 32 | lf.dwLowDateTime;
    return int32_t((int64_t(l) - int64_t(u)) / hz);
#else
    time_t tt = time_t(t);
    tm local{};
    return localtime_r(&tt, &local) ? int32_t(local.tm_gmtoff) : 0;
#endif
}
int32_t utc_offset(const Process& p, int64_t t) { return p.cfg.utc_offset ? p.cfg.utc_offset(t) : host_utc_offset(t); }

// Wall-clock seconds as the guest sees them: the host clock at the first query, then advancing with the (possibly --time-scale'd) guest clock.
int64_t posix_now(const Process& p) {
    static const int64_t base = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() - int64_t(p.ns_since_start() / 1000000000ull);
    return base + int64_t(p.ns_since_start() / 1000000000ull);
}

// Time shared memory (0x1000 bytes, layout as in the time sysmodule): lock-free double-buffered records
//   0x00 steady clock context  {u32 counter, pad, 2 x {u64 internal offset, u128 clock source id}}
//   0x38 local system clock context, 0x80 network system clock context  {u32 counter, pad, 2 x SystemClockContext(0x20)}
//   0xC8 automatic correction flag (u8), 0xD0 continuous adjustment time point
// record n is stored in slot (counter & 1) and counter is published last.
struct TimeState {
    explicit TimeState(Process& p) : shm(std::make_shared<KSharedMemory>(p, 0x1000)) {
        static const uint8_t id[16] = {0x5A, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
        const int64_t steady_base_ns = 99999ll * 1000000000ll;         // steady ns = tick ns + this, so steady time starts near 100000 s
        int64_t steady_now_s = int64_t(p.ns_since_start() / 1000000000ull) + 100000;
        // steady clock context
        uint8_t c[0x18] = {}; std::memcpy(c, &steady_base_ns, 8); std::memcpy(c + 8, id, 16);
        publish(0x00, 4, c, sizeof c);
        // system clock contexts: current time = steady seconds + offset
        int64_t offset = posix_now(p) - steady_now_s;
        uint8_t sc[0x20] = {}; std::memcpy(sc, &offset, 8); std::memcpy(sc + 8, &steady_now_s, 8); std::memcpy(sc + 16, id, 16);
        publish(0x38, 4, sc, sizeof sc);
        publish(0x80, 4, sc, sizeof sc);
        uint8_t on = 0; shm->write(0xC8, &on, 1);
        // continuous adjustment: {s64 base ns, s64 multiplier, s64 shift, s64 from ns, s64 to ns, u128 clock source id}.
        // The SDK reads the clock as tick ns + a ramp from `from` to `to` (+ context offset): a flat ramp at the steady
        // base. A wrong record size or source id makes it return an error and a zero time (1970 dates in the game).
        uint8_t adj[0x38] = {}; std::memcpy(adj + 0x18, &steady_base_ns, 8); std::memcpy(adj + 0x20, &steady_base_ns, 8); std::memcpy(adj + 0x28, id, 16);
        publish(0xD0, 4, adj, sizeof adj);
    }
    void publish(uint64_t off, uint64_t pad, const uint8_t* rec, size_t n) {
        uint32_t counter = 1;
        shm->write(off + 4 + pad + (counter & 1) * n, rec, n);
        shm->write(off, &counter, 4);
    }
    std::shared_ptr<KSharedMemory> shm;
};

class ISystemClock : public Interface {
public:
    explicit ISystemClock(Process& p) : Interface(p, "nn::timesrv::ISystemClock") {
        cmd(0, "GetCurrentTime", &ISystemClock::GetCurrentTime);
        cmd(2, "GetSystemClockContext", &ISystemClock::GetContext);
    }
    Result GetCurrentTime(IpcCall& c) { c.push<int64_t>(posix_now(proc)); return 0; }
    Result GetContext(IpcCall& c) {
        uint8_t ctx[0x20] = {};
        int64_t tp = int64_t(proc.ns_since_start() / 1000000000ull) + 100000;
        std::memcpy(ctx + 8, &tp, 8);
        ctx[0x10] = 0x5A;           // clock source id: any stable value
        c.push_bytes(ctx, sizeof ctx);
        return 0;
    }
};
class ISteadyClock : public Interface {
public:
    explicit ISteadyClock(Process& p) : Interface(p, "nn::timesrv::ISteadyClock") { cmd(0, "GetCurrentTimePoint", &ISteadyClock::GetCurrentTimePoint); }
    Result GetCurrentTimePoint(IpcCall& c) {
        uint8_t tp[0x18] = {};
        int64_t t = int64_t(proc.ns_since_start() / 1000000000ull) + 100000;
        std::memcpy(tp, &t, 8);
        tp[8] = 0x5A;
        c.push_bytes(tp, sizeof tp);
        return 0;
    }
};
class ITimeZoneService : public Interface {
public:
    explicit ITimeZoneService(Process& p) : Interface(p, "nn::timesrv::ITimeZoneService") {
        cmd(0, "GetDeviceLocationName", &ITimeZoneService::GetName);
        cmd(4, "LoadTimeZoneRule", &ITimeZoneService::LoadRule);
        cmd(100, "ToCalendarTime", &ITimeZoneService::ToCalendarTime);
        cmd(101, "ToCalendarTimeWithMyRule", &ITimeZoneService::ToCalendarTimeWithMyRule);
        cmd(201, "ToPosixTime", &ITimeZoneService::ToPosixTime);
        cmd(202, "ToPosixTimeWithMyRule", &ITimeZoneService::ToPosixTime);
    }
    // The clocks are UTC; calendar times are in the host's time zone. The rule blob is opaque to the guest, the conversions live
    // here, so the location name is only a placeholder.
    Result GetName(IpcCall& c) { char n[0x24] = "UTC"; c.push_bytes(n, sizeof n); return 0; }
    Result LoadRule(IpcCall& c) { BufRef o = c.out_buf(0); if (o) std::memset(o.p, 0, o.size); return 0; }
    Result ToCalendarTime(IpcCall& c) { return conv(c); }
    Result ToCalendarTimeWithMyRule(IpcCall& c) { return conv(c); }
    Result conv(IpcCall& c) {
        int64_t t = c.pop<int64_t>();
        const int32_t offset = utc_offset(proc, t);
        const int64_t local = t + offset;
        int64_t days = local >= 0 ? local / 86400 : -((-local + 86399) / 86400);
        int64_t sod = local - days * 86400;
        Civil cv = civil_from_days(days);
        uint16_t year = uint16_t(cv.y);
        uint8_t cal[8] = {uint8_t(year & 0xFF), uint8_t(year >> 8), uint8_t(cv.m), uint8_t(cv.d), uint8_t(sod / 3600), uint8_t(sod / 60 % 60), uint8_t(sod % 60), 0};
        uint32_t wday = uint32_t(((days % 7) + 11) % 7);           // 1970-01-01 was a Thursday (4)
        uint32_t yday = uint32_t(days - days_from_civil(cv.y, 1, 1));
        uint8_t add[0x18] = {};
        std::memcpy(add, &wday, 4); std::memcpy(add + 4, &yday, 4);
        // daylight saving: ahead of the smaller of the January and July offsets of that year
        const int64_t jan = days_from_civil(cv.y, 1, 1) * 86400, jul = days_from_civil(cv.y, 7, 1) * 86400;
        const int32_t dst = offset > std::min(utc_offset(proc, jan), utc_offset(proc, jul));
        char name[8] = "UTC";                                        // abbreviation: "UTC", "+01", "-0330"
        if (offset) {
            const int m = std::abs(offset) / 60;
            if (m % 60) std::snprintf(name, sizeof name, "%c%02d%02d", offset < 0 ? '-' : '+', m / 60 % 100, m % 60);
            else std::snprintf(name, sizeof name, "%c%02d", offset < 0 ? '-' : '+', m / 60 % 100);
        }
        std::memcpy(add + 8, name, 8); std::memcpy(add + 16, &dst, 4); std::memcpy(add + 20, &offset, 4);
        c.push_bytes(cal, 8); c.push_bytes(add, 0x18);
        return 0;
    }
    Result ToPosixTime(IpcCall& c) {      // in: CalendarTime (8), out: count + times
        uint8_t cal[8]; for (auto& b : cal) b = c.pop<uint8_t>();
        int64_t y = cal[0] | (cal[1] << 8);
        const int64_t local = days_from_civil(y, cal[2], cal[3]) * 86400 + cal[4] * 3600 + cal[5] * 60 + cal[6];
        // the offset at the answer, not at `local`; a time skipped or repeated by daylight saving gets one answer
        const int64_t t = local - utc_offset(proc, local - utc_offset(proc, local));
        BufRef o = c.out_buf(0);
        if (o && o.size >= 8) std::memcpy(o.p, &t, 8);
        c.push<int32_t>(1);
        return 0;
    }
};
class ITimeManager : public Interface {
public:
    explicit ITimeManager(Process& p, const char* nm) : Interface(p, nm) {
        cmd(0, "GetStandardUserSystemClock", &ITimeManager::UserClock);
        cmd(1, "GetStandardNetworkSystemClock", &ITimeManager::UserClock);
        cmd(2, "GetStandardSteadyClock", &ITimeManager::Steady);
        cmd(3, "GetTimeZoneService", &ITimeManager::Zone);
        cmd(4, "GetStandardLocalSystemClock", &ITimeManager::UserClock);
        cmd(20, "GetSharedMemoryNativeHandle", &ITimeManager::GetSharedMemory);
    }
    Result GetSharedMemory(IpcCall& c) { c.out_copy_handle(proc.add_handle(proc.ext<TimeState>("time").shm)); return 0; }
    Result UserClock(IpcCall& c) { c.out_object(std::make_shared<ISystemClock>(proc)); return 0; }
    Result Steady(IpcCall& c) { c.out_object(std::make_shared<ISteadyClock>(proc)); return 0; }
    Result Zone(IpcCall& c) { c.out_object(std::make_shared<ITimeZoneService>(proc)); return 0; }
};

// ---------------------------------------------------------------- pctl -------------------------------------------------
class IParentalControlService : public Interface {
public:
    explicit IParentalControlService(Process& p) : Interface(p, "nn::pctl::IParentalControlService") {
        cmd(1, "Initialize", &IParentalControlService::Nop);
        cmd(1031, "IsRestrictionEnabled", &IParentalControlService::False);
        cmd(1032, "GetFreeCommunicationApplicationListCount", &IParentalControlService::Zero);
    }
    Result Nop(IpcCall&) { return 0; }
    Result False(IpcCall& c) { c.push<uint8_t>(0); return 0; }
    Result Zero(IpcCall& c) { c.push<int32_t>(0); return 0; }
};
class IParentalControlFactory : public Interface {
public:
    explicit IParentalControlFactory(Process& p) : Interface(p, "pctl") {
        cmd(0, "CreateService", &IParentalControlFactory::Create);
        cmd(1, "CreateServiceWithoutInitialize", &IParentalControlFactory::Create);
    }
    Result Create(IpcCall& c) { c.out_object(std::make_shared<IParentalControlService>(proc)); return 0; }
};

// ---------------------------------------------------------------- acc -------------------------------------------------
constexpr uint8_t kUserId[16] = {0x01, 0, 0, 0, 0, 0, 0, 0, 0x02, 0, 0, 0, 0, 0, 0, 0};
class IProfile : public Interface {
public:
    explicit IProfile(Process& p) : Interface(p, "nn::account::IProfile") {
        cmd(1, "GetBase", &IProfile::GetBase);
        cmd(10, "GetImageSize", &IProfile::GetImageSize);
    }
    Result GetBase(IpcCall& c) {          // ProfileBase: uid(16), last edit timestamp (u64), nickname[0x20]
        uint8_t b[0x38] = {};
        std::memcpy(b, kUserId, 16);
        std::memcpy(b + 0x18, "Player", 6);
        c.push_bytes(b, sizeof b);
        return 0;
    }
    Result GetImageSize(IpcCall& c) { c.push<uint32_t>(0); return 0; }
};
class IManagerForApplication : public Interface {
public:
    explicit IManagerForApplication(Process& p) : Interface(p, "nn::account::baas::IManagerForApplication") {
        cmd(0, "CheckAvailability", &IManagerForApplication::Nop);
        cmd(1, "GetAccountId", &IManagerForApplication::GetAccountId);
    }
    Result Nop(IpcCall&) { return 0; }
    Result GetAccountId(IpcCall& c) { c.push<uint64_t>(0x0123456789ABCDEFull); return 0; }
};
class IAccountService : public Interface {
public:
    explicit IAccountService(Process& p) : Interface(p, "acc:u0") {
        cmd(0, "GetUserCount", &IAccountService::GetUserCount);
        cmd(1, "GetUserExistence", &IAccountService::GetUserExistence);
        cmd(2, "ListAllUsers", &IAccountService::List);
        cmd(3, "ListOpenUsers", &IAccountService::List);
        cmd(4, "GetLastOpenedUser", &IAccountService::GetLast);
        cmd(5, "GetProfile", &IAccountService::GetProfile);
        cmd(100, "InitializeApplicationInfo", &IAccountService::Nop);
        cmd(140, "InitializeApplicationInfoV2", &IAccountService::Nop);
        cmd(160, "InitializeApplicationInfoV3", &IAccountService::Nop);
        cmd(51, "TrySelectUserWithoutInteraction", &IAccountService::GetLast);
        cmd(150, "IsUserAccountSwitchLocked", &IAccountService::False);
        cmd(101, "GetBaasAccountManagerForApplication", &IAccountService::GetBaas);
    }
    Result GetUserCount(IpcCall& c) { c.push<int32_t>(1); return 0; }
    Result GetUserExistence(IpcCall& c) { c.push<uint8_t>(1); return 0; }
    Result List(IpcCall& c) { BufRef o = c.out_buf(0); if (o && o.size >= 16) { std::memset(o.p, 0, o.size); std::memcpy(o.p, kUserId, 16); } return 0; }
    Result GetLast(IpcCall& c) { c.push_bytes(kUserId, 16); return 0; }
    Result GetProfile(IpcCall& c) { c.out_object(std::make_shared<IProfile>(proc)); return 0; }
    Result Nop(IpcCall&) { return 0; }
    Result False(IpcCall& c) { c.push<uint8_t>(0); return 0; }
    Result GetBaas(IpcCall& c) { c.out_object(std::make_shared<IManagerForApplication>(proc)); return 0; }
};

// ---------------------------------------------------------------- csrng -------------------------------------------------
class ICsrng : public Interface {
public:
    explicit ICsrng(Process& p) : Interface(p, "csrng") { cmd(0, "GenerateRandomBytes", &ICsrng::Gen); }
    Result Gen(IpcCall& c) {
        BufRef o = c.out_buf(0);
        static std::random_device rd;
        std::mt19937_64 g(rd());
        for (uint64_t i = 0; o && i < o.size; i++) o.p[i] = uint8_t(g());
        return 0;
    }
};

// ---------------------------------------------------------------- aoc -------------------------------------------------
// Add-on content: the player has none installed (count 0). Command ids as in Ryujinx's IAddOnContentManager.
class IAddOnContentManager : public Interface {
public:
    explicit IAddOnContentManager(Process& p) : Interface(p, "aoc:u") {
        cmd(2, "CountAddOnContent", &IAddOnContentManager::Count);
        cmd(3, "ListAddOnContent", &IAddOnContentManager::List);
        cmd(5, "GetAddOnContentBaseId", &IAddOnContentManager::BaseId);
        cmd(7, "PrepareAddOnContent", &IAddOnContentManager::Prepare);
        cmd(8, "GetAddOnContentListChangedEvent", &IAddOnContentManager::ChangedEvent);
        cmd(9, "GetAddOnContentLostErrorCode", &IAddOnContentManager::LostError);
        cmd(10, "GetAddOnContentListChangedEventWithProcessId", &IAddOnContentManager::ChangedEvent);
        cmd(11, "NotifyMountAddOnContent", &IAddOnContentManager::Nop);
        cmd(12, "NotifyUnmountAddOnContent", &IAddOnContentManager::Nop);
        cmd(50, "CheckAddOnContentMountStatus", &IAddOnContentManager::Nop);
    }
    Result Nop(IpcCall&) { return 0; }
    Result LostError(IpcCall& c) { c.push<uint64_t>(0x7D0A4); return 0; }
    Result Count(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result List(IpcCall& c) { c.push<uint32_t>(0); return 0; }
    Result BaseId(IpcCall& c) { c.push<uint64_t>(proc.npdm.title_id + 0x1000); return 0; }
    Result Prepare(IpcCall&) { return 0x7D0A4 /* no such add-on content */; }
    Result ChangedEvent(IpcCall& c) { c.out_copy_handle(proc.add_handle(proc.new_event())); return 0; }
};

// ---------------------------------------------------------------- mm:u -------------------------------------------------
// Multimedia clock requests (nn::mm): the video decoder asks for a clock rate before it uses the engine. There is no engine to clock: every
// request is granted at once and Get reports the rate that was asked for.
class IMultimediaRequest : public Interface {
public:
    explicit IMultimediaRequest(Process& p) : Interface(p, "mm:u") {
        cmd(0, "InitializeOld", &IMultimediaRequest::Nop);
        cmd(1, "FinalizeOld", &IMultimediaRequest::Nop);
        cmd(2, "SetAndWaitOld", &IMultimediaRequest::SetAndWaitOld);
        cmd(3, "GetOld", &IMultimediaRequest::GetOld);
        cmd(4, "Initialize", &IMultimediaRequest::Initialize);
        cmd(5, "Finalize", &IMultimediaRequest::Nop);
        cmd(6, "SetAndWait", &IMultimediaRequest::SetAndWait);
        cmd(7, "Get", &IMultimediaRequest::Get);
    }
    Result Nop(IpcCall&) { return 0; }
    Result SetAndWaitOld(IpcCall& c) { c.pop<uint32_t>(); freq_ = c.pop<uint32_t>(); return 0; }
    Result GetOld(IpcCall& c) { c.push<uint32_t>(freq_); return 0; }
    Result Initialize(IpcCall& c) { c.push<uint32_t>(next_id_++); return 0; }
    Result SetAndWait(IpcCall& c) { c.pop<uint32_t>(); freq_ = c.pop<uint32_t>(); return 0; }
    Result Get(IpcCall& c) { c.push<uint32_t>(freq_); return 0; }
private:
    uint32_t freq_ = 0, next_id_ = 1;
};

// A service the title connects to at start-up but whose commands are not implemented: GetService
// succeeds and the first command aborts naming the service and the command number.
class IUnimplementedService : public Interface {
public:
    IUnimplementedService(Process& p, const char* nm) : Interface(p, nm) {}
};

} // namespace

void register_system_services(Process& p) {
    p.services["lm"] = [](Process& pr) { return std::make_shared<ILogService>(pr); };
    p.services["set"] = [](Process& pr) { return std::make_shared<ISet>(pr); };
    p.services["apm"] = [](Process& pr) { return std::make_shared<IApmManager>(pr); };
    p.services["time:u"] = [](Process& pr) { return std::make_shared<ITimeManager>(pr, "time:u"); };
    p.services["time:s"] = [](Process& pr) { return std::make_shared<ITimeManager>(pr, "time:s"); };
    p.services["pctl"] = [](Process& pr) { return std::make_shared<IParentalControlFactory>(pr); };
    p.services["acc:u0"] = [](Process& pr) { return std::make_shared<IAccountService>(pr); };
    p.services["aoc:u"] = [](Process& pr) { return std::make_shared<IAddOnContentManager>(pr); };
    p.services["ectx:aw"] = [](Process& pr) { return std::make_shared<IUnimplementedService>(pr, "ectx:aw"); };
    p.services["mm:u"] = [](Process& pr) { return std::make_shared<IMultimediaRequest>(pr); };
    p.services["csrng"] = [](Process& pr) { return std::make_shared<ICsrng>(pr); };
}

} // namespace nxrt
