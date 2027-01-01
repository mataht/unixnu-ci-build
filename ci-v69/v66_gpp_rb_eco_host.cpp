// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of GpuPowerProbe.cpp A740_RB_CMP_DBG_ECO_CNTL RMW (Cure K66-1):
// Preserves bootloader RB_UBWC_FLAG_HINT (BIT 19 = 0x00080000) while asserting BIT(11) (0x00000800),
// curing 1x UBWC_4 flag-plane interpretation glitches across WindowServer & Metal clients.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

static constexpr uint32_t encodeRbCmpDbgEcoCntl(uint32_t bootVal) {
    return bootVal | (1u << 11);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    std::ifstream ifs(argv[1], std::ios::binary);
    assert(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string src = oss.str();

    const std::string want = "gpuWr(A740_RB_CMP_DBG_ECO_CNTL, gpuRd(A740_RB_CMP_DBG_ECO_CNTL) | (1u << 11));";
    assert(src.find(want) != std::string::npos);
    assert(src.find("1u << 19") == std::string::npos);
    assert(src.find("~(1u << 19)") == std::string::npos);

    for (uint32_t boot : {0x00080000u, 0x02080000u, 0x000805a5u, 0xffffffffu}) {
        const uint32_t out = encodeRbCmpDbgEcoCntl(boot);
        assert((out & (1u << 19)) == (1u << 19));
        assert((out & (1u << 11)) == (1u << 11));
        assert((out & ~(1u << 11)) == (boot & ~(1u << 11)));
    }
    assert(encodeRbCmpDbgEcoCntl(0x00000000u) == 0x00000800u);
    std::puts("PASS: K66-1 GpuPowerProbe A740_RB_CMP_DBG_ECO_CNTL preserves BIT(19) and sets BIT(11)");
    return 0;
}
