// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of GpuPowerProbe.cpp A740_RB_CMP_DBG_ECO_CNTL RMW clearing BIT(19) (RB_UBWC_FLAG_HINT)
// while asserting BIT(11), matching TPL1_DBG_ECO_CNTL1 (TP_UBWC_FLAG_HINT = 0) and DPU9 SSPP UBWC 4.0.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

static constexpr uint32_t encodeRbCmpDbgEcoCntl(uint32_t bootVal) {
    return (bootVal & ~(1u << 19)) | (1u << 11);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    std::ifstream ifs(argv[1], std::ios::binary);
    assert(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string src = oss.str();

    const std::string want = "gpuWr(A740_RB_CMP_DBG_ECO_CNTL, (gpuRd(A740_RB_CMP_DBG_ECO_CNTL) & ~(1u << 19)) | (1u << 11));";
    const std::string old  = "gpuWr(A740_RB_CMP_DBG_ECO_CNTL, gpuRd(A740_RB_CMP_DBG_ECO_CNTL) | (1u << 11));";
    assert(src.find(want) != std::string::npos);
    assert(src.find(old) == std::string::npos);

    for (uint32_t boot : {0x00000000u, 0x00080000u, 0x00080800u, 0x000805a5u, 0xffffffffu}) {
        const uint32_t out = encodeRbCmpDbgEcoCntl(boot);
        assert((out & (1u << 19)) == 0u);
        assert((out & (1u << 11)) == (1u << 11));
        assert((out & ~((1u << 19) | (1u << 11))) == (boot & ~((1u << 19) | (1u << 11))));
    }
    std::puts("PASS: GpuPowerProbe A740_RB_CMP_DBG_ECO_CNTL clears BIT(19) RB_UBWC_FLAG_HINT & sets BIT(11)");
    return 0;
}
