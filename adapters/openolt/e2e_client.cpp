// pai-openolt-e2e: drives a running OpenOLT agent the way VOLTHA's openolt
// adapter does (indications, activation on discovery, OMCI, tech profile,
// flows, statistics, teardown) and checks every step. Used by
// tests/e2e/run.sh against gopon's ont-simulator.
//
// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "voltha_protos/openolt.grpc.pb.h"

namespace {

namespace oo = ::openolt;
namespace tp = ::tech_profile;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Options {
    std::string agent = "127.0.0.1:9191";
    uint32_t onus = 16;
    uint32_t pons = 1;
    int timeout_s = 300;
    uint32_t workers = 32;
    uint32_t mib_walks = 4;  // ONUs that get a full MIB upload-next walk
    bool service = true;     // tech profile + flows per ONU
};

std::string sn_text(const oo::SerialNumber& sn) {
    std::string s = sn.vendor_id();
    char b[3];
    for (unsigned char c : sn.vendor_specific()) {
        std::snprintf(b, sizeof b, "%02X", c);
        s += b;
    }
    return s;
}

std::string hex(const std::vector<uint8_t>& v) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (auto c : v) {
        s += d[c >> 4];
        s += d[c & 15];
    }
    return s;
}

// G.988 baseline message: TCI, message type with AR, device ID 0x0A, ME.
std::vector<uint8_t> omci(uint16_t tci, uint8_t mt, uint16_t me_class, uint16_t inst, uint16_t arg = 0, bool with_arg = false) {
    std::vector<uint8_t> f(44, 0);
    f[0] = static_cast<uint8_t>(tci >> 8);
    f[1] = static_cast<uint8_t>(tci);
    f[2] = static_cast<uint8_t>(0x40 | mt);
    f[3] = 0x0A;
    f[4] = static_cast<uint8_t>(me_class >> 8);
    f[5] = static_cast<uint8_t>(me_class);
    f[6] = static_cast<uint8_t>(inst >> 8);
    f[7] = static_cast<uint8_t>(inst);
    if (with_arg) {
        f[8] = static_cast<uint8_t>(arg >> 8);
        f[9] = static_cast<uint8_t>(arg);
    }
    f[43] = 0x28;
    return f;
}

constexpr uint8_t kMibUpload = 0x0D, kMibUploadNext = 0x0E, kMibReset = 0x0F;

struct OnuState {
    uint32_t intf = 0, onu_id = 0;
    oo::SerialNumber sn;
    bool up = false;
    std::deque<std::string> omci;  // responses not yet consumed
};

class Client {
public:
    explicit Client(const Options& o) : opt_(o) {
        channel_ = grpc::CreateChannel(o.agent, grpc::InsecureChannelCredentials());
        stub_ = oo::Openolt::NewStub(channel_);
    }

    int run() {
        auto t0 = Clock::now();
        deadline_ = t0 + std::chrono::seconds(opt_.timeout_s);
        if (!channel_->WaitForConnected(std::chrono::system_clock::now() + 30s)) return fail("agent not reachable at " + opt_.agent);

        oo::DeviceInfo info;
        if (auto st = call(&oo::Openolt::Stub::GetDeviceInfo, oo::Empty{}, &info); !st.ok())
            return fail("GetDeviceInfo: " + st.error_message());
        for (const auto& p : info.ranges(0).pools()) {
            if (p.type() == oo::DeviceInfo_DeviceResourceRanges_Pool::ONU_ID) onu_base_ = p.start();
            if (p.type() == oo::DeviceInfo_DeviceResourceRanges_Pool::ALLOC_ID) alloc_base_ = p.start();
            if (p.type() == oo::DeviceInfo_DeviceResourceRanges_Pool::GEMPORT_ID) gem_base_ = p.start();
        }
        std::printf("device: %s %s fw %s, %u PON ports, %s\n", info.vendor().c_str(), info.model().c_str(),
                    info.firmware_version().c_str(), info.pon_ports(), info.ranges(0).technology().c_str());
        if (info.pon_ports() < opt_.pons) return fail("agent serves fewer PON ports than --pons");

        start_indications();
        if (!wait([&] { return olt_up_ && pons_up_.size() >= opt_.pons; }))
            return fail("OLT / PON interfaces did not come up");
        std::printf("indications: OLT up, %zu PON interfaces up\n", pons_up_.size());

        // Activation is driven from the indication thread, as the adapter does.
        if (!wait([&] { return up_count_ >= opt_.onus; }))
            return fail("ONUs up: " + std::to_string(up_count_) + " of " + std::to_string(opt_.onus) + ", discovered " +
                        std::to_string(discovered_.size()) + ", activate errors " + std::to_string(activate_errors_));
        auto t_up = Clock::now();
        std::printf("activation: %u ONUs discovered and up in %.1f s\n", opt_.onus, secs(t0, t_up));

        if (!for_each_onu("OMCI MIB reset + upload", [&](OnuState& o, std::string* err) { return mib(o, err); }))
            return 1;
        uint32_t walks = 0;
        for (auto& [key, o] : snapshot()) {
            if (walks++ >= opt_.mib_walks) break;
            std::string err;
            uint32_t n = 0;
            if (!mib_walk(*o, &n, &err)) return fail(sn_text(o->sn) + ": " + err);
            std::printf("  %s: full MIB upload, %u messages\n", sn_text(o->sn).c_str(), n);
        }
        if (opt_.service &&
            !for_each_onu("tech profile + flows", [&](OnuState& o, std::string* err) { return service(o, err); }))
            return 1;
        if (!for_each_onu("statistics", [&](OnuState& o, std::string* err) { return stats(o, err); })) return 1;
        if (!for_each_onu("DeleteOnu", [&](OnuState& o, std::string* err) { return remove(o, err); })) return 1;

        stop_indications();
        std::printf("OMCI retries: %llu, alarm indications: %llu\n",
                    static_cast<unsigned long long>(omci_retries_.load()), static_cast<unsigned long long>(alarms_));
        std::printf("openolt e2e passed in %.1f s (%u ONUs, %u PON ports)\n", secs(t0, Clock::now()), opt_.onus,
                    opt_.pons);
        return 0;
    }

private:
    template <class Req, class Resp = oo::Empty>
    grpc::Status call(grpc::Status (oo::Openolt::Stub::*rpc)(grpc::ClientContext*, const Req&, Resp*), const Req& req,
                      Resp* resp = nullptr) {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + 30s);
        Resp tmp;
        return (stub_.get()->*rpc)(&ctx, req, resp ? resp : &tmp);
    }

    static double secs(Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double>(b - a).count();
    }

    int fail(const std::string& what) {
        std::fprintf(stderr, "openolt e2e FAILED: %s\n", what.c_str());
        stop_indications();
        return 1;
    }

    template <class Pred>
    bool wait(Pred pred) {
        std::unique_lock lk(m_);
        return cv_.wait_until(lk, deadline_, pred);
    }

    void start_indications() {
        stream_ctx_ = std::make_unique<grpc::ClientContext>();
        stream_ = stub_->EnableIndication(stream_ctx_.get(), oo::Empty{});
        reader_ = std::thread([this] {
            oo::Indication ind;
            while (stream_->Read(&ind)) on_indication(ind);
        });
    }

    void stop_indications() {
        if (!reader_.joinable()) return;
        stream_ctx_->TryCancel();
        reader_.join();
        stream_->Finish();
    }

    void on_indication(const oo::Indication& ind) {
        std::unique_lock lk(m_);
        if (ind.has_olt_ind()) {
            olt_up_ = ind.olt_ind().oper_state() == "up";
        } else if (ind.has_intf_oper_ind()) {
            const auto& i = ind.intf_oper_ind();
            if (i.type() == "pon" && i.oper_state() == "up") pons_up_.insert(i.intf_id());
        } else if (ind.has_onu_disc_ind()) {
            const auto& d = ind.onu_disc_ind();
            auto sn = sn_text(d.serial_number());
            if (d.intf_id() >= opt_.pons || discovered_.contains(sn)) return;
            discovered_.insert(sn);
            auto& o = onus_[{d.intf_id(), next_id_[d.intf_id()]++}];
            o.intf = d.intf_id();
            o.onu_id = onu_base_ + (next_id_[d.intf_id()] - 1);
            o.sn = d.serial_number();
            onu_by_id_[{o.intf, o.onu_id}] = &o;
            oo::Onu req;
            req.set_intf_id(o.intf);
            req.set_onu_id(o.onu_id);
            *req.mutable_serial_number() = o.sn;
            lk.unlock();
            if (auto st = call(&oo::Openolt::Stub::ActivateOnu, req); !st.ok()) {
                std::fprintf(stderr, "ActivateOnu %s: %s\n", sn.c_str(), st.error_message().c_str());
                std::lock_guard g(m_);
                ++activate_errors_;
            }
            return;
        } else if (ind.has_onu_ind()) {
            const auto& i = ind.onu_ind();
            auto it = onu_by_id_.find({i.intf_id(), i.onu_id()});
            if (it == onu_by_id_.end()) return;
            bool up = i.oper_state() == "up";
            if (up && !it->second->up) ++up_count_;
            if (!up && it->second->up) --up_count_;
            it->second->up = up;
        } else if (ind.has_omci_ind()) {
            const auto& i = ind.omci_ind();
            auto it = onu_by_id_.find({i.intf_id(), i.onu_id()});
            if (it != onu_by_id_.end()) it->second->omci.push_back(i.pkt());
        } else if (ind.has_alarm_ind()) {
            ++alarms_;
        }
        lk.unlock();
        cv_.notify_all();
    }

    std::vector<std::pair<std::pair<uint32_t, uint32_t>, OnuState*>> snapshot() {
        std::lock_guard lk(m_);
        std::vector<std::pair<std::pair<uint32_t, uint32_t>, OnuState*>> v;
        for (auto& [k, o] : onus_) v.emplace_back(k, &o);
        return v;
    }

    // One OMCI request / response; retries like the adapter on timeout.
    std::optional<std::string> transact(OnuState& o, uint8_t mt, uint16_t me_class, uint16_t inst, uint16_t arg,
                                        bool with_arg, std::string* err) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            uint16_t tci = static_cast<uint16_t>(0x8000 | (tci_++ & 0x7FFF));
            oo::OmciMsg msg;
            msg.set_intf_id(o.intf);
            msg.set_onu_id(o.onu_id);
            msg.set_pkt(hex(omci(tci, mt, me_class, inst, arg, with_arg)));
            if (auto st = call(&oo::Openolt::Stub::OmciMsgOut, msg); !st.ok()) {
                *err = "OmciMsgOut: " + st.error_message();
                return std::nullopt;
            }
            std::unique_lock lk(m_);
            auto until = std::min(deadline_, Clock::now() + 5s);
            std::optional<std::string> got;
            cv_.wait_until(lk, until, [&] {
                while (!o.omci.empty()) {
                    auto p = std::move(o.omci.front());
                    o.omci.pop_front();
                    if (p.size() >= 4 && (static_cast<uint8_t>(p[0]) << 8 | static_cast<uint8_t>(p[1])) == tci &&
                        (static_cast<uint8_t>(p[2]) & 0x1F) == mt) {
                        got = std::move(p);
                        return true;
                    }
                }
                return false;
            });
            if (got) return got;
            ++omci_retries_;
        }
        *err = "no OMCI response to message type " + std::to_string(mt);
        return std::nullopt;
    }

    bool mib(OnuState& o, std::string* err) {
        auto r = transact(o, kMibReset, 2, 0, 0, false, err);
        if (!r) return false;
        if (r->size() < 40) return (*err = "short OMCI response"), false;
        if (static_cast<uint8_t>((*r)[8]) != 0) return (*err = "MIB reset result " + std::to_string((*r)[8])), false;
        r = transact(o, kMibUpload, 2, 0, 0, false, err);
        if (!r || r->size() < 40) return r ? (*err = "short OMCI response", false) : false;
        uint16_t n = static_cast<uint8_t>((*r)[8]) << 8 | static_cast<uint8_t>((*r)[9]);
        if (n == 0) return (*err = "MIB upload announced no messages"), false;
        return true;
    }

    bool mib_walk(OnuState& o, uint32_t* count, std::string* err) {
        auto r = transact(o, kMibUpload, 2, 0, 0, false, err);
        if (!r) return false;
        uint16_t n = static_cast<uint8_t>((*r)[8]) << 8 | static_cast<uint8_t>((*r)[9]);
        for (uint16_t i = 0; i < n; ++i)
            if (!transact(o, kMibUploadNext, 2, 0, i, true, err)) return false;
        *count = n;
        return true;
    }

    bool service(OnuState& o, std::string* err) {
        uint32_t idx = o.onu_id - onu_base_;
        uint32_t alloc = alloc_base_ + idx, gem = gem_base_ + idx;
        tp::TrafficSchedulers s;
        s.set_intf_id(o.intf);
        s.set_onu_id(o.onu_id);
        auto* ts = s.add_traffic_scheds();
        ts->set_direction(tp::UPSTREAM);
        ts->set_alloc_id(alloc);
        ts->set_tech_profile_id(64);
        ts->mutable_scheduler()->set_additional_bw(tp::AdditionalBW_BestEffort);
        ts->mutable_traffic_shaping_info()->set_cir(1000);
        ts->mutable_traffic_shaping_info()->set_pir(10000);
        if (auto st = call(&oo::Openolt::Stub::CreateTrafficSchedulers, s); !st.ok())
            return (*err = "CreateTrafficSchedulers: " + st.error_message()), false;
        tp::TrafficQueues q;
        q.set_intf_id(o.intf);
        q.set_onu_id(o.onu_id);
        q.set_tech_profile_id(64);
        for (auto dir : {tp::UPSTREAM, tp::DOWNSTREAM}) {
            auto* t = q.add_traffic_queues();
            t->set_direction(dir);
            t->set_gemport_id(gem);
            t->set_aes_encryption(true);
        }
        if (auto st = call(&oo::Openolt::Stub::CreateTrafficQueues, q); !st.ok())
            return (*err = "CreateTrafficQueues: " + st.error_message()), false;

        uint64_t base = (uint64_t{o.intf} << 32 | o.onu_id) * 4;
        auto flow = [&](uint64_t id, const char* type) {
            oo::Flow f;
            f.set_access_intf_id(static_cast<int32_t>(o.intf));
            f.set_onu_id(static_cast<int32_t>(o.onu_id));
            f.set_flow_id(id);
            f.set_flow_type(type);
            f.set_gemport_id(static_cast<int32_t>(gem));
            f.set_alloc_id(static_cast<int32_t>(alloc));
            f.set_priority(1000);
            return f;
        };
        auto eapol = flow(base + 1, "upstream");
        eapol.mutable_classifier()->set_eth_type(0x888e);
        eapol.mutable_action()->mutable_cmd()->set_trap_to_host(true);
        auto up = flow(base + 2, "upstream");
        up.mutable_classifier()->set_o_vid(10);
        up.mutable_classifier()->set_pkt_tag_type("single_tag");
        up.mutable_action()->mutable_cmd()->set_translate_outer_tag(true);
        up.mutable_action()->set_o_vid(100 + o.onu_id);
        auto down = flow(base + 2, "downstream");
        down.mutable_classifier()->set_o_vid(100 + o.onu_id);
        down.mutable_classifier()->set_pkt_tag_type("single_tag");
        down.mutable_action()->mutable_cmd()->set_translate_outer_tag(true);
        down.mutable_action()->set_o_vid(10);
        for (const auto* f : {&eapol, &up, &down})
            if (auto st = call(&oo::Openolt::Stub::FlowAdd, *f); !st.ok())
                return (*err = "FlowAdd " + f->flow_type() + ": " + st.error_message()), false;
        return true;
    }

    bool stats(OnuState& o, std::string* err) {
        oo::Onu req;
        req.set_intf_id(o.intf);
        req.set_onu_id(o.onu_id);
        oo::OnuStatistics s;
        if (auto st = call(&oo::Openolt::Stub::GetOnuStatistics, req, &s); !st.ok())
            return (*err = "GetOnuStatistics: " + st.error_message()), false;
        if (s.rx_omci() == 0) return (*err = "no OMCI counted"), false;
        oo::OnuInfo info;
        if (auto st = call(&oo::Openolt::Stub::GetOnuInfo, req, &info); !st.ok())
            return (*err = "GetOnuInfo: " + st.error_message()), false;
        if (info.state() != oo::OnuInfo::ACTIVE) return (*err = "ONU not ACTIVE"), false;
        return true;
    }

    bool remove(OnuState& o, std::string* err) {
        oo::Onu req;
        req.set_intf_id(o.intf);
        req.set_onu_id(o.onu_id);
        req.mutable_serial_number()->CopyFrom(o.sn);
        if (auto st = call(&oo::Openolt::Stub::DeleteOnu, req); !st.ok())
            return (*err = "DeleteOnu: " + st.error_message()), false;
        oo::OnuInfo info;
        if (auto st = call(&oo::Openolt::Stub::GetOnuInfo, req, &info); !st.ok() ||
                                                                         info.state() != oo::OnuInfo::NOT_CONFIGURED)
            return (*err = "ONU still configured after DeleteOnu"), false;
        return true;
    }

    template <class Fn>
    bool for_each_onu(const char* what, Fn fn) {
        auto t0 = Clock::now();
        auto all = snapshot();
        std::atomic<std::size_t> next{0};
        std::mutex em;
        std::vector<std::string> errors;
        std::vector<std::thread> pool;
        for (uint32_t w = 0; w < std::min<std::size_t>(opt_.workers, all.size()); ++w) {
            pool.emplace_back([&] {
                for (std::size_t i; (i = next++) < all.size();) {
                    std::string err;
                    if (!fn(*all[i].second, &err)) {
                        std::lock_guard lk(em);
                        errors.push_back(sn_text(all[i].second->sn) + ": " + err);
                    }
                }
            });
        }
        for (auto& t : pool) t.join();
        std::printf("%s: %zu ONUs in %.1f s, %zu failed\n", what, all.size(), secs(t0, Clock::now()), errors.size());
        for (std::size_t i = 0; i < errors.size() && i < 10; ++i) std::fprintf(stderr, "  %s\n", errors[i].c_str());
        if (!errors.empty()) {
            fail(std::string(what) + ": " + std::to_string(errors.size()) + " ONUs failed");
            return false;
        }
        return true;
    }

    Options opt_;
    std::shared_ptr<grpc::Channel> channel_;
    std::unique_ptr<oo::Openolt::Stub> stub_;
    std::unique_ptr<grpc::ClientContext> stream_ctx_;
    std::unique_ptr<grpc::ClientReader<oo::Indication>> stream_;
    std::thread reader_;
    Clock::time_point deadline_;

    std::mutex m_;
    std::condition_variable cv_;
    bool olt_up_ = false;
    std::set<uint32_t> pons_up_;
    std::set<std::string> discovered_;
    std::map<std::pair<uint32_t, uint32_t>, OnuState> onus_;  // (intf, discovery order)
    std::map<std::pair<uint32_t, uint32_t>, OnuState*> onu_by_id_;
    std::map<uint32_t, uint32_t> next_id_;
    uint32_t up_count_ = 0;
    uint32_t activate_errors_ = 0;
    uint64_t alarms_ = 0;
    uint32_t onu_base_ = 1, alloc_base_ = 1024, gem_base_ = 1024;
    std::atomic<uint32_t> tci_{1};
    std::atomic<uint64_t> omci_retries_{0};
};

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto val = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--agent") o.agent = val();
        else if (a == "--onus") o.onus = static_cast<uint32_t>(std::stoul(val()));
        else if (a == "--pons") o.pons = static_cast<uint32_t>(std::stoul(val()));
        else if (a == "--timeout") o.timeout_s = std::stoi(val());
        else if (a == "--workers") o.workers = static_cast<uint32_t>(std::stoul(val()));
        else if (a == "--mib-walks") o.mib_walks = static_cast<uint32_t>(std::stoul(val()));
        else if (a == "--no-service") o.service = false;
        else {
            std::fprintf(stderr,
                         "usage: %s [--agent ADDR] [--onus N] [--pons N] [--timeout S] [--workers N] "
                         "[--mib-walks N] [--no-service]\n",
                         argv[0]);
            return 2;
        }
    }
    return Client(o).run();
}
