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

#include "Particle.h"
#include "satellite.h"
#include "modem_manager.h"
#include "app_config.h"
#include "app_publisher.h"
#include "diag_query/diag_query.h"
#include "request_handler.h"
#include "ntn_budget.h"

SYSTEM_MODE(SEMI_AUTOMATIC);

SerialLogHandler logHandler(LOG_LEVEL_ALL);

Satellite satellite;
ModemManager modem;
AppPublisher publisher(satellite, modem);

// -----------------------------------------------------------------------------
// Application state machine
// -----------------------------------------------------------------------------
enum class AppState {
    InitialConnect,    // optional initial connection to the Particle cloud
    InitialOnline,     // hold the initial cloud connection, then disconnect
    Start,             // init: enable the start radio, reset timers
    AcquireLocation,   // get a GNSS fix (or fixed fallback) and set ntn_locfix
    CellularConnect,   // Particle.connect() issued; waiting for the cloud
    CellularOnline,    // connected on LTE; publishing on the LTE interval
    SatelliteInit,     // satellite.begin() NTN initialization
    SatelliteConnect,  // satellite.connect(); waiting for NTN registration/connect
    SatelliteOnline,   // connected on NTN; publishing on the NTN interval
    SwitchToSatellite, // tear down cloud + cellular, enable the Satellite radio
    SwitchToCellular,  // tear down satellite, enable the Cellular radio
    NtnBudgetIdle,     // NTN budget used and LTE disabled: no radio to use
    Fault              // error / recovery (modem-reset escalation hook)
};

static AppState appState = AppState::Start;
static bool stateEntry = true;   // true on the first loop() after a transition
uint32_t stateEnterTime = 0;     // millis() when the current state was entered

uint32_t lastPublish = 0;      // last LTE publish tick (millis())
uint32_t lastVitals = 0;
// NTN backoff schedule state (see kNtnBackoff in app_config.h). Not persisted:
// a reboot starts the schedule over.
uint32_t ntnScheduleStartMs = 0; // millis() of the first NTN attach this boot; 0 = not yet
uint32_t lastNtnPublish = 0;     // millis() of the last NTN publish tick
uint32_t ntnNextIntervalS = 0;   // interval chosen at the last NTN publish
bool ntnVitalsPending = false;   // NTN vitals queued (NTN_VITALS_ENABLED)
bool ntnVitalsQueued = false;    // NTN vitals already queued this boot (never reset)
uint32_t radioTime = 0;        // millis() when the current radio was enabled
uint32_t connStateSince = 0;   // millis() when the current connected/disconnected state began

// Location used for outgoing publishes (decimal degrees / metres). Populated
// from a GPS fix or the fixed fallback; reused until refreshed.
double pubLat = 0;
double pubLon = 0;
double pubAlt = 0;
bool havePubLoc = false;

const char* stateName(AppState s) {
    switch (s) {
        case AppState::InitialConnect:    return "InitialConnect";
        case AppState::InitialOnline:     return "InitialOnline";
        case AppState::Start:             return "Start";
        case AppState::CellularConnect:   return "CellularConnect";
        case AppState::CellularOnline:    return "CellularOnline";
        case AppState::AcquireLocation:   return "AcquireLocation";
        case AppState::SatelliteInit:     return "SatelliteInit";
        case AppState::SatelliteConnect:  return "SatelliteConnect";
        case AppState::SatelliteOnline:   return "SatelliteOnline";
        case AppState::SwitchToSatellite: return "SwitchToSatellite";
        case AppState::SwitchToCellular:  return "SwitchToCellular";
        case AppState::NtnBudgetIdle:     return "NtnBudgetIdle";
        case AppState::Fault:             return "Fault";
        default:                          return "Unknown";
    }
}

void transitionTo(AppState next) {
    Log.info("STATE: %s -> %s", stateName(appState), stateName(next));
    appState = next;
    stateEntry = true;
    stateEnterTime = millis();
}

// True only on the first loop() iteration after entering the current state.
// Used to run one-shot entry actions (e.g. begin()/connect()).
bool onEntry() {
    bool e = stateEntry;
    stateEntry = false;
    return e;
}

// Should we leave Cellular for Satellite? Driven by the disconnect timer (or the
// force flag for bench testing). Never true if NTN is disabled in config.
bool cellularShouldSwitchToSatellite() {
    if (!g_cfg.ntnEnabled || ntnBudget.exhausted()) {
        return false;
    }
    if (g_cfg.forceCellularToSatelliteSwitch) {
        if (radioTime && (millis() - radioTime > g_cfg.forceC2sSwitchTimeoutS * 1000UL)) {
            Log.warn("SIMULATED LTE failure: FORCE_CELLULAR_TO_SATELLITE_SWITCH tripped after %lus on radio; switching to Satellite",
                (unsigned long)g_cfg.forceC2sSwitchTimeoutS);
            return true;
        }
        return false;
    }
    // Switch only after we have been continuously disconnected on LTE for the
    // timeout. connStateSince resets on connect, so it can't go stale.
    return !Particle.connected() &&
           (millis() - connStateSince > g_cfg.cellularDisconnectedTimeoutS * 1000UL);
}

// Should we leave Satellite for Cellular? We don't camp on Satellite if Cellular
// might be available - go test it again after the connected/disconnected
// timeout. Never true if LTE is disabled in config.
bool satelliteShouldSwitchToCellular() {
    if (!g_cfg.lteEnabled) {
        return false;
    }
    if (g_cfg.forceSatelliteToCellularSwitch) {
        if (radioTime && (millis() - radioTime > g_cfg.forceS2cSwitchTimeoutS * 1000UL)) {
            Log.warn("SIMULATED Satellite failure: FORCE_SATELLITE_TO_CELLULAR_SWITCH tripped after %lus on radio; switching to Cellular",
                (unsigned long)g_cfg.forceS2cSwitchTimeoutS);
            return true;
        }
        return false;
    }
    // Satellite can bounce between connected and disconnected, effectively resetting those timeouts.
    // Here we will only allow Satellite radio to be used for a total of the connected + disconnected timeouts.
    if (radioTime && (millis() - radioTime > (g_cfg.satelliteConnectedTimeoutS + g_cfg.satelliteDisconnectedTimeoutS) * 1000UL)) {
        Log.info("Satellite timeout: Time on satellite expired after %lus on radio; switching to Cellular",
            (unsigned long)(g_cfg.satelliteConnectedTimeoutS + g_cfg.satelliteDisconnectedTimeoutS));
        return true;
    }
    // Apply the timeout for the state we are actually in, measured from the last
    // connect/disconnect flip: switch after satelliteConnectedTimeoutS connected
    // (periodically retry LTE) or satelliteDisconnectedTimeoutS disconnected.
    uint32_t inStateMs = millis() - connStateSince;
    return satellite.connected()
        ? (inStateMs > g_cfg.satelliteConnectedTimeoutS * 1000UL)
        : (inStateMs > g_cfg.satelliteDisconnectedTimeoutS * 1000UL);
}

// Acquire the location to program into the modem's NTN location fix, then hand
// it to the satellite library. When the onboard GNSS engine is disabled we never
// query GNSS - we pass the configured coords through and tell the library to
// short-circuit any later getGNSSLocation() call (forceFixed=true). When it is
// enabled we try the GNSS engine for up to onboardGnssFixTimeoutS and fall back to the
// fixed coords.
void acquireAndSetLocationFix() {
    double lat = g_cfg.locFixedLatitude;
    double lon = g_cfg.locFixedLongitude;
    double alt = g_cfg.locFixedAltitude;

    if (g_cfg.useOnboardGnssForLocation) {
        if (satellite.getGNSSLocation(g_cfg.onboardGnssFixTimeoutS * 1000UL) == 0) {
            auto p = satellite.lastPositionInfo();
            lat = p.latitude;
            lon = p.longitude;
            alt = p.altitude;
            havePubLoc = true;
        } else {
            Log.warn("No GNSS fix; using app default location");
        }
    }

    pubLat = lat;
    pubLon = lon;
    pubAlt = alt;
    satellite.setLocationFix(lat, lon, alt, !g_cfg.useOnboardGnssForLocation);
}

// -----------------------------------------------------------------------------
// Active radio accessors
// -----------------------------------------------------------------------------

const char* activeProfileName() {
    switch (modem.radioEnabled()) {
        case RADIO_CELLULAR:  return "Cellular";
        case RADIO_SATELLITE: return "Satellite";
        default:              return "None";
    }
}

bool activeRadioConnected() {
    switch (modem.radioEnabled()) {
        case RADIO_CELLULAR:  return Particle.connected();
        case RADIO_SATELLITE: return satellite.connected();
        default:              return false;
    }
}

// Interval and last-publish time of the active radio's publish schedule.
uint32_t activePublishIntervalS() {
    return (modem.radioEnabled() == RADIO_SATELLITE) ? ntnNextIntervalS
                                                     : g_cfg.ltePublishIntervalS;
}

uint32_t activeLastPublish() {
    return (modem.radioEnabled() == RADIO_SATELLITE) ? lastNtnPublish : lastPublish;
}

const char* accessTechName(hal_net_access_tech_t rat) {
    switch (rat) {
        case NET_ACCESS_TECHNOLOGY_GSM:         return "GSM";
        case NET_ACCESS_TECHNOLOGY_LTE:         return "LTE";
        case NET_ACCESS_TECHNOLOGY_LTE_CAT_M1:  return "LTE-M";
        case NET_ACCESS_TECHNOLOGY_LTE_CAT_NB1: return "NB-IoT";
        default:                                return "unknown";
    }
}

// -----------------------------------------------------------------------------
// Publish payloads
// -----------------------------------------------------------------------------
// The blueprint calls appPublishData() on every publish tick once the active
// radio is connected. Edit it to publish whatever payloads your application
// needs. Each helper below is an example of the pattern:
//   - any per-tick preparation (e.g. refresh the GNSS fix on cellular)
//   - building a `Variant` payload and calling `publisher.publish(name, v)`

[[maybe_unused]] static void publishLocationExample() {
    if (modem.radioEnabled() == RADIO_CELLULAR) {
        if (satellite.getGNSSLocation(g_cfg.onboardGnssFixTimeoutS * 1000UL) == 0) {
            auto p = satellite.lastPositionInfo();
            pubLat = p.latitude;
            pubLon = p.longitude;
            pubAlt = p.altitude;
            havePubLoc = true;
        }
    }

    auto now = (unsigned int)Time.now();
    particle::Variant locEvent;
    locEvent.set("cmd", "loc");
    locEvent.set("time", now);
    particle::Variant locationObject;
        locationObject.set("lck", havePubLoc ? 1 : 0);
        locationObject.set("time", now);
        locationObject.set("lat", pubLat);
        locationObject.set("lon", pubLon);
        locationObject.set("alt", pubAlt);
    locEvent.set("loc", locationObject);

    publisher.publish("loc", locEvent);
}

// Example of an arbitrary named event. "event" is in the kEvents table so it
// maps to that NTN code; any name not in the table falls back to
// kDefaultNtnEventCode.
static void publishEventExample() {
    auto now = (unsigned int)Time.now();
    particle::Variant event;
    event.set("cmd", "test");
    event.set("time", now);

    publisher.publish("event", event);
}

void appPublishData() {
    // publishLocationExample();
    publishEventExample();
    publisher.logStats();
}

// -----------------------------------------------------------------------------
// Device vitals (diagnostics) push
// -----------------------------------------------------------------------------
// Device-initiated vitals: the device gathers Device OS diagnostic sources on
// its own and publishes them, rather than waiting for the cloud to request
// specific IDs. It reuses getDiagnosticValue() - the same query primitive the
// server-pull DiagnosticsRequest path uses - and ships the values as the
// "vitals" event through the unified publisher (NTN code 2). Like any publish
// it is subject to the active radio's path, the single NTN rate-limit bucket,
// and the NTN payload-size cap.
//
// Keep kVitalsIds small: every NTN vitals publish must fit ntn_max_payload_size
// (256 B on-wire) and each entry costs ~key+value bytes after CBOR encoding.
// Only DIAG_TYPE_INT / DIAG_TYPE_UINT sources can be read; others are skipped.
static const uint32_t kVitalsIds[] = {
    DIAG_ID_SYSTEM_UPTIME,                 // sys:uptime (s)
    DIAG_ID_SYSTEM_BATTERY_CHARGE,         // batt:soc (%)
    DIAG_ID_SYSTEM_BATTERY_STATE,          // batt:state
    DIAG_ID_SYSTEM_POWER_SOURCE,           // pwr:src
    DIAG_ID_SYSTEM_FREE_MEMORY,            // mem:free (B)
    DIAG_ID_SYSTEM_LAST_RESET_REASON,      // sys:reset
    DIAG_ID_SYSTEM_VERSION,               // sys:version
    DIAG_ID_SYSTEM_USER_PART_HASH,        // sys:userphash
    DIAG_ID_NETWORK_SIGNAL_STRENGTH,       // net:sigstr (% *100)
    DIAG_ID_NETWORK_SIGNAL_STRENGTH_VALUE, // net:sigstrv (dBm *100)
};

// Gather the configured diagnostic IDs into a Variant map keyed by the numeric
// diag ID (as a string). IDs that cannot be read are skipped.
static particle::Variant collectVitals() {
    particle::Variant diag;
    for (auto id : kVitalsIds) {
        particle::Variant val;
        if (getDiagnosticValue(id, val) == 0) {
            diag.set(String((unsigned)id), val);
        }
    }
    return diag;
}

static int publishVitals() {
    // TODO: This is published as a generic event right now, but constrained device
    // service should be updated to handle these properly as a DIAGNOSTICS message 
    // and processed the same as non NTN vitals. 
    particle::Variant vitals;
    vitals.set("cmd", "vitals");
    vitals.set("time", (unsigned int)Time.now());
    vitals.set("diag", collectVitals());
    vitals.set("budget_remaining", (int)ntnBudget.remaining()); // -1 = unlimited
    return publisher.publish("vitals", vitals);
}

// LTE publish tick: vitals on every (re)connect plus every VITALS_INTERVAL_S,
// app data every LTE_PUBLISH_INTERVAL_S.
static void runLtePublishTick() {
    bool firstPublish = onEntry();
    uint32_t now = millis();

    // Vitals: always once on (re)connect, then every vitals_interval_s
    bool vitalsDue = g_cfg.vitalsIntervalS > 0 &&
                     (now - lastVitals > g_cfg.vitalsIntervalS * 1000UL);
    if (firstPublish || vitalsDue) {
        publishVitals();
        lastVitals = now;
    }

    if (firstPublish) {
        lastPublish = now;
    } else if (now - lastPublish > g_cfg.ltePublishIntervalS * 1000UL) {
        appPublishData();
        lastPublish = now;
    }
}

// NTN publish tick, driven by the kNtnBackoff schedule. Only the first NTN
// attach after boot publishes immediately; later reattaches (e.g. after an LTE
// retry) publish only once the scheduled interval has elapsed, so reconnects
// don't cost extra data ops. Periodic vitals are never sent over NTN.
static void runNtnPublishTick() {
    onEntry(); // consume the state-entry flag; a reattach is not a publish trigger
    const uint32_t now = millis();

    if (ntnScheduleStartMs == 0) {
        // First NTN attach this boot: start the schedule and publish now.
        ntnScheduleStartMs = now ? now : 1;
        ntnNextIntervalS = ntnBackoffIntervalS(0);
        lastNtnPublish = now;
        Log.info("NTN schedule started; next publish in %lus", (unsigned long)ntnNextIntervalS);
        appPublishData();
        // Once per boot: a schedule restart (resetNtnBudget) doesn't resend.
        if (g_cfg.ntnVitalsEnabled && !ntnVitalsQueued) {
            ntnVitalsPending = true;
            ntnVitalsQueued = true;
        }
        return;
    }

    if (now - lastNtnPublish >= ntnNextIntervalS * 1000UL) {
        const uint32_t elapsedS = (now - ntnScheduleStartMs) / 1000UL;
        ntnNextIntervalS = ntnBackoffIntervalS(elapsedS);
        lastNtnPublish = now;
        Log.info("NTN scheduled publish at +%lus; next in %lus",
            (unsigned long)elapsedS, (unsigned long)ntnNextIntervalS);
        appPublishData();
        return;
    }

    // Once-per-boot NTN vitals (NTN_VITALS_ENABLED). Sent after the first
    // app-data publish once the 30 s rate-limit gap allows; retried only while
    // rate-limited, so a failed send is never retried (it is already billed).
    if (ntnVitalsPending &&
            now - lastNtnPublish >= (NTN_PUBLISH_INTERVAL_MIN_S + 1) * 1000UL) {
        if (publishVitals() != SYSTEM_ERROR_LIMIT_EXCEEDED) {
            ntnVitalsPending = false;
        }
    }
}

enum class NtnBudgetState {
    Ok,        // budget left: publish normally
    Draining,  // budget used: no more sends, waiting for the cloud to respond
    Leave,     // budget used and nothing pending: turn the satellite radio off
};

// How long to keep the NTN session up after the final op so the modem can
// transmit it and the cloud response can arrive. Matches the protocol's
// default request timeout.
static constexpr uint32_t kNtnDrainTimeoutMs = 60000;

// Called while on NTN. Once the budget is used (the last publish carried
// "budget_exhausted": true), keeps the session up until every pending publish
// has been answered (or kNtnDrainTimeoutMs), because tearing down right after
// SEND OK cancels the request and can drop an uplink the modem hasn't
// transmitted yet.
static NtnBudgetState ntnBudgetCheck() {
    static uint32_t drainStartMs = 0;
    if (!ntnBudget.exhausted()) {
        drainStartMs = 0;
        return NtnBudgetState::Ok;
    }

    const size_t pending = satellite.pendingRequests();
    if (drainStartMs == 0) {
        drainStartMs = millis() ? millis() : 1;
        if (pending) {
            Log.info("NTN budget used; waiting up to %lus for %u pending publish response(s) "
                "before turning off the satellite radio",
                (unsigned long)(kNtnDrainTimeoutMs / 1000), (unsigned)pending);
        }
    }
    const bool timedOut = millis() - drainStartMs >= kNtnDrainTimeoutMs;
    if (pending && !timedOut) {
        return NtnBudgetState::Draining;
    }
    if (pending) {
        Log.warn("Timed out waiting for %u publish response(s)", (unsigned)pending);
    }
    drainStartMs = 0;
    Log.warn("NTN data-op budget used (%lu/%lu); satellite radio disabled until the "
        "budget is reset (resetNtnBudget function over LTE, or change NTN_DATA_OP_BUDGET)",
        (unsigned long)ntnBudget.used(), (unsigned long)ntnBudget.budget());
    return NtnBudgetState::Leave;
}

// Leave NTN once the budget is used: go to LTE if enabled, otherwise idle with
// the satellite radio off.
static void leaveNtnForBudget() {
    if (g_cfg.lteEnabled) {
        transitionTo(AppState::SwitchToCellular);
    } else {
        transitionTo(AppState::NtnBudgetIdle);
    }
}

// Particle.variable / Particle.function handlers (reachable over LTE only).
static int ntnBudgetRemainingVar() {
    return (int)ntnBudget.remaining(); // -1 = unlimited
}

// Reset the op count and restart the NTN publish schedule, so the next NTN
// attach publishes immediately again.
static int resetNtnBudgetFn(String /* arg */) {
    ntnBudget.reset();
    ntnScheduleStartMs = 0;
    ntnVitalsPending = false;
    return 0;
}

// Tracks how long the active radio has been continuously connected or
// disconnected. `connStateSince` is the millis() timestamp of the most recent
// connected<->disconnected flip (or radio switch); the switch-decision helpers
// compare millis() - connStateSince against the configured timeouts. A radio
// switch restarts both this clock and `radioTime` (used by the force paths).
void updateConnectionTimers() {
    static radio_type_t lastRadio = RADIO_UNKNOWN;
    static bool lastConnected = false;

    radio_type_t radio = modem.radioEnabled();
    bool connected = activeRadioConnected();

    if (radio != lastRadio) {
        lastRadio = radio;
        lastConnected = connected;
        radioTime = millis();
        connStateSince = millis();
        return;
    }

    if (connected != lastConnected) {
        lastConnected = connected;
        connStateSince = millis();
    }
}

// Device status line: active profile, app state, time in
// state, time until next publish, and the active radio's signal / band. Pass
// force=true to print immediately (e.g. right after a radio switch).
void logStatusLine(bool force = false) {
    static uint32_t lastCheck = millis();
    if (!force && millis() - lastCheck <= 5000) {
        return;
    }
    lastCheck = millis();

    uint32_t timeInStateS = (millis() - stateEnterTime) / 1000UL;

    char line[256];
    size_t off = snprintf(line, sizeof(line), "[%s][%s][In State: %lus]",
        activeProfileName(), stateName(appState), (unsigned long)timeInStateS);

    if (off < sizeof(line) && activeRadioConnected()) {
        uint32_t intervalMs = activePublishIntervalS() * 1000UL;
        uint32_t sinceLast = millis() - activeLastPublish();
        uint32_t untilNextS = (sinceLast >= intervalMs) ? 0 : (intervalMs - sinceLast) / 1000UL;
        off += snprintf(line + off, sizeof(line) - off,
            "[Publish in: %lus]", (unsigned long)untilNextS);
    }

    // NTN data-op budget.
    if (off < sizeof(line)) {
        if (ntnBudget.unlimited()) {
            off += snprintf(line + off, sizeof(line) - off, "[NTN ops: %lu/unlimited, sess %lu]",
                (unsigned long)ntnBudget.used(), (unsigned long)ntnBudget.sessionOps());
        } else {
            off += snprintf(line + off, sizeof(line) - off, "[NTN ops: %lu/%lu, sess %lu]",
                (unsigned long)ntnBudget.used(), (unsigned long)ntnBudget.budget(),
                (unsigned long)ntnBudget.sessionOps());
        }
    }

    // NTN signal / band, refreshed by satellite.process().
    if (off < sizeof(line) && modem.radioEnabled() == RADIO_SATELLITE) {
        auto c = satellite.servingCellInfo();
        if (c.state[0] != '\0') {
            if (c.valid) {
                off += snprintf(line + off, sizeof(line) - off,
                    "[Sig: %s band=%d earfcn=%d RSRP=%d RSRQ=%d RSSI=%d SINR=%d]",
                    c.state, c.band, c.earfcn, c.rsrp, c.rsrq, c.rssi, c.sinr);
            } else {
                off += snprintf(line + off, sizeof(line) - off,
                    "[Sig: %s (acquiring)]", c.state);
            }
        }
    }

    // LTE signal via Device OS (Cellular.RSSI() -> cellular_signal()).
    // Reports access tech, RSRP (strength) and RSRQ (quality) in real units
    // plus 0-100% bars. RSSI/SINR are not exposed by this API.
    if (off < sizeof(line) && modem.radioEnabled() == RADIO_CELLULAR) {
        CellularSignal sig = Cellular.RSSI();
        if (sig.isValid()) {
            off += snprintf(line + off, sizeof(line) - off,
                "[Sig: %s RSRP=%.0f RSRQ=%.0f Strength=%.0f%% Quality=%.0f%%]",
                accessTechName(sig.getAccessTechnology()),
                sig.getStrengthValue(), sig.getQualityValue(),
                sig.getStrength(), sig.getQuality());
        } else {
            off += snprintf(line + off, sizeof(line) - off, "[Sig: no service]");
        }
    }

#if SECURE_UDP_ENABLED
    // Downlink secure-verification failures, only once any occurred.
    {
        const auto& rx = satellite.secureRxStats();
        if (off < sizeof(line) && (rx.malformed || rx.badTag || rx.replay ||
                rx.persistFailed || rx.notReady)) {
            off += snprintf(line + off, sizeof(line) - off,
                "[SecRx: mal=%lu tag=%lu rep=%lu pfail=%lu nr=%lu]",
                (unsigned long)rx.malformed, (unsigned long)rx.badTag,
                (unsigned long)rx.replay, (unsigned long)rx.persistFailed,
                (unsigned long)rx.notReady);
        }
    }
#endif

    Log.info("%s", line);
}

// App specific USB requests
void ctrl_request_custom_handler(ctrl_request* req) {
    particle::RequestHandler::instance()->process(req);
}

void setup()
{
    int serialWaitTimeoutS = 10;
    System.getEnv("SERIAL_WAIT_TIMEOUT_S", serialWaitTimeoutS);
    waitFor(Serial.isConnected, serialWaitTimeoutS * 1000);
    // WiFi.clearCredentials(); // force testing on Cellular/Satellite

    pinMode(D7, OUTPUT);
    digitalWrite(D7, LOW);

    // Load config from the env.json environment variables before anything else
    // reads g_cfg. Missing/invalid variables fall back to the compiled defaults
    // in app_config.cpp.
    loadAppConfig();

    satellite.setMaxPayloadSize(g_cfg.ntnMaxPayloadSize);

    // NTN data-op budget: load the saved count (resets if NTN_DATA_OP_BUDGET
    // changed). Cloud-initiated requests over NTN cost 2 ops: the downlink
    // plus the response uplink.
    ntnBudget.begin(g_cfg.ntnDataOpBudget);
    satellite.onNtnDownlinkRequest([](unsigned type) {
        ntnBudget.spend(2);
        Log.info("NTN downlink request (type %u): counted 2 data ops (%lu used)",
            type, (unsigned long)ntnBudget.used());
    });

    // Budget visibility and reset, reachable over LTE.
    Particle.variable("ntnBudgetRemaining", ntnBudgetRemainingVar);
    Particle.function("resetNtnBudget", resetNtnBudgetFn);

    // Last eUICC notification sweep before the NTN data connection comes up. Pending
    // notifications left on the card get billed as extra traffic on that session.
    satellite.onBeforeDataConnect([]() {
        Log.info("Pre-data-connection eUICC notification check");
        modem.esimCheckNotifications();
    });

    modem.begin();

    // Hardware is initialised. Perform the initial connection if configured, or
    // start the state machine directly.
    appState = (g_cfg.initialOnlineTimeoutS > 0) ? AppState::InitialConnect : AppState::Start;
    stateEntry = true;
    stateEnterTime = millis();
}

void loop()
{
    updateConnectionTimers();
    logStatusLine();

    switch (appState) {
        // --------------------------------------------------------------------
        case AppState::InitialConnect:
        {
            if (onEntry()) {
                Log.info("INITIAL CONNECT --------------------");
                modem.radioEnable(RADIO_CELLULAR);
                Particle.connect();
            }
            if (Particle.connected()) {
            	Log.info("Connected to the cloud");
                transitionTo(AppState::InitialOnline);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::InitialOnline:
        {
            if (!Particle.connected()) {
                Log.warn("Lost cloud connection early");
                transitionTo(AppState::Start);
                break;
            }
            if (millis() - stateEnterTime >= g_cfg.initialOnlineTimeoutS * 1000UL) {
                Log.warn("Disconnecting initial cloud connection");
                Particle.disconnect();
                waitFor(Particle.disconnected, 60000);
                Cellular.disconnect();
                transitionTo(AppState::Start);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::Start:
        {
            if (ntnBudget.exhausted() && !g_cfg.lteEnabled) {
                transitionTo(AppState::NtnBudgetIdle);
                break;
            }
            if (ntnBudget.exhausted()) {
                Log.warn("NTN data-op budget used (%lu/%lu); starting on Cellular",
                    (unsigned long)ntnBudget.used(), (unsigned long)ntnBudget.budget());
            }
            if ((g_cfg.startOnCellular || ntnBudget.exhausted()) && g_cfg.lteEnabled) {
                Log.info("RADIO CELLULAR --------------------");
                modem.radioEnable(RADIO_CELLULAR);
                RGB.control(false);
            } else {
                Log.info("RADIO SATELLITE --------------------");
                modem.radioEnable(RADIO_SATELLITE);
                RGB.control(true);
                RGB.color(0,255,0);
            }
            updateConnectionTimers();
            logStatusLine(true /* forced */);
            transitionTo(AppState::AcquireLocation);
            break;
        }

        // --------------------------------------------------------------------
        case AppState::AcquireLocation:
        {
            // Acquire the location and program the modem's NTN location fix
            // before either stack attempts to register. 
            acquireAndSetLocationFix();
            if (modem.radioEnabled() == RADIO_CELLULAR) {
                transitionTo(AppState::CellularConnect);
            } else {
                transitionTo(AppState::SatelliteInit);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::CellularConnect:
        {
            if (onEntry()) {
                logStatusLine(true /* forced */);
                Log.info("CELLULAR CONNECT ---------------------");
                // Satellite disconnects cellular manually, so it is
                // important to turn interfaces back on and connect them.
                if (Cellular.isOff()) {
                    Cellular.on();
                    waitFor(Cellular.isOn, 120000);
                }
                Cellular.connect();
                // No waitFor(Cellular.ready, ) so logStatusLine() can run
                Particle.connect();
            }
            if (cellularShouldSwitchToSatellite()) {
                transitionTo(AppState::SwitchToSatellite);
                break;
            }
            if (Particle.connected()) {
                transitionTo(AppState::CellularOnline);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::CellularOnline:
        {
            if (cellularShouldSwitchToSatellite()) {
                transitionTo(AppState::SwitchToSatellite);
                break;
            }
            if (g_cfg.constrainedProtocolOnCellular && Particle.connected()) {
                if (satellite.cellularTransportActive()) {
                    satellite.processCellularTransport();
                } else {
                    // Throttle retries so a persistent failure (e.g. Device
                    // Protection blocking the device key) doesn't log-spam.
                    // Publishes fail visibly in stats until this succeeds;
                    // there is no fallback to Particle.publish.
                    static uint32_t lastTransportAttempt = 0;
                    if (lastTransportAttempt == 0 ||
                            millis() - lastTransportAttempt >= 10000) {
                        lastTransportAttempt = millis();
                        if (satellite.beginCellularTransport() != 0) {
                            Log.error("Failed to start constrained protocol over cellular");
                        }
                    }
                }
            }
            if (Particle.connected()) {
                runLtePublishTick();
            } else {
                transitionTo(AppState::CellularConnect);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::SatelliteInit:
        {
            if (onEntry()) {
                logStatusLine(true /* forced */);
                Log.info("SATELLITE BEGIN --------------------");
                Particle.disconnect();
                waitFor(Particle.disconnected, 60000);
                Cellular.disconnect();
                waitForNot(Cellular.ready, 60000);
                if (satellite.begin() != SYSTEM_ERROR_NONE) {
                    Log.error("Error initializing Satellite radio");
                    RGB.color(255,0,0);
                    transitionTo(AppState::Fault);
                    break;
                }
            }

            satellite.process();
            updateConnectionTimers();
            transitionTo(AppState::SatelliteConnect);
            break;
        }

        // --------------------------------------------------------------------
        case AppState::SatelliteConnect:
        {
            if (onEntry()) {
                logStatusLine(true /* forced */);
                Log.info("SATELLITE CONNECT ---------------------");
                satellite.connect();
            }

            satellite.process();
            updateConnectionTimers();

            if (satelliteShouldSwitchToCellular()) {
                transitionTo(AppState::SwitchToCellular);
                break;
            }
            if (satellite.connected()) {
                transitionTo(AppState::SatelliteOnline);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::SatelliteOnline:
        {
            satellite.process();
            updateConnectionTimers();

            if (satelliteShouldSwitchToCellular()) {
                transitionTo(AppState::SwitchToCellular);
                break;
            }

            if (satellite.connected()) {
                RGB.color(0,255,255);
                const auto budgetState = ntnBudgetCheck();
                if (budgetState == NtnBudgetState::Leave) {
                    leaveNtnForBudget();
                    break;
                }
                if (budgetState == NtnBudgetState::Ok) {
                    runNtnPublishTick();
                }
            } else {
                RGB.color(0,255,0);
                transitionTo(AppState::SatelliteConnect);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::SwitchToSatellite:
        {
            Log.info("SWITCH to SATELLITE --------------------");
            // Close the constrained-protocol UDP socket while the network is
            // still up (safe no-op if the transport never started).
            satellite.endCellularTransport();
            // NOTE: Very important to disconnect both Cloud and Cellular before switching to Satellite
            Particle.disconnect();
            waitFor(Particle.disconnected, 60000);
            Cellular.disconnect();
            delay(2000);

            Log.info("RADIO SATELLITE --------------------");
            if (modem.radioEnable(RADIO_SATELLITE) == SYSTEM_ERROR_NONE) {
                updateConnectionTimers();
                logStatusLine(true /* forced */);
                RGB.control(true);
                RGB.color(0,255,0);
                transitionTo(AppState::SatelliteInit);
            } else {
                Log.error("Failed to enable Satellite radio");
                transitionTo(AppState::Fault);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::SwitchToCellular:
        {
            Log.info("SWITCH to CELLULAR --------------------");
            // NOTE: Very important to disconnect Satellite before switching to Cellular
            satellite.disconnect();
            satellite.process();
            updateConnectionTimers();
            RGB.control(false);

            Log.info("RADIO CELLULAR --------------------");
            if (modem.radioEnable(RADIO_CELLULAR) == SYSTEM_ERROR_NONE) {
                updateConnectionTimers();
                logStatusLine(true /* forced */);
                transitionTo(AppState::CellularConnect);
            } else {
                Log.error("Failed to enable Cellular radio");
                transitionTo(AppState::Fault);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::NtnBudgetIdle:
        {
            // NTN budget used and LTE disabled: keep the satellite radio off.
            // Reset by reflashing with a new NTN_DATA_OP_BUDGET (or enable LTE
            // and call resetNtnBudget).
            if (onEntry()) {
                Log.warn("NTN BUDGET IDLE --------------------");
                if (modem.radioEnabled() == RADIO_SATELLITE) {
                    satellite.disconnect();
                    satellite.process();
                }
                RGB.control(true);
                RGB.color(255,128,0);
            }
            break;
        }

        // --------------------------------------------------------------------
        case AppState::Fault:
        {
            // Placeholder for recovery / modem-reset escalation (future work).
            // For now, surface the fault and re-initialise from Start.
            Log.error("FAULT state - re-initialising");
            RGB.control(true);
            RGB.color(255,0,0);
            delay(5000);
            transitionTo(AppState::Start);
            break;
        }

        default:
            transitionTo(AppState::Fault);
            break;
    }
}
