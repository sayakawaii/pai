// pai-openolt-agent: serves the OpenOLT gRPC API on a PAI driver.
//
// SPDX-License-Identifier: Apache-2.0
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "agent.h"

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [options]\n"
                 "  --listen ADDR       gRPC address (default 0.0.0.0:9191)\n"
                 "  --driver NAME|PATH  PAI driver (default vpai)\n"
                 "  --config K=V[,K=V]  driver configuration, repeatable\n"
                 "  --pon-ports N       PON ports to serve (default: all the OLT has)\n"
                 "  --tech T            gpon | xgpon | xgspon | ngpon2 | 50gpon (default xgspon)\n"
                 "  --nni-ports N       NNI ports to report (default 1)\n"
                 "  --device-id MAC     DeviceInfo.device_id (default: derived from the configuration)\n"
                 "  --serial-number SN  DeviceInfo.device_serial_number (default: the device ID)\n"
                 "  --sai-library LIB   SAI implementation for NNI traps and UplinkPacketOut\n"
                 "  --sai-profile K=V[,K=V]  SAI profile values, repeatable\n"
                 "  --sai-nni I=LANE[:NETDEV]  NNI I is the SAI port with hardware lane LANE, its\n"
                 "                      host interface NETDEV (default nni<I>); repeatable\n"
                 "  --sai-pon I=LANE[:NETDEV]  PON port I faces the SAI port with lane LANE, its host\n"
                 "                      interface NETDEV (default pon<I>); repeatable\n"
                 "  --subscriber-traps pon|switch  where subscriber traps go (default: pon when the\n"
                 "                      driver has traps, else switch)\n"
                 "  --switch-multicast  replicate multicast streams in the switch (SAI L2MC) to the\n"
                 "                      --sai-pon ports of member PON ports\n",
                 argv0);
}

void split_kv(const std::string& list, std::vector<std::pair<std::string, std::string>>& out) {
    for (std::size_t pos = 0; pos <= list.size();) {
        auto end = list.find(',', pos);
        if (end == std::string::npos) end = list.size();
        auto item = list.substr(pos, end - pos);
        if (auto eq = item.find('='); eq != std::string::npos) out.emplace_back(item.substr(0, eq), item.substr(eq + 1));
        pos = end + 1;
    }
}

bool parse_port(const std::string& s, pai::openolt::Options::SaiPort& out) {
    const auto eq = s.find('=');
    if (eq == std::string::npos) return false;
    const auto colon = s.find(':', eq);
    try {
        out.intf = static_cast<uint32_t>(std::stoul(s.substr(0, eq)));
        out.lane = static_cast<uint32_t>(std::stoul(s.substr(eq + 1, colon - eq - 1)));
    } catch (const std::exception&) {
        return false;
    }
    if (colon != std::string::npos) out.netdev = s.substr(colon + 1);
    return true;
}

bool parse_tech(const std::string& s, pai_pon_tech_t* out) {
    static const struct {
        const char* name;
        pai_pon_tech_t tech;
    } names[] = {{"gpon", PAI_PON_TECH_GPON},
                 {"xgpon", PAI_PON_TECH_XGPON},
                 {"xgspon", PAI_PON_TECH_XGSPON},
                 {"ngpon2", PAI_PON_TECH_NGPON2},
                 {"50gpon", PAI_PON_TECH_50GPON}};
    for (const auto& n : names) {
        if (s == n.name) {
            *out = n.tech;
            return true;
        }
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    pai::openolt::Options opt;
    opt.pon_ports = 0;
    std::string listen = "0.0.0.0:9191";
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage(argv[0]);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--listen") {
            listen = value();
        } else if (arg == "--driver") {
            opt.driver = value();
        } else if (arg == "--config") {
            split_kv(value(), opt.config);
        } else if (arg == "--sai-library") {
            opt.sai.library = value();
        } else if (arg == "--sai-profile") {
            split_kv(value(), opt.sai.profile);
        } else if (arg == "--sai-nni" || arg == "--sai-pon") {
            pai::openolt::Options::SaiPort p;
            if (!parse_port(value(), p)) {
                usage(argv[0]);
                return 2;
            }
            (arg == "--sai-nni" ? opt.sai.nni : opt.sai.pon).push_back(p);
        } else if (arg == "--subscriber-traps") {
            const auto v = value();
            if (v != "pon" && v != "switch") {
                usage(argv[0]);
                return 2;
            }
            opt.subscriber_traps = v == "pon" ? pai::openolt::Options::SubscriberTraps::Pon
                                              : pai::openolt::Options::SubscriberTraps::Switch;
        } else if (arg == "--switch-multicast") {
            opt.switch_multicast = true;
        } else if (arg == "--pon-ports") {
            opt.pon_ports = static_cast<uint32_t>(std::stoul(value()));
        } else if (arg == "--nni-ports") {
            opt.nni_ports = static_cast<uint32_t>(std::stoul(value()));
        } else if (arg == "--tech") {
            if (!parse_tech(value(), &opt.tech)) {
                usage(argv[0]);
                return 2;
            }
        } else if (arg == "--device-id") {
            opt.device_id = value();
        } else if (arg == "--serial-number") {
            opt.serial_number = value();
        } else {
            usage(argv[0]);
            return arg == "--help" || arg == "-h" ? 0 : 2;
        }
    }

    std::string error;
    auto agent = pai::openolt::Agent::create(opt, &error);
    if (!agent) {
        std::fprintf(stderr, "pai-openolt-agent: %s\n", error.c_str());
        return 1;
    }
    grpc::ServerBuilder builder;
    builder.AddListeningPort(listen, grpc::InsecureServerCredentials());
    builder.RegisterService(agent.get());
    auto server = builder.BuildAndStart();
    if (!server) {
        std::fprintf(stderr, "pai-openolt-agent: cannot listen on %s\n", listen.c_str());
        return 1;
    }
    std::fprintf(stderr, "pai-openolt-agent: OpenOLT on %s, driver %s\n", listen.c_str(), opt.driver.c_str());

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    while (!g_stop) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    agent->stop();
    server->Shutdown();
    return 0;
}
