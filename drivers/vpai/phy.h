// Upstream physical layer of the virtual chip: FEC decoding statistics for a
// given bit error rate, and SD/SF detection. The simulator carries no line
// errors, so impairments are set per ONU through VPAI_OLT_ATTR_IMPAIR.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include <pai/drv/pai_drv.h>

namespace vpai::phy {

// Upstream FEC code: n symbols per codeword, t correctable, symbol size in
// bits (8 for Reed-Solomon, 1 for the G.9804 LDPC code).
struct Fec {
    double n;
    double t;
    double symbol_bits;
};
Fec upstream_fec(pai_pon_tech_t tech);

// Expected counts; the driver's counters are the integer part.
struct Pm {
    double bits = 0;
    double codewords = 0;
    double corrected_codewords = 0;
    double uncorrectable_codewords = 0;
    double corrected_symbols = 0;
    double residual_bits = 0;  // left after FEC: what BIP-8 sees
    double hec_errors = 0;

    Pm& operator+=(const Pm& o);
    // Bit errors the decoder saw (corrected or not), for BER estimation.
    double detected_errors() const;
};

// Decoding `bits` of upstream received at bit error rate `ber`.
Pm receive(pai_pon_tech_t tech, double bits, double ber);

// BER measured over windows long enough to see ~10 errors at the threshold
// 10^-exponent. Raised at or above the threshold, cleared below a tenth of it
// (G.984.3 SDi / SFi).
struct Detector {
    double bits = 0;
    double errors = 0;
    bool raised = false;

    // Returns true when `raised` changed.
    bool add(double bits, double errors, std::uint32_t exponent);
};

}  // namespace vpai::phy
