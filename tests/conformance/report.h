#pragma once

#include <string>

namespace conformance {

// Identity of the driver under test, filled in by the first test that opens it.
struct DriverInfo {
    std::string driver;
    std::string vendor;
    std::string model;
    std::string version;
    std::string fixture;
};

DriverInfo& driver_info();

}  // namespace conformance
