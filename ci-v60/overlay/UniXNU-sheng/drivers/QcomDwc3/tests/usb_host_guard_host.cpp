// Host ASan+UBSan test for DWC3 USB host-attachment tracking and UCSI SET_UOR(DFP) protection.
// Build: clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. usb_host_guard_host.cpp && ./a.out
#include "QcomUcsi.h"
#include <assert.h>
#include <stdio.h>
#include <vector>

namespace {

struct Ppm {
    uint32_t buffer = 48;
    uint32_t version = 0x0110;
    uint32_t cci = 0;
    uint32_t status = 0;
    uint32_t pending = 0;
    uint8_t msg_in[16] = {};
    std::vector<uint64_t> log;

    void write(uint64_t c) {
        log.push_back(c);
        const uint8_t cmd = (uint8_t)(c & 0xffu);
        memset(msg_in, 0, sizeof msg_in);
        if (cmd == 0x04) {
            cci = kUcsiCciAckComplete;
            if (c & (1ull << 16)) {
                pending = 0;
                status &= ~0xffffu;
            }
            cci |= pending;
            return;
        }
        if (cmd == 0x01) {
            cci = kUcsiCciResetComplete;
            pending = 0;
            return;
        }
        if (cmd == 0x05) {
            cci = kUcsiCciCommandComplete;
        } else if (cmd == 0x06) {
            cci = kUcsiCciCommandComplete;
            msg_in[4] = 1;
        } else if (cmd == 0x07) {
            cci = kUcsiCciCommandComplete;
            ucsi_put32(msg_in, 0x7u);
        } else if (cmd == 0x0d) {
            cci = kUcsiCciCommandComplete;
            msg_in[0] = 0x1u;
        } else if (cmd == 0x12) {
            cci = kUcsiCciCommandComplete;
            ucsi_put32(msg_in, status);
        } else if (c == kUcsiDataHost) {
            cci = kUcsiCciCommandComplete;
            status = (status & ~(7u << 29)) | ((uint32_t)kUcsiPartnerUfp << 29);
        }
        cci |= pending;
    }

    uint32_t notify(uint8_t *m) const {
        ucsi_put32(m, QCOM_UCSI_OWNER);
        ucsi_put32(m + 4, 2);
        ucsi_put32(m + 8, kUcsiOpNotify);
        return 12;
    }

    uint32_t readAnswer(uint8_t *m) const {
        memset(m, 0, 16 + buffer);
        ucsi_put32(m, QCOM_UCSI_OWNER);
        ucsi_put32(m + 4, 1);
        ucsi_put32(m + 8, kUcsiOpRead);
        ucsi_put32(m + 12 + kUcsiOffVersion, version);
        ucsi_put32(m + 12 + kUcsiOffCci, cci | pending);
        memcpy(m + 12 + kUcsiOffMessageIn, msg_in, sizeof msg_in);
        return 16 + buffer;
    }
};

// Harness mirroring QcomDwc3.cpp's qcom_dwc3_usb_host_attached() and UCSI wrappers.
struct Harness {
    QcomUcsi ucsi = {};
    QcomDwc3HostTracker tracker = {1u, 0u, 0u, 0u, 0u, 0u};
    bool haveRegs = true;
    uint32_t dcfg = 0;
    uint32_t dctl = 0;
    uint32_t dsts = kDwc3DstsDevCtrlHlt;
    uint32_t dalepena = 0;
    Ppm ppm;

    void run(uint32_t n, uint8_t *out) {
        uint8_t in[QCOM_UCSI_MAX_MESSAGE];
        for (unsigned guard = 0; n && guard < 300; ++guard) {
            if (ucsi_get32(out + 8) == kUcsiOpWrite) {
                const uint64_t c = ucsi_get32(out + 12 + kUcsiOffControl) |
                                   ((uint64_t)ucsi_get32(out + 12 + kUcsiOffControl + 4) << 32);
                ppm.write(c);
                uint8_t ack[16] = {};
                ucsi_put32(ack, QCOM_UCSI_OWNER);
                ucsi_put32(ack + 4, 1);
                ucsi_put32(ack + 8, kUcsiOpWrite);
                n = ucsi_receive(&ucsi, ack, 16, out);
            } else {
                const uint32_t m = ppm.readAnswer(in);
                n = ucsi_receive(&ucsi, in, m, out);
            }
            qcom_dwc3_host_tracker_sync_ucsi(&tracker, &ucsi);
        }
    }

    void startUcsi(uint32_t initialStatus) {
        ppm.status = initialStatus;
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        qcom_dwc3_host_tracker_reset_ucsi(&tracker);
        run(ucsi_start(&ucsi, out), out);
        assert(ucsi.state == kUcsiReady && ucsi.ready);
    }

    void ucsiConnectorChange(uint32_t newStatus) {
        ppm.status = newStatus;
        ppm.pending = 1u << 1;
        uint8_t in[12], out[QCOM_UCSI_MAX_MESSAGE];
        const uint32_t n = ucsi_receive(&ucsi, in, ppm.notify(in), out);
        qcom_dwc3_host_tracker_sync_ucsi(&tracker, &ucsi);
        run(n, out);
        assert(ucsi.state == kUcsiReady);
    }

    bool hostAttached() {
        return qcom_dwc3_host_tracker_attached(&tracker, &ucsi, haveRegs, dcfg, dctl, dsts, dalepena);
    }

    int dataHost() {
        ucsi_set_usb_host_attached(&ucsi, hostAttached() ? 1 : 0);
        return ucsi_data_host(&ucsi);
    }

    uint32_t requestDataHost(uint8_t *out) {
        ucsi_set_usb_host_attached(&ucsi, hostAttached() ? 1 : 0);
        return ucsi_request_data_host(&ucsi, out);
    }
};

constexpr uint32_t kPdDfpStatus =
    (1u << 19) | ((uint32_t)kUcsiPwrOpModePd << 16) | (1u << 21) | ((uint32_t)kUcsiPartnerDfp << 29);

}  // namespace

// Define the declared C symbol in this host test to exercise the exact prototype from QcomUcsi.h.
static Harness *gActiveHarness = nullptr;
extern "C" bool qcom_dwc3_usb_host_attached(void) {
    return gActiveHarness ? gActiveHarness->hostAttached() : false;
}

int main() {
    // 1. Register classifier unit checks: chargers/halted/disconnected/faulted vs enumerated hosts.
    {
        // All-1s MMIO fault must never falsely report host attached or disconnected.
        assert(!qcom_dwc3_regs_host_enumerated(0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu));
        assert(!qcom_dwc3_regs_disconnected(0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu));

        // Controller halted / RUN_STOP=0 / CSFTRST=1 -> disconnected, not enumerated.
        assert(qcom_dwc3_regs_disconnected(2u << 3, 0u, 0u, 0x3fu));
        assert(!qcom_dwc3_regs_host_enumerated(2u << 3, 0u, 0u, 0x3fu));
        assert(qcom_dwc3_regs_disconnected(2u << 3, kDwc3DctlRunStop | kDwc3DctlCsftRst, 0u, 0x3fu));
        assert(!qcom_dwc3_regs_host_enumerated(2u << 3, kDwc3DctlRunStop | kDwc3DctlCsftRst, 0u, 0x3fu));
        assert(qcom_dwc3_regs_disconnected(2u << 3, kDwc3DctlRunStop, kDwc3DstsDevCtrlHlt, 0x3fu));
        assert(!qcom_dwc3_regs_host_enumerated(2u << 3, kDwc3DctlRunStop, kDwc3DstsDevCtrlHlt, 0x3fu));

        // Wall charger on USB 2.0: RUN_STOP=1, DEVADDR=0, only EP0 enabled, ON/SUSPEND/EARLY_SUSPEND/DISCONNECTED.
        for (uint32_t link : {0u, 2u, 3u, 4u, 5u}) {
            assert(!qcom_dwc3_regs_host_enumerated(0u, kDwc3DctlRunStop, link << kDwc3DstsLinkShift, 0x3u));
        }
        // Wall charger / DP monitor on USB 3.0: Rx.Detect (5), SS.Disabled (4), SS.Inactive (6).
        for (uint32_t spd : {kDwc3DstsSpeedSs, kDwc3DstsSpeedSsp}) {
            for (uint32_t link : {4u, 5u, 6u}) {
                const uint32_t dsts = (link << kDwc3DstsLinkShift) | spd;
                assert(qcom_dwc3_regs_disconnected(0u, kDwc3DctlRunStop, dsts, 0x3u));
                assert(!qcom_dwc3_regs_host_enumerated(0u, kDwc3DctlRunStop, dsts, 0x3u));
            }
        }

        // MacBook USB 2.0 SET_ADDRESS (DEVADDR=2, only EP0 yet) -> enumerated.
        assert(qcom_dwc3_regs_host_enumerated(2u << 3, kDwc3DctlRunStop, 0u, 0x3u));
        // MacBook USB 2.0 SET_CONFIGURATION (non-EP0 bulk endpoints active in DALEPENA) -> enumerated.
        assert(qcom_dwc3_regs_host_enumerated(0u, kDwc3DctlRunStop, 0u, 0x3fu));
        // MacBook USB 2.0 suspended (L2/U3 link=3) or early-suspend (link=5) with DEVADDR!=0 -> still attached.
        assert(qcom_dwc3_regs_host_enumerated(2u << 3, kDwc3DctlRunStop, 3u << kDwc3DstsLinkShift, 0x3fu));
        assert(qcom_dwc3_regs_host_enumerated(2u << 3, kDwc3DctlRunStop, 5u << kDwc3DstsLinkShift, 0x3fu));
        // Stale DEVADDR with explicit DISCONNECTED link=4 -> NOT attached.
        assert(qcom_dwc3_regs_disconnected(2u << 3, kDwc3DctlRunStop, 4u << kDwc3DstsLinkShift, 0x3fu));
        assert(!qcom_dwc3_regs_host_enumerated(2u << 3, kDwc3DctlRunStop, 4u << kDwc3DstsLinkShift, 0x3fu));

        // MacBook USB 3.0 / 3.1 trained link (U0..U3) even before SET_ADDRESS -> attached.
        for (uint32_t spd : {kDwc3DstsSpeedSs, kDwc3DstsSpeedSsp}) {
            for (uint32_t link : {0u, 1u, 2u, 3u}) {
                assert(qcom_dwc3_regs_host_enumerated(0u, kDwc3DctlRunStop, (link << kDwc3DstsLinkShift) | spd, 0x3u));
            }
        }
    }

    // 2. MacBook PD + USB 2.0 enumeration blocks SET_UOR(DFP) and returns -16 (-EBUSY) from data_host.
    {
        Harness h;
        gActiveHarness = &h;
        qcom_dwc3_host_tracker_init(&h.tracker);
        assert(!qcom_dwc3_usb_host_attached());

        // Enter device role and power on (boot plugged into MacBook).
        qcom_dwc3_host_tracker_set_role(&h.tracker, true);
        qcom_dwc3_host_tracker_set_power(&h.tracker, true);
        qcom_dwc3_host_tracker_controller_reset(&h.tracker);
        h.dctl = kDwc3DctlRunStop;
        h.dsts = 0u;
        h.dcfg = 0u;
        h.dalepena = 0x3u;
        assert(!qcom_dwc3_usb_host_attached());

        // MacBook enumerates: SET_ADDRESS(2) + SET_CONFIGURATION(1).
        h.dcfg = 2u << kDwc3DcfgDevAddrShift;
        h.dalepena = 0x3fu;
        assert(qcom_dwc3_host_tracker_observe_regs(&h.tracker, h.dcfg, h.dctl, h.dsts, h.dalepena));
        assert(qcom_dwc3_usb_host_attached());

        // UCSI initializes after boot while MacBook is already attached.
        h.startUcsi(kPdDfpStatus);
        assert(qcom_dwc3_usb_host_attached());

        // MiPPS ChargeHostRole queries data_host and attempts SET_UOR(DFP): MUST refuse cleanly.
        const size_t cmdsBefore = h.ppm.log.size();
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        assert(h.dataHost() == -16);
        assert(h.requestDataHost(out) == 0u);
        assert(h.ucsi.state == kUcsiReady);
        assert(h.ucsi.data_host_requested == 0);
        assert(h.ucsi.data_host_error == 0);
        assert(h.ppm.log.size() == cmdsBefore);

        // Even during a transient MacBook USB bus reset (DEVADDR/DALEPENA briefly cleared while link=RESET/ON),
        // the session latch preserves protection and still refuses SET_UOR(DFP).
        h.dcfg = 0u;
        h.dalepena = 0x3u;
        h.dsts = 14u << kDwc3DstsLinkShift;
        assert(qcom_dwc3_usb_host_attached());
        assert(h.dataHost() == -16);
        assert(h.requestDataHost(out) == 0u);

        // MacBook completes re-enumeration and later suspends USB port (L2): still protected.
        h.dcfg = 1u << kDwc3DcfgDevAddrShift;
        h.dalepena = 0x3fu;
        h.dsts = 3u << kDwc3DstsLinkShift;
        assert(qcom_dwc3_usb_host_attached());
        assert(h.dataHost() == -16);
        assert(h.requestDataHost(out) == 0u);

        // Unplug MacBook: UCSI reports disconnected -> immediately clears attachment.
        h.ucsiConnectorChange(0u);
        assert(!qcom_dwc3_usb_host_attached());
        assert(h.dataHost() == -107);

        // Role exit + XDCI_POWER_OFF runs.
        qcom_dwc3_host_tracker_set_role(&h.tracker, false);
        qcom_dwc3_host_tracker_set_power(&h.tracker, false);
        h.dctl = 0u;
        h.dsts = kDwc3DstsDevCtrlHlt;
        h.dcfg = 0u;
        h.dalepena = 0u;
        assert(!qcom_dwc3_usb_host_attached());

        // Plug Xiaomi MiPPS wall charger (PD, partner=DFP, usb=1, but NO USB host enumeration).
        h.ucsiConnectorChange((1u << 14) | kPdDfpStatus);
        qcom_dwc3_host_tracker_set_role(&h.tracker, true);
        qcom_dwc3_host_tracker_set_power(&h.tracker, true);
        qcom_dwc3_host_tracker_controller_reset(&h.tracker);
        h.dctl = kDwc3DctlRunStop;
        h.dsts = 3u << kDwc3DstsLinkShift;  // idle wall charger enters L2 suspend
        h.dcfg = 0u;
        h.dalepena = 0x3u;
        assert(!qcom_dwc3_usb_host_attached());
        assert(h.dataHost() == 0);

        // SET_UOR(DFP) MUST now be allowed and succeed for MiPPS fast charging!
        const uint32_t n = h.requestDataHost(out);
        assert(n > 0u && h.ucsi.state == kUcsiSetDataHost);
        h.run(n, out);
        assert(h.ucsi.state == kUcsiReady);
        assert(h.ucsi.partner == kUcsiPartnerUfp);
        assert(h.dataHost() == 1);
        assert(!qcom_dwc3_usb_host_attached());
        gActiveHarness = nullptr;
    }

    // 3. Sleep quiesce (XDCI_POWER_OFF), controller reset, role exit to host, and VBUS drop clear state.
    {
        Harness h;
        gActiveHarness = &h;
        qcom_dwc3_host_tracker_init(&h.tracker);
        qcom_dwc3_host_tracker_set_role(&h.tracker, true);
        qcom_dwc3_host_tracker_set_power(&h.tracker, true);
        h.dctl = kDwc3DctlRunStop;
        h.dsts = 0u;
        h.dcfg = 3u << kDwc3DcfgDevAddrShift;
        h.dalepena = 0x3fu;
        assert(qcom_dwc3_usb_host_attached());

        // Sleep quiesce via XDCI_POWER_OFF clears attached state even if registers are unreadable.
        qcom_dwc3_host_tracker_set_power(&h.tracker, false);
        h.haveRegs = false;
        assert(!qcom_dwc3_usb_host_attached());

        // Wake back into device mode without host re-enumeration -> remains false until host enumerates.
        qcom_dwc3_host_tracker_set_power(&h.tracker, true);
        h.haveRegs = true;
        h.dcfg = 0u;
        h.dalepena = 0x3u;
        assert(!qcom_dwc3_usb_host_attached());

        // Re-enumerate, then verify VBUS drop (without UCSI initialized) clears state immediately.
        h.dcfg = 4u << kDwc3DcfgDevAddrShift;
        assert(qcom_dwc3_usb_host_attached());
        qcom_dwc3_host_tracker_set_vbus(&h.tracker, 0, &h.ucsi);
        assert(!qcom_dwc3_usb_host_attached());

        // Re-attach VBUS + enumerate, then verify UCSI active shields against transient VBUS=0 glitch.
        qcom_dwc3_host_tracker_set_vbus(&h.tracker, 1, &h.ucsi);
        h.startUcsi(kPdDfpStatus);
        assert(qcom_dwc3_usb_host_attached());
        qcom_dwc3_host_tracker_set_vbus(&h.tracker, 0, &h.ucsi);
        assert(qcom_dwc3_usb_host_attached());
        qcom_dwc3_host_tracker_set_vbus(&h.tracker, 1, &h.ucsi);

        // Switching away from device role (e.g., to kRoleHost on dual-role sheng) clears state.
        qcom_dwc3_host_tracker_set_role(&h.tracker, false);
        assert(!qcom_dwc3_usb_host_attached());

        // Re-enter device role + enumerate, then controller reset clears latch when DEVADDR resets to 0.
        qcom_dwc3_host_tracker_set_role(&h.tracker, true);
        qcom_dwc3_host_tracker_set_power(&h.tracker, true);
        h.dcfg = 5u << kDwc3DcfgDevAddrShift;
        assert(qcom_dwc3_usb_host_attached());
        qcom_dwc3_host_tracker_controller_reset(&h.tracker);
        h.dcfg = 0u;
        h.dalepena = 0x3u;
        assert(!qcom_dwc3_usb_host_attached());
        gActiveHarness = nullptr;
    }

    // 4. USB-C wall charger or PD-source DP monitor (no USB host, even with USB=0 / DWC3 unstarted) allows SET_UOR(DFP).
    {
        Harness h;
        gActiveHarness = &h;
        qcom_dwc3_host_tracker_init(&h.tracker);
        h.haveRegs = false;
        h.startUcsi(kPdDfpStatus);
        assert(!qcom_dwc3_usb_host_attached());
        assert(h.dataHost() == 0);
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        const uint32_t n = h.requestDataHost(out);
        assert(n > 0u);
        h.run(n, out);
        assert(h.ucsi.state == kUcsiReady && h.ucsi.partner == kUcsiPartnerUfp && h.dataHost() == 1);
        gActiveHarness = nullptr;
    }

    // 5. Connection generation bump clears latched host even on rapid swap without intermediate disconnect.
    {
        Harness h;
        gActiveHarness = &h;
        qcom_dwc3_host_tracker_init(&h.tracker);
        qcom_dwc3_host_tracker_set_role(&h.tracker, true);
        qcom_dwc3_host_tracker_set_power(&h.tracker, true);
        h.startUcsi(kPdDfpStatus);
        h.dctl = kDwc3DctlRunStop;
        h.dsts = 0u;
        h.dcfg = 6u << kDwc3DcfgDevAddrShift;
        h.dalepena = 0x3fu;
        assert(qcom_dwc3_usb_host_attached());

        // Rapid swap: connect_change bit 14 bumps connection_generation, hardware resets to unaddressed charger.
        h.dcfg = 0u;
        h.dalepena = 0x3u;
        h.ucsiConnectorChange((1u << 14) | kPdDfpStatus);
        assert(!qcom_dwc3_usb_host_attached());
        assert(h.dataHost() == 0);
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        const uint32_t n = h.requestDataHost(out);
        assert(n > 0u);
        h.run(n, out);
        assert(h.ucsi.partner == kUcsiPartnerUfp && h.dataHost() == 1);
        gActiveHarness = nullptr;
    }

    puts("PASS QcomDwc3 USB host guard tests");
    return 0;
}
