// SPDX-License-Identifier: MIT
// Compile-time & nm-symbol audit TU proving 0 _GLOBAL__sub_I_* and 0 __cxa_atexit
// across le_codec.hpp, NativeMetalPsoCache.hpp, and NativeMetalBinaryArchive.hpp!
#include "air_to_nir/le_codec.hpp"
#include "NativeMetalPsoCache.hpp"
#include "NativeMetalBinaryArchive.hpp"

extern "C" uint32_t nm_v63_header_ctor_probe(const uint8_t *p, size_t n) {
    nm::le::Reader r{p, n, 0u};
    uint32_t v = 0u;
    (void)r.get_u32(v);
    return v ^ nm::pso_cache::kFormatVersion ^ kNmbaFormatVersion;
}
