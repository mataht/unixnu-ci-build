// Host test of QcomUcsi.h aligned 1:1 with SharkyWoA/QcomAudio qcom_battmgr_mipps.c.
// Build: clang++ -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined -I.. ucsi_host.cpp && ./a.out
#include "QcomUcsi.h"
#include <assert.h>
#include <stdio.h>
#include <vector>

struct Ppm {
    uint32_t buffer = 48;
    uint32_t version = 0x0110;
    uint16_t features = 0;
    uint8_t num_connectors = 1;
    uint32_t cci = 0;
    uint32_t status = 0;
    uint32_t conn_cap = 0x00000007u;
    uint64_t last = 0;
    uint64_t ntfy_enabled = 0;
    std::vector<uint64_t> log;
    bool enabled = false;
    bool rejectRole = false;
    bool busyOnce = false;
    bool strictAckViolation = false;
    bool ccPending = false;
    bool altNotSupported = false;
    bool camNotSupported = false;
    uint16_t alt_svid = 0xff01u;
    uint8_t cam_mask = 0x01u;
    uint16_t err_status = 0x0010u;
    uint32_t pending = 0;
    uint32_t post_ack_status = 0;
    bool has_post_ack_status = false;
    uint8_t msg_in[16] = {};

    void write(uint64_t c) {
        last = c;
        log.push_back(c);
        const uint8_t cmd = (uint8_t)(c & 0xffu);
        if (cmd == 0x04) {
            // Strict UCSI 6.5.4: ACK_CC (bit 17) and ACK_CI (bit 16) MUST NOT both be set.
            if ((c & (1ull << 16)) && (c & (1ull << 17))) strictAckViolation = true;
            cci = kUcsiCciAckComplete;
            if (c & (1ull << 17)) ccPending = false;
            if (c & (1ull << 16)) {
                pending = 0;
                status &= ~0xffffu;
                if (has_post_ack_status) {
                    status = post_ack_status;
                    has_post_ack_status = false;
                }
            }
            cci |= pending;
            return;
        }
        if (cmd == 0x01) {
            cci = kUcsiCciResetComplete;
            pending = 0;
            ccPending = false;
            memset(msg_in, 0, sizeof msg_in);
            return;
        }
        if (cmd == 0x02) {
            cci = kUcsiCciCancelComplete;
            ccPending = true;
            busyOnce = false;
            return;
        }
        if (busyOnce && cmd != 0x05) {
            busyOnce = false;
            cci = kUcsiCciBusy;
            return;
        }
        memset(msg_in, 0, sizeof msg_in);
        if (cmd == 0x05) {
            cci = kUcsiCciCommandComplete;
            ntfy_enabled = c & ~0xffffull;
            enabled = (c != kUcsiClearReset);
            ccPending = (c != kUcsiClearReset);
        } else if (cmd == 0x06) {
            cci = kUcsiCciCommandComplete;
            msg_in[4] = num_connectors;
            msg_in[5] = (uint8_t)(features & 0xffu);
            msg_in[6] = (uint8_t)((features >> 8) & 0xffu);
            ccPending = true;
        } else if (cmd == 0x07) {
            cci = kUcsiCciCommandComplete;
            ucsi_put32(msg_in, conn_cap);
            ccPending = true;
        } else if (cmd == 0x0c) {
            cci = altNotSupported ? (kUcsiCciNotSupported | kUcsiCciCommandComplete) : kUcsiCciCommandComplete;
            if (!altNotSupported) {
                msg_in[0] = (uint8_t)(alt_svid & 0xffu);
                msg_in[1] = (uint8_t)(alt_svid >> 8);
            }
            ccPending = true;
        } else if (cmd == 0x0d) {
            cci = camNotSupported ? (kUcsiCciNotSupported | kUcsiCciCommandComplete) : kUcsiCciCommandComplete;
            if (!camNotSupported) msg_in[0] = cam_mask;
            ccPending = true;
        } else if (cmd == 0x12) {
            cci = kUcsiCciCommandComplete;
            ucsi_put32(msg_in, status);
            ccPending = true;
        } else if (cmd == 0x13) {
            cci = kUcsiCciCommandComplete;
            msg_in[0] = (uint8_t)(err_status & 0xffu);
            msg_in[1] = (uint8_t)(err_status >> 8);
            ccPending = true;
        } else if (c == kUcsiDataHost) {
            cci = rejectRole ? kUcsiCciError : kUcsiCciCommandComplete;
            if (!rejectRole) status = (status & ~(7u << 29)) | ((uint32_t)kUcsiPartnerUfp << 29);
            ccPending = true;
        }
        cci |= pending;
    }

    uint32_t notify(uint8_t *m) const {
        ucsi_put32(m, QCOM_UCSI_OWNER);
        ucsi_put32(m + 4, 2);
        ucsi_put32(m + 8, kUcsiOpNotify);
        return 12;
    }

    uint32_t readAnswer(uint8_t *m) {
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

static void run(QcomUcsi &u, Ppm &p, uint32_t n, uint8_t *out) {
    uint8_t in[QCOM_UCSI_MAX_MESSAGE];
    for (unsigned guard = 0; n && guard < 300; ++guard) {
        if (ucsi_get32(out + 8) == kUcsiOpWrite) {
            uint64_t c = ucsi_get32(out + 12 + kUcsiOffControl) |
                         ((uint64_t)ucsi_get32(out + 12 + kUcsiOffControl + 4) << 32);
            assert(n == 16 + p.buffer);
            p.write(c);
            uint8_t ack[16] = {};
            ucsi_put32(ack, QCOM_UCSI_OWNER);
            ucsi_put32(ack + 4, 1);
            ucsi_put32(ack + 8, kUcsiOpWrite);
            n = ucsi_receive(&u, ack, 16, out);
        } else {
            uint32_t m = p.readAnswer(in);
            n = ucsi_receive(&u, in, m, out);
        }
    }
    assert(!p.strictAckViolation);
}

int main() {
    // 1. Full SharkyWoA init sequence for v1.1 (48B, features=0) and v2.0 (528B, features!=0).
    for (uint32_t buffer : {48u, (uint32_t)QCOM_UCSI_V2_BUFFER})
    for (uint32_t latched : {0u, (uint32_t)kUcsiCciResetComplete}) {
        Ppm p;
        p.buffer = buffer;
        p.version = (buffer == 48u) ? 0x0110u : 0x0200u;
        p.features = (buffer == 48u) ? 0u : (kUcsiCapAltModeDetails | kUcsiCapPdoDetails | kUcsiCapExtSupplyNtfy | kUcsiCapPdReset | kUcsiCapGetAttentionVdo);
        p.num_connectors = (buffer == 48u) ? 1 : 2;
        p.cci = latched;
        p.status = (1u << 19) | (1u << 21) | (3u << 16) | ((uint32_t)kUcsiPartnerDfp << 29);

        QcomUcsi u;
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);

        assert(u.state == kUcsiReady && u.ready);
        assert(u.status_valid && u.connected && u.usb && u.partner == kUcsiPartnerDfp);
        assert(u.power_op_mode == kUcsiPwrOpModePd && u.power_dir == 0);
        assert(u.version == p.version && p.enabled);
        assert(u.num_connectors == p.num_connectors);
        assert(u.last_conn_cap == 0x00000007u);

        // Exact SharkyWoA init command ordering.
        size_t i = 0;
        if (latched) assert(p.log[i++] == kUcsiClearReset);
        assert(p.log[i++] == kUcsiReset);
        assert(p.log[i++] == kUcsiCmdEnableMin);
        assert(p.log[i++] == kUcsiAckCommand);
        assert(p.log[i++] == kUcsiGetCapability);
        assert(p.log[i++] == kUcsiAckCommand);
        for (uint8_t c = 1; c <= p.num_connectors; ++c) {
            assert(p.log[i++] == (kUcsiCmdGetConnCap | ((uint64_t)c << 16)));
            assert(p.log[i++] == kUcsiAckCommand);
            if (p.features & kUcsiCapAltModeDetails) {
                assert(p.log[i++] == (kUcsiCmdGetAltModes | ((uint64_t)c << 24)));
                assert(p.log[i++] == kUcsiAckCommand);
            }
            assert(p.log[i++] == (0x12ull | ((uint64_t)c << 16)));
            assert(p.log[i++] == kUcsiAckCommand);
        }
        assert(u.init_alt_svid == ((p.features & kUcsiCapAltModeDetails) ? 0xff01u : 0u));
        const uint64_t expect_ntfy = (buffer == 48u)
            ? 0xdbe70000ull
            : (0xdbe70000ull | (1ull << 32) | (1ull << 19));
        assert(p.ntfy_enabled == expect_ntfy);
        assert(p.log[i++] == (0x05ull | expect_ntfy));
        assert(p.log[i++] == kUcsiAckCommand);
        assert(i == p.log.size());

        // Idle async IND with nothing changed writes nothing.
        uint8_t ind[12];
        ucsi_put32(ind, QCOM_UCSI_OWNER);
        ucsi_put32(ind + 4, 2);
        ucsi_put32(ind + 8, kUcsiOpNotify);
        const size_t cmds = p.log.size();
        run(u, p, ucsi_receive(&u, ind, 12, out), out);
        assert(u.state == kUcsiReady && p.log.size() == cmds && u.changes == 0);

        // Async IND with stale COMMAND_COMPLETE must ACK_CC cleanly.
        p.cci = kUcsiCciCommandComplete;
        run(u, p, ucsi_receive(&u, ind, 12, out), out);
        assert(u.state == kUcsiReady && p.log.back() == kUcsiAckCommand);
        p.cci = 0;

        // Connector change (disconnect): GET_CONNECTOR_STATUS -> ACK_CC -> GET_CAM_SUPPORTED -> ACK_CC -> ACK_CI -> post-ACK GET_CONNECTOR_STATUS -> ACK_CC.
        p.status = 0;
        p.pending = 1u << 1;
        run(u, p, ucsi_receive(&u, ind, 12, out), out);
        assert(u.state == kUcsiReady && !u.connected && u.changes == 1 && p.pending == 0 && u.cam_supported == 0x01u);
        assert(p.log[p.log.size() - 6] == kUcsiAckCommand);
        assert(p.log[p.log.size() - 5] == (kUcsiCmdGetCamSup | (1ull << 16)));
        assert(p.log[p.log.size() - 4] == kUcsiAckCommand);
        assert(p.log[p.log.size() - 3] == kUcsiAckChange);
        assert(p.log[p.log.size() - 2] == (0x12ull | (1ull << 16)));
        assert(p.log[p.log.size() - 1] == kUcsiAckCommand);
    }

    // 2. BUSY during GET_CAPABILITY triggers UCSI 6.5.2 CANCEL -> ACK_CC -> failure cleanly.
    {
        Ppm p;
        p.buffer = 48;
        p.busyOnce = true;
        QcomUcsi u;
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        assert(u.state == kUcsiFailed && u.errors >= 1);
        bool sawCancel = false;
        for (uint64_t c : p.log) if (c == kUcsiCancel) sawCancel = true;
        assert(sawCancel);
    }

    // 3. version == 0 fails cleanly without issuing PPM_RESET.
    {
        Ppm p;
        p.buffer = 48;
        p.version = 0;
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        ucsi_start(&u, out);
        uint32_t n = ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(n == 0 && u.state == kUcsiFailed && p.log.empty());
    }

    // 4. Polling timeout transitions cleanly to kUcsiFailed.
    {
        Ppm p;
        p.buffer = 48;
        p.cci = 0;
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        ucsi_start(&u, out);
        uint32_t n = ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(n && u.state == kUcsiResetting);
        ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(u.polling);
        for (unsigned i = 0; i < kUcsiPollsPerCommand + 2 && u.state != kUcsiFailed; ++i) {
            u.polling = 1;
            ucsi_tick(&u, out);
        }
        assert(u.state == kUcsiFailed && !u.polling);
    }

    // 5. SET_UOR(DFP) success and rejection paths.
    for (int reject : {0, 1}) {
        Ppm p;
        p.buffer = 48;
        p.rejectRole = (reject != 0);
        p.status = (1u << 19) | (3u << 16) | (1u << 21) | ((uint32_t)kUcsiPartnerDfp << 29);
        QcomUcsi u;
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        assert(u.state == kUcsiReady && ucsi_data_host(&u) == 0);
        uint32_t n = ucsi_request_data_host(&u, out);
        assert(n > 0);
        run(u, p, n, out);
        assert(u.state == kUcsiReady);
        assert(ucsi_data_host(&u) == (reject ? -95 : 1));
        if (reject) assert(u.last_err_status == 0x0010u);
        assert(ucsi_request_data_host(&u, out) == 0);
    }

    // 6. Supported notification mask matches SharkyWoA bm_ucsi_supported_ntfy() bit-for-bit.
    assert(ucsi_supported_ntfy(0x0110u, 0x0000u) == 0xdbe70000ull);
    assert(ucsi_supported_ntfy(0x0120u, kUcsiCapAltModeDetails) == (0xdbe70000ull & ~((1ull << 22) | (1ull << 21) | (1ull << 17) | (1ull << 23))));
    assert(ucsi_supported_ntfy(0x0200u, kUcsiCapAltModeDetails | kUcsiCapPdoDetails | kUcsiCapExtSupplyNtfy | kUcsiCapPdReset |
                                        kUcsiCapGetAttentionVdo | kUcsiCapFwUpdateReq | kUcsiCapSecurityReq | kUcsiCapSetRetimerMode)
           == (0xdbe70000ull | (1ull << 32) | (1ull << 19) | (1ull << 20) | (1ull << 26) | (1ull << 29)));

    // 7a. Transient CCI_BUSY during SET_UOR(DFP) polls through grace window and completes without CANCEL.
    {
        Ppm p;
        p.buffer = 48;
        p.status = (1u << 19) | (3u << 16) | (1u << 21) | ((uint32_t)kUcsiPartnerDfp << 29);
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        assert(u.state == kUcsiReady && u.errors == 0);
        uint32_t n = ucsi_request_data_host(&u, out);
        assert(n > 0 && u.state == kUcsiSetDataHost);
        // Simulate transient CCI_BUSY for 5 polls during DR_SWAP
        p.cci = kUcsiCciBusy;
        for (int i = 0; i < 5; ++i) {
            n = ucsi_receive(&u, in, p.readAnswer(in), out);
            assert(n == 0 && u.state == kUcsiSetDataHost && u.polling == 1);
            n = ucsi_tick(&u, out);
            assert(n > 0 && u.state == kUcsiSetDataHost);
        }
        assert(u.errors == 0);
        // Now DR_SWAP completes with Partner=UFP
        p.status = (1u << 19) | (3u << 16) | (1u << 21) | ((uint32_t)kUcsiPartnerUfp << 29);
        p.cci = kUcsiCciCommandComplete;
        n = ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(n > 0 && u.state == kUcsiAckDataHost);
        run(u, p, n, out);
        assert(u.state == kUcsiReady && u.errors == 0 && u.partner == kUcsiPartnerUfp);
    }

    // 7b. Transient CCI_BUSY during GET_CONNECTOR_STATUS polls through grace window without CANCEL or error.
    {
        Ppm p;
        p.buffer = 48;
        p.status = (1u << 19) | (3u << 16) | ((uint32_t)kUcsiPartnerDfp << 29);
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        assert(u.state == kUcsiReady && u.errors == 0);
        p.cci = 1u << 1;
        uint32_t n = ucsi_receive(&u, in, p.notify(in), out);
        assert(n > 0 && u.state == kUcsiIndRead);
        n = ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(n > 0 && u.state == kUcsiAskStatus);
        p.cci = kUcsiCciBusy;
        for (int i = 0; i < 5; ++i) {
            n = ucsi_receive(&u, in, p.readAnswer(in), out);
            assert(n == 0 && u.state == kUcsiAskStatus && u.polling == 1);
            n = ucsi_tick(&u, out);
            assert(n > 0 && u.state == kUcsiAskStatus);
        }
        assert(u.errors == 0);
        p.status = (1u << 19) | (1u << 20) | (1u << 21) | ((uint32_t)kUcsiPartnerUfp << 29);
        ucsi_put32(p.msg_in, p.status);
        p.cci = kUcsiCciCommandComplete;
        n = ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(n > 0 && u.state == kUcsiAckStatus && u.partner == kUcsiPartnerUfp);
        run(u, p, n, out);
        assert(u.state == kUcsiReady && u.errors == 0 && u.partner == kUcsiPartnerUfp);
    }

    // 8a. Persistent CCI_BUSY during SET_UOR(DFP) -> CANCEL -> timeout auto-recovers via PPM_RESET to kUcsiReady.
    {
        Ppm p;
        p.buffer = 48;
        p.status = (1u << 19) | (3u << 16) | (1u << 21) | ((uint32_t)kUcsiPartnerDfp << 29);
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        uint32_t n = ucsi_request_data_host(&u, out);
        assert(n > 0 && u.state == kUcsiSetDataHost);
        p.cci = kUcsiCciBusy;
        for (unsigned i = 0; i < kUcsiBusyGracePolls; ++i) {
            n = ucsi_receive(&u, in, p.readAnswer(in), out);
            if (i + 1 < kUcsiBusyGracePolls) {
                assert(n == 0 && u.state == kUcsiSetDataHost && u.polling == 1);
                ucsi_tick(&u, out);
            } else {
                assert(n > 0 && u.state == kUcsiCancelling);
            }
        }
        uint32_t recoveryOut = 0;
        for (unsigned i = 0; i <= kUcsiPollsPerCommand + 1; ++i) {
            u.polling = 1;
            recoveryOut = ucsi_tick(&u, out);
            if (u.state == kUcsiResetting) break;
        }
        assert(u.state == kUcsiResetting && recoveryOut > 0 && u.recoveries == 1);
        run(u, p, recoveryOut, out);
        assert(u.state == kUcsiReady && u.recoveries == 0);
    }

    // 8b. Persistent CCI_BUSY during GET_CONNECTOR_STATUS -> CANCEL -> timeout auto-recovers via PPM_RESET.
    {
        Ppm p;
        p.buffer = 48;
        p.status = (1u << 19) | (3u << 16) | ((uint32_t)kUcsiPartnerDfp << 29);
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        assert(u.state == kUcsiReady && u.partner == kUcsiPartnerDfp);
        p.cci = 1u << 1;
        uint32_t n = ucsi_receive(&u, in, p.notify(in), out);
        n = ucsi_receive(&u, in, p.readAnswer(in), out);
        assert(n > 0 && u.state == kUcsiAskStatus);
        p.cci = kUcsiCciBusy;
        for (unsigned i = 0; i < kUcsiBusyGracePolls; ++i) {
            n = ucsi_receive(&u, in, p.readAnswer(in), out);
            if (i + 1 < kUcsiBusyGracePolls) {
                assert(n == 0 && u.state == kUcsiAskStatus && u.polling == 1);
                ucsi_tick(&u, out);
            } else {
                assert(n > 0 && u.state == kUcsiCancelling);
            }
        }
        uint32_t recoveryOut = 0;
        for (unsigned i = 0; i <= kUcsiPollsPerCommand + 1; ++i) {
            u.polling = 1;
            recoveryOut = ucsi_tick(&u, out);
            if (u.state == kUcsiResetting) break;
        }
        assert(u.state == kUcsiResetting && recoveryOut > 0 && u.recoveries == 1);
        p.status = (1u << 19) | (1u << 20) | (1u << 21) | ((uint32_t)kUcsiPartnerUfp << 29);
        run(u, p, recoveryOut, out);
        assert(u.state == kUcsiReady && u.recoveries == 0 && u.partner == kUcsiPartnerUfp && u.usb == 1);
    }

    // 9. Incoming kUcsiOpNotify revives UCSI even after kUcsiFailed.
    {
        Ppm p;
        p.buffer = 48;
        p.status = (1u << 19) | (1u << 20) | (1u << 21) | ((uint32_t)kUcsiPartnerUfp << 29);
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        ucsi_start(&u, out);
        u.state = kUcsiFailed;
        uint32_t n = ucsi_receive(&u, in, p.notify(in), out);
        assert(n > 0 && u.state == kUcsiFirstRead);
        run(u, p, n, out);
        assert(u.state == kUcsiReady && u.partner == kUcsiPartnerUfp && u.usb == 1);
    }

    // 10. features=0 skips GET_ALTERNATE_MODES; NOT_SUPPORTED on GET_CAM_SUPPORTED is non-fatal (0 errors);
    //     post-ACK status transitions (including non-zero change bits in post-ACK status) are captured and ACKed cleanly.
    {
        Ppm p;
        p.buffer = 48;
        p.features = 0;
        p.camNotSupported = true;
        p.status = 0;
        QcomUcsi u;
        uint8_t in[QCOM_UCSI_MAX_MESSAGE], out[QCOM_UCSI_MAX_MESSAGE];
        run(u, p, ucsi_start(&u, out), out);
        assert(u.state == kUcsiReady && u.errors == 0 && u.init_alt_svid == 0 && !u.connected);
        for (uint64_t c : p.log) assert((c & 0xffu) != 0x0cu);
        // Simulate hotplug: initial status shows connected without PD/altmode yet,
        // while PD+UFP+AltMode finishes right as ACK_CI clears the first change bit (setting bit 12 in post-ACK status).
        p.status = (1u << 14) | (1u << 19) | (1u << 21);
        p.post_ack_status = (1u << 12) | (1u << 19) | (3u << 16) | (1u << 21) | (1u << 22) | ((uint32_t)kUcsiPartnerUfp << 29);
        p.has_post_ack_status = true;
        p.pending = 1u << 1;
        run(u, p, ucsi_receive(&u, in, p.notify(in), out), out);
        assert(u.state == kUcsiReady && u.errors == 0 && u.changes == 2);
        assert(u.connected && u.power_op_mode == kUcsiPwrOpModePd && u.partner == kUcsiPartnerUfp);
        assert((u.status & (1u << 22)) != 0u);
    }

    puts("PASS QcomUcsi tests");
    return 0;
}
