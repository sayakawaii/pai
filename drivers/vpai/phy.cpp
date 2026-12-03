// SPDX-License-Identifier: Apache-2.0
#include "phy.h"

#include <algorithm>
#include <cmath>

namespace vpai::phy {

Fec upstream_fec(pai_pon_tech_t tech) {
    switch (tech) {
    case PAI_PON_TECH_GPON: return {255, 8, 8};      // RS(255,239), G.984.3
    case PAI_PON_TECH_XGPON: return {248, 8, 8};     // RS(248,232), G.987.3
    case PAI_PON_TECH_50GPON: return {17280, 170, 1};  // LDPC(17280,14592), G.9804.2
    default: return {248, 16, 8};                    // RS(248,216), G.9807.1 / G.989.3
    }
}

Pm& Pm::operator+=(const Pm& o) {
    bits += o.bits;
    codewords += o.codewords;
    corrected_codewords += o.corrected_codewords;
    uncorrectable_codewords += o.uncorrectable_codewords;
    corrected_symbols += o.corrected_symbols;
    residual_bits += o.residual_bits;
    hec_errors += o.hec_errors;
    return *this;
}

double Pm::detected_errors() const { return corrected_symbols + residual_bits; }

Pm receive(pai_pon_tech_t tech, double bits, double ber) {
    Pm pm;
    pm.bits = bits;
    const Fec f = upstream_fec(tech);
    pm.codewords = bits / (f.n * f.symbol_bits);
    ber = std::clamp(ber, 0.0, 0.5);
    if (ber == 0) return pm;
    // Symbol errors per codeword are Poisson with mean lambda.
    const double ps = 1 - std::pow(1 - ber, f.symbol_bits);
    const double lambda = f.n * ps;
    double term = std::exp(-lambda), p0 = term, cdf = 0, mean_correctable = 0;
    for (int k = 0; k <= static_cast<int>(f.t); ++k) {
        cdf += term;
        mean_correctable += k * term;
        term *= lambda / (k + 1);
    }
    cdf = std::min(cdf, 1.0);
    pm.uncorrectable_codewords = pm.codewords * (1 - cdf);
    pm.corrected_codewords = pm.codewords * std::max(cdf - p0, 0.0);
    pm.corrected_symbols = pm.codewords * mean_correctable;
    pm.residual_bits = pm.codewords * std::max(lambda - mean_correctable, 0.0);
    // Share of residual errors that land in a frame header (5-octet GEM or
    // 8-octet XGEM header ahead of a 1518-octet frame).
    const double header = tech == PAI_PON_TECH_GPON ? 5.0 : 8.0;
    pm.hec_errors = pm.residual_bits * header / (header + 1518);
    return pm;
}

bool Detector::add(double b, double e, std::uint32_t exponent) {
    bits += b;
    errors += e;
    const double threshold = std::pow(10.0, -static_cast<double>(exponent));
    if (bits < 10 / threshold) return false;
    const double ber = errors / bits;
    bits = errors = 0;
    const bool was = raised;
    if (ber >= threshold) raised = true;
    else if (ber < threshold / 10) raised = false;
    return raised != was;
}

}  // namespace vpai::phy
