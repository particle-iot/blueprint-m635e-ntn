/*
 * Copyright (c) 2026 Particle Industries, Inc.  All rights reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation, either
 * version 3 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include "Particle.h"

#include "system_error.h"
#include "cloud_protocol.h"

#include <functional>
#include <optional>

// Secure UDP Phase 1 (CDS-UDP-v1) wraps the NTN UDP path. Set to 0 to fall back
// to the legacy unauthenticated datagram + port for bring-up.
#ifndef SECURE_UDP_ENABLED
#define SECURE_UDP_ENABLED 1
#endif

#if SECURE_UDP_ENABLED
#include "secure_udp_session.h"
#endif

const uint8_t NW_CONNECTED_INIT = 0;
const uint8_t NW_CONNECTED_SUCCESS = 1;
const uint8_t NW_CONNECTED_FAILED = 2;

const uint8_t NW_STATE_IDLE = 0;
const uint8_t NW_STATE_CONNECT = 1;
const uint8_t NW_STATE_DISCONNECT = 2;

namespace particle {

struct GnssPositioningInfo {
    uint16_t version;
    uint16_t size;
    double latitude;
    double longitude;
    float accuracy;
    float altitude;
    float cog;
    float speedKmph;
    float speedKnots;
    struct tm utcTime;
    int satsInView;
    bool locked;
    int posMode;
    int valid;
};

// Parsed AT+QENG="servingcell" response. Field order follows the Quectel
// servingcell report:
//   +QENG: "servingcell",<state>,<rat>,<duplex>,<mcc>,<mnc>,<cellId(hex)>,
//          <pcid>,<earfcn>,<band>,<ulBw>,<dlBw>,<tac(hex)>,<rsrp>,<rsrq>,
//          <rssi>,<sinr>,<srxlev>
// When the modem is still searching it reports only the state field, so
// `valid` distinguishes "full signal metrics present" from a bare state.
struct NtnServingCellInfo {
    bool valid = false;          // true when the full signal metrics parsed
    char state[12] = {};         // SEARCH / LIMSRV / CONNECT / NOCONN ...
    char rat[16] = {};           // e.g. "NTN NBIoT"
    char duplex[8] = {};         // FDD / TDD
    int mcc = 0;                 // mobile country code (901 = Skylo NTN shared)
    int mnc = 0;                 // mobile network code
    unsigned int cellId = 0;     // cell identity (hex on the wire)
    int pcid = 0;                // physical cell ID
    int earfcn = 0;              // channel number
    int band = 0;                // frequency band
    int ulBandwidth = 0;
    int dlBandwidth = 0;
    unsigned int tac = 0;        // tracking area code (hex on the wire)
    int rsrp = 0;                // dBm
    int rsrq = 0;                // dB
    int rssi = 0;                // dBm
    int sinr = 0;                // Quectel index 0-250 -> -20..+30 dB
    int srxlev = 0;              // cell-selection RX level
};

class SpecialJSONWriter : public spark::JSONBufferWriter {

  public:
    SpecialJSONWriter(char *buf, size_t size) : spark::JSONBufferWriter(buf, size) {

    }
    using spark::JSONBufferWriter::write;
};

class Satellite {

public:

    Satellite();
    ~Satellite();

    int begin(void);
    int connect(void);
    int disconnect(void);
    bool connected(void);
    int tx(const uint8_t* buf, size_t len, int port);

    int publish(int code) {
        return proto_.publish(code);
    }

    int publish(int code, const Variant& data) {
        return proto_.publish(code, data);
    }

    int subscribe(int code, constrained::CloudProtocol::OnEvent onEvent) {
        return proto_.subscribe(code, std::move(onEvent));
    }

    // Publishes handed to the modem whose cloud response hasn't arrived yet.
    // disconnect() cancels them, and an uplink still queued in the modem may
    // never be transmitted, so wait for this to reach 0 before tearing down.
    size_t pendingRequests() const {
        return proto_.pendingRequests();
    }

    int getGNSSLocation(unsigned int maxFixWaitTimeMs = 120000);
    int publishLocation();

    void setMaxPayloadSize(size_t size) {
        maxPayloadSize_ = size;
    }

    // Called once per connect(), after NTN registration and just before the data
    // connection (PDP context + socket) is brought up. Runs on the thread driving
    // process(), so it may issue AT commands.
    void onBeforeDataConnect(std::function<void()> hook) {
        beforeDataConnectHook_ = std::move(hook);
    }

    // Called for every cloud-initiated request (event, diagnostics, ...)
    // received over the NTN satellite link. Not called for requests received
    // over the constrained-protocol-over-cellular transport, or for
    // responses/ACKs. Used by the app to count billable NTN downlinks.
    void onNtnDownlinkRequest(std::function<void(unsigned type)> hook) {
        ntnDownlinkHook_ = std::move(hook);
        proto_.onRequestReceived([this](unsigned type) {
            if (transportMode_ == TransportMode::NTN_AT_SOCKET && ntnDownlinkHook_) {
                ntnDownlinkHook_(type);
            }
        });
    }

    // Provide the location used for the NTN location fix (AT+QNWCFG="ntn_locfix").
    // Stores the coordinates so begin() can program them into the modem before
    // NTN registration. Must be called before begin() to take effect on the
    // next registration.
    //
    // forceFixed: when true, getGNSSLocation() short-circuits to these stored
    // coordinates and never queries the modem's GNSS engine. Use this when the
    // device has no GNSS antenna and the app is supplying a static location.
    int setLocationFix(double lat, double lon, double alt, bool forceFixed = false);

    int process(bool force = false);

    // ---- Constrained protocol over the normal Device OS connection --------
    // Runs the same CloudProtocol + secure-UDP stack over a Device OS UDP
    // socket while cellular/WiFi is the active connection (Device OS owns the
    // modem there, so the NTN AT-socket path is unavailable). Both transports
    // share the one secure-UDP session, so the per-direction counter space
    // never forks across radio switches.
    //
    // beginCellularTransport() is idempotent; call it only once the network is
    // up (Particle.connected()). endCellularTransport() must run before the
    // network drops (e.g. ahead of a switch to the satellite profile) and is a
    // safe no-op if the transport never started. processCellularTransport()
    // is the cellular analog of process(): drive it every loop while the
    // transport is active to poll for downlinks and run protocol timers.
    int beginCellularTransport();
    void endCellularTransport();
    int processCellularTransport();
    bool cellularTransportActive() const {
        return transportMode_ == TransportMode::DEVICEOS_UDP && udpStarted_;
    }

    GnssPositioningInfo lastPositionInfo(void) {
        return lastPositionInfo_;
    };

    NtnServingCellInfo servingCellInfo(void) {
        return servingCell_;
    };

#if SECURE_UDP_ENABLED
    // Downlink secure-verification failures, split by mode: an attack signal
    // (badTag), normal retransmission noise (replay), and an operational
    // storage fault (persistFailed) need different remediation, so they must
    // not share one counter.
    struct SecureRxStats {
        uint32_t malformed = 0;      // too short to parse
        uint32_t badTag = 0;         // authentication failed
        uint32_t replay = 0;         // stale / duplicate counter
        uint32_t persistFailed = 0;  // authenticated, replay floor not persisted
        uint32_t notReady = 0;       // datagram before session init
    };

    const SecureRxStats& secureRxStats() const {
        return secureRxStats_;
    }
#endif

private:

    bool begun_; // true if begin() previously called

    uint8_t registered_ = 0;
    volatile uint8_t ntnInit_ = 0;
    volatile uint8_t ntnConnected_ = 0;
    volatile uint8_t nwConnected_ = NW_CONNECTED_INIT;
    volatile uint8_t nwConnectionDesired_ = NW_STATE_IDLE;
    uint32_t lastReceivedCheck_ = 0;
    uint32_t lastRegistrationCheck_ = 0;
    uint32_t lastServingCellCheck_ = 0;
    uint32_t registrationUpdateMs_ = 0;
    uint32_t noRegistrationTimer_ = 0;
    int errorCount_ = 0;
    GnssPositioningInfo lastPositionInfo_;
    NtnServingCellInfo servingCell_;

    // NTN location fix coordinates programmed via AT+QNWCFG="ntn_locfix".
    double locLat_ = 0;
    double locLon_ = 0;
    double locAlt_ = 0;
    bool locFixValid_ = false;
    // When true, getGNSSLocation() returns the stored loc{Lat,Lon,Alt}_ without
    // querying the GNSS engine.
    bool locForceFixed_ = false;

    size_t maxPayloadSize_ = 0;
    constrained::CloudProtocol proto_;

    std::function<void()> beforeDataConnectHook_;
    std::function<void(unsigned type)> ntnDownlinkHook_;
    bool beforeDataConnectHookRan_ = false; // reset by connect(), so the hook runs once per connect

    // Which byte transport tx()/receive uses under the constrained protocol.
    //   NTN_AT_SOCKET: app-owned modem, hex encode + AT+QISENDEX / AT+QIRD.
    //   DEVICEOS_UDP : Device OS UDP socket over the normal connection.
    enum class TransportMode {
        NTN_AT_SOCKET,
        DEVICEOS_UDP,
    };

    TransportMode transportMode_ = TransportMode::NTN_AT_SOCKET;
    UDP udp_;
    bool udpStarted_ = false;
    uint32_t lastUdpReceiveCheck_ = 0;

#if SECURE_UDP_ENABLED
    // Secure UDP session: wraps uplinks and verifies downlinks at the modem
    // boundary. Counter watermarks persist to a flash file (stride rule, §6.2).
    secure_udp::FlashCounterStore secureUdpStore_{"/secure_udp.ctr"};
    secure_udp::SecureUdpSession secureUdp_;
    SecureRxStats secureRxStats_;
#endif

    char publishBuffer[1024] = {};

    static int cbCFUN(int type, const char* buf, int len, int* cfun);
    static int cbCOPS(int type, const char* buf, int len, char* network);
    static int cbQCFGEXTquery(int type, const char* buf, int len, int* rxlen);
    static int cbQIRDquery(int type, const char* buf, int len, int* rxlen);
    static int cbQIRD(int type, const char* buf, int len, char* outBuf);
    static int cbQISENDEX(int type, const char* buf, int len, int* param);
    static int cbQCFGEXTread(int type, const char* buf, int len, char* rxdata);
    static int cbQGPSLOC(int type, const char* buf, int len, GnssPositioningInfo* info);
    static int cbQENG(int type, const char* buf, int len, NtnServingCellInfo* info);
    static int cbQNWCFGNTNLOCFIX(int type, const char* buf, int len, GnssPositioningInfo* info);

    bool locFixMatches(const GnssPositioningInfo& cur) const;
    int isRegistered(void);
    int queryServingCell(void);
    int waitAtResponse(unsigned int tries, unsigned int timeout = 1000);
    int publishImpl(int code, const std::optional<Variant>& data = std::nullopt);
    void updateRegistration(bool force = false);

    void receiveData(void);
    void handleInboundDatagram(char* data, size_t len);
    int processErrors(void);
    int connectImpl(void);
    int initProtocolStack(void);
};

} // particle