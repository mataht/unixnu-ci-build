// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "VtWire.h"

namespace vtwire {

// The decoder list selects the implementation. AVFoundation separately queries
// HEVC profiles through dcap before opening a decompression session.
inline void hevcCapabilities(Writer &w, const Header &h, Plist &p) {
    // Main and Main 10, through level 5.0 (general_level_idc 150, UHD at 30 fps).
    const int profiles[] = {p.integer(1), p.integer(2)};
    const int names[] = {p.string("1"), p.string("2")};
    const int keys[] = {p.string("VTIsHardwareAccelerated"), p.string("VTMaxDecodeLevel"), p.string("VTMaxPlaybackLevel")};
    const int values[] = {p.boolean(true), p.integer(150), p.integer(150)};
    const int limits = p.dict(keys, values, 3);
    const int details[] = {limits, limits};
    const int fields[] = {p.string("VTSupportedProfiles"), p.string("VTPerProfileSupport")};
    const int data[] = {p.array(profiles, 2), p.dict(names, details, 2)};
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), 0);
    w.plist(cc(",dca"), p, p.dict(fields, data, 2));
}

} // namespace vtwire
