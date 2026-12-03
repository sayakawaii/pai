// Smallest PAI application: open a driver and print the OLT's identity.
//   pai-example-app <driver name or path> [key=value ...]
#include <coroutine>
#include <expected>

#include <cstdio>
#include <string>
#include <variant>

#include <pai/drv/pai_drv.h>

import pai;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <driver> [key=value ...]\n", argv[0]);
        return 2;
    }
    pai::Config cfg;
    for (int i = 2; i < argc; ++i) {
        std::string kv = argv[i];
        auto eq = kv.find('=');
        if (eq != std::string::npos) cfg.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    auto ctx = pai::Context::open(argv[1], cfg);
    if (!ctx) {
        std::fprintf(stderr, "%s\n", ctx.error().describe().c_str());
        return 1;
    }
    for (auto [id, name] : {std::pair{PAI_OLT_ATTR_VENDOR, "vendor"}, std::pair{PAI_OLT_ATTR_MODEL, "model"},
                            std::pair{PAI_OLT_ATTR_DRIVER_VERSION, "driver_version"}}) {
        auto v = (*ctx)->olt_attr(id);
        std::printf("%s: %s\n", name, v ? pai::format_value(*v).c_str() : v.error().describe().c_str());
    }
    return 0;
}
