// vpai upstream PHY model: FEC statistics and SD/SF detection.
#include <gtest/gtest.h>

#include "phy.h"

namespace {

using vpai::phy::Detector;
using vpai::phy::receive;

TEST(VpaiPhy, CleanLineCountsCodewordsOnly) {
    const auto pm = receive(PAI_PON_TECH_XGSPON, 248 * 8 * 1000.0, 0);
    EXPECT_DOUBLE_EQ(pm.codewords, 1000);
    EXPECT_EQ(pm.corrected_codewords, 0);
    EXPECT_EQ(pm.uncorrectable_codewords, 0);
    EXPECT_EQ(pm.detected_errors(), 0);
}

TEST(VpaiPhy, LowBerIsCorrected) {
    const double bits = 1e10;
    const auto pm = receive(PAI_PON_TECH_XGSPON, bits, 1e-7);
    EXPECT_NEAR(pm.detected_errors() / bits, 1e-7, 1e-9);
    EXPECT_GT(pm.corrected_codewords, 0);
    EXPECT_LT(pm.uncorrectable_codewords, 1e-6);
    EXPECT_LT(pm.residual_bits, 1e-6);
}

TEST(VpaiPhy, HighBerExceedsCorrection) {
    // RS(248,216) corrects 16 symbols; at 1e-2 the mean is ~19 per codeword.
    const auto pm = receive(PAI_PON_TECH_XGSPON, 1e7, 1e-2);
    EXPECT_GT(pm.uncorrectable_codewords, pm.codewords / 2);
    EXPECT_GT(pm.residual_bits, 0);
    EXPECT_GT(pm.hec_errors, 0);
    // G-PON's RS(255,239) corrects fewer symbols than XGS-PON's code.
    const auto g = receive(PAI_PON_TECH_GPON, 1e7, 2e-3);
    const auto x = receive(PAI_PON_TECH_XGSPON, 1e7, 2e-3);
    EXPECT_GT(g.uncorrectable_codewords / g.codewords, x.uncorrectable_codewords / x.codewords);
}

TEST(VpaiPhy, DetectorWaitsForEnoughBitsAndHasHysteresis) {
    Detector d;
    EXPECT_FALSE(d.add(1e5, 10, 5));  // 1e6 bits needed at 10^-5
    EXPECT_FALSE(d.raised);
    EXPECT_TRUE(d.add(1e6, 20, 5));
    EXPECT_TRUE(d.raised);
    EXPECT_FALSE(d.add(1e6, 5, 5));  // 5e-6: between the clear and raise levels
    EXPECT_TRUE(d.raised);
    EXPECT_TRUE(d.add(1e6, 0, 5));
    EXPECT_FALSE(d.raised);
}

}  // namespace
