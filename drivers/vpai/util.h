// SPDX-License-Identifier: Apache-2.0
// Small helpers shared by the vpai translation units.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <pai/drv/pai_drv.h>

#include "codec.h"

namespace vpai {

inline const pai_attribute_t* find(std::uint32_t n, const pai_attribute_t* a, pai_attr_id_t id) {
    for (std::uint32_t i = 0; i < n; ++i)
        if (a[i].id == id) return &a[i];
    return nullptr;
}

inline void put_chars(pai_attribute_t& a, const std::string& s) {
    std::snprintf(a.value.chardata, PAI_CHARDATA_LEN, "%s", s.c_str());
}

inline Sn sn_of(const pai_serial_number_t& c) {
    Sn s{};
    std::memcpy(s.data(), c.vendor_id, 4);
    std::memcpy(s.data() + 4, c.vssn, 4);
    return s;
}

inline pai_serial_number_t sn_c(const Sn& s) {
    pai_serial_number_t c{};
    std::memcpy(c.vendor_id, s.data(), 4);
    std::memcpy(c.vssn, s.data() + 4, 4);
    return c;
}

struct IdRanges {
    std::uint16_t onu_min, onu_max, alloc_min, alloc_max, gem_min, gem_max;
};

inline IdRanges ranges_for(pai_pon_tech_t t) {
    if (t == PAI_PON_TECH_GPON) return {0, 253, 256, 4095, 256, 4094};  // G.984.3
    return {0, 1020, 1024, 16383, 1024, 65534};                         // G.987.3 / G.9807.1 / G.989.3
}

}  // namespace vpai
