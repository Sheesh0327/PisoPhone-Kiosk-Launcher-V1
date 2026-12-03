// Outbound payment and time delivery to phones: turns a detected coin into a queued payment,
// pushes it over WebSocket and HTTP, and re-sends queued payments on request.

#include "DeviceNetwork.h"
#include "PushParams.h"
#include "Diagnostics.h"
#if PISO_HAS_PHONES
#include "PhoneProfileStore.h"
#include "WebServerAccounts.h"
#include "PaymentQueueManager.h"
#include "CoinSlotManager.h"
#include "DeviceManager.h"
#include "HardwareManager.h"
#include "Security.h"
#endif
#include "Money.h"
#include "CoinRecordOrder.h"
#include "CoinCredit.h"
#if PISO_HAS_PHONES
#include "WebServerModule.h"
#include "WebServerApi.h"
#include "WebServerCoinslot.h"
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#endif

#if PISO_HAS_PHONES
static_assert(sizeof(AuthRequest::params) == pushparams::kParamsBytes, "Keep the push length check and buffer in sync");

void sendAddTime(int minutes, String targetIp, String txId) {
    if (androidIps.length() == 0 && targetIp == "ALL") return;
    bool sent = false;
    forEachConfiguredDevice([&](const DeviceConfig& cfg) {
        if (targetIp == "ALL" || targetIp == cfg.ip) {
            int slotIdx = findSlotIndexForDevice(cfg.id, cfg.ip);
            bool isActive = isSlotActive(slotIdx);
            if (!isActive) {
                Serial.printf("[-] sendAddTime skipped for %s (Slot #%d): Device Expired / Uncredited\n",
                              cfg.ip.c_str(), (slotIdx >= 0) ? phoneSlots[slotIdx].slotNum : 0);
            } else {
                String effectiveTxId = (txId.length() > 0) ? txId : generateTxId("tx-adj-");
                int seconds = minutes * 60;
                String params =
                    "minutes=" + String(minutes) + "&seconds=" + String(seconds) + "&amount=0&tx_id=" + effectiveTxId;
                if (cfg.id.length() > 0) params += "&device_id=" + cfg.id;
                sendAuthenticated(cfg.ip, targetPort, "/add_time", "/challenge", params, 1000);
                sent = true;
            }
        }
        return true;
    });

    if (!sent && targetIp != "ALL" && targetIp.length() >= 7 && targetIp != "127.0.0.1") {
        String devId = getDeviceIdFromIp(targetIp);
        String effectiveTxId = (txId.length() > 0) ? txId : generateTxId("tx-adj-");
        int seconds = minutes * 60;
        String params =
            "minutes=" + String(minutes) + "&seconds=" + String(seconds) + "&amount=0&tx_id=" + effectiveTxId;
        if (devId.length() > 0) params += "&device_id=" + devId;
        sendAuthenticated(targetIp, targetPort, "/add_time", "/challenge", params, 1000);
    }
}
#endif

#include "RevenueVault.h"

void recordCoinRevenue(int pulses, CoinSlotOwnerType owner) {
    if (pulses <= 0) return;
#if PISO_HAS_PHONES
    bool isPhone = (owner == CoinSlotOwnerType::PHONE || owner == CoinSlotOwnerType::CONTROLLER);
#else
    bool isPhone = false;
#endif
    totalCoinsLifetime += pulses;
    totalCoinsSession += pulses;
    if (isPhone) {
        totalPhoneCoinsLifetime += pulses;
    } else {
        totalWifiCoinsLifetime += pulses;
    }
    totalCentavosLifetime = money::saturatingAdd(totalCentavosLifetime, money::centavosFromPulses(pulses));
    totalCentavosSession = money::saturatingAdd(totalCentavosSession, money::centavosFromPulses(pulses));

    vaultRecordCoin(pulses, isPhone);
    flushRevenueNow();
}

#if PISO_HAS_PHONES
void triggerUniversalCoinEvent(int pulses, const String& targetDeviceId) {
    if (pulses <= 0) return;
    Serial.printf("[⚡ UNIVERSAL COIN] %d total pulses accumulated on GPIO %d (₱%d PHP)\n", pulses, universalCoinPin,
                  pulses);

    String targetDev = targetDeviceId;
    if (targetDev.length() == 0) {
        targetDev = getActiveCoinSessionId();
    }

    String targetIp = "";
    if (targetDev.length() > 0) {
        targetIp = getIpFromDeviceId(targetDev);
    }

    // The rate of the phone that gets the coin: its profile's (PhoneProfiles.h), the standard rate when it has none.
    int rate = minutesPerCoinForDevice(targetDev, targetIp);
    int addedSeconds = coinCreditSeconds(pulses, rate); // 64-bit, clamped (FW-05)
    int addedMinutes = addedSeconds / 60;

    unsigned long long ts = (unsigned long long)getCurrentMasterTimeMs();
    String txId = generateTxId("tx-") + phonePaymentSessionSuffix(targetDev);

    // Queue the payment first, then revenue, then the LED (CoinRecordOrder.h).
    bool retained = recordCoinInOrder(
        [&] { return enqueuePendingPayment(txId, targetDev, pulses, CoinSlotOwnerType::PHONE, addedSeconds); },
        [&] { recordCoinRevenue(pulses, CoinSlotOwnerType::PHONE); }, [&] { triggerLedBlink(pulses > 1 ? 4 : 2); });
    if (!retained) {
        Serial.printf("[UNIVERSAL COIN] CRITICAL: Could not retain tx_id='%s'.\n", txId.c_str());
    }

    recordSessionCoinTx(targetDev, txId, pulses, addedSeconds, (double)pulses);

    // Require an exact device-ID match before WebSocket delivery. Never transfer pending credit to a replacement phone automatically.
    String vPayload = "v1:" + targetDev + ":" + txId + ":" + String(pulses) + ":" + String(ts);
    String vSig = calculateHMAC(vPayload, getSharedSecret());

    if (isWsConnected && wsClient.connected() && targetDev.length() > 0 && wsSessionDeviceId == targetDev) {
        Serial.printf("[⚡] Pushing ₱%d (+%d mins / %d secs) over WebSocket to %s!\n", pulses, addedMinutes,
                      addedSeconds, targetDev.c_str());
        String innerJson = "{\"seconds\":" + String(addedSeconds) + ",\"minutes\":" + String(addedMinutes) +
                           ",\"amount\":" + String(pulses) + ",\"tx_id\":\"" + txId + "\",\"ts\":\"" + String(ts) +
                           "\",\"device_id\":\"" + targetDev + "\",\"v_sig\":\"" + vSig + "\"}";
        String payload = aes_encrypt(innerJson, getSharedSecret());
        String json = "{\"event\":\"COIN_DETECTED\",\"device_id\":\"" + targetDev + "\",\"tx_id\":\"" + txId +
                      "\",\"amount\":" + String(pulses) + ",\"seconds\":" + String(addedSeconds) +
                      ",\"minutes\":" + String(addedMinutes) + ",\"ts\":\"" + String(ts) + "\",\"payload\":\"" +
                      payload + "\"}";
        sendWsText(wsClient, json);
        refreshCoinSlotTtl(targetDev, CoinSlotOwnerType::PHONE, ARM_TTL);
    }

    if (targetIp.length() > 0 && targetIp != "127.0.0.1") {
        Serial.printf("[⚡] Routing universal coin to IP: %s (Device: %s)\n", targetIp.c_str(), targetDev.c_str());
        sendAuthenticated(targetIp, targetPort, "/add_time", "/challenge",
                          "minutes=" + String(addedMinutes) + "&seconds=" + String(addedSeconds) +
                              "&amount=" + String(pulses) + "&tx_id=" + txId + "&device_id=" + targetDev +
                              "&ts=" + String(ts) + "&v_sig=" + vSig,
                          1000);
        if (targetDev.length() > 0) refreshCoinSlotTtl(targetDev, CoinSlotOwnerType::PHONE, ARM_TTL);
    } else {
        Serial.printf("[⚡] Device '%s' currently offline/unreachable; retained in queue for retry.\n",
                      targetDev.c_str());
    }
}

int getDeviceTimeRemainingSeconds(String targetIp, String* errOut) {
    int rem = getTrackedTimeRemaining(targetIp, 40000);
    if (rem < 0) {
        if (errOut) *errOut = "Device offline or unreachable via telemetry.";
        return -1;
    }
    return rem;
}
#endif

void sendCloudSnapshot() {
    // Retiring outbound telemetry to Cloudflare Worker. Strictly Pages-only now.
}

#if PISO_HAS_PHONES
bool retryPhonePayment(const String& targetDeviceId, int pulses, int creditSeconds, const String& txId) {
    if (targetDeviceId.length() == 0) return false;

    String targetIp = getIpFromDeviceId(targetDeviceId);
    if (targetIp.length() == 0 || targetIp == "127.0.0.1") return false;

    int safeSeconds =
        creditSeconds > 0 ? creditSeconds : pulses * max(minutesPerCoinForDevice(targetDeviceId, targetIp), 1) * 60;
    uint64_t retryTs = getCurrentMasterTimeMs();
    String vPayload = "v1:" + targetDeviceId + ":" + txId + ":" + String(pulses) + ":" + String(retryTs);
    String vSig = calculateHMAC(vPayload, getSharedSecret());
    String params = "minutes=" + String(safeSeconds / 60) + "&seconds=" + String(safeSeconds) +
                    "&amount=" + String(pulses) + "&tx_id=" + txId + "&device_id=" + targetDeviceId +
                    "&ts=" + String(retryTs) + "&v_sig=" + vSig;
    return sendAuthenticated(targetIp, targetPort, "/add_time", "/challenge", params, 1000);
}

bool sendAuthenticated(String ip, int port, String actionPath, String challengePath, String params, int timeoutMs) {
    if (WiFi.status() != WL_CONNECTED || authQueue == NULL || ip.length() == 0) return false;
    if (!pushparams::paramsFit(params.length())) {
        // FW-12: it used to be cut by strncpy without a word, and the phone got a different message (a cut signature, a wrong amount).
        // The payment stays queued on the box and is offered again; the line says why it can never be delivered.
        diagLog("[AUTH QUEUE] Refused %s for %s: %u bytes of parameters, the buffer holds %u.\n", actionPath.c_str(),
                ip.c_str(), (unsigned)params.length(), (unsigned)(pushparams::kParamsBytes - 1));
        return false;
    }

    AuthRequest req;
    memset(&req, 0, sizeof(AuthRequest));
    strncpy(req.ip, ip.c_str(), sizeof(req.ip) - 1);
    req.port = port;
    strncpy(req.actionPath, actionPath.c_str(), sizeof(req.actionPath) - 1);
    strncpy(req.challengePath, challengePath.c_str(), sizeof(req.challengePath) - 1);
    strncpy(req.params, params.c_str(), sizeof(req.params) - 1);
    req.timeoutMs = timeoutMs;

    if (xQueueSend(authQueue, &req, 0) != pdTRUE) {
        Serial.printf("[AUTH QUEUE] Queue full; could not schedule %s for %s.\n", actionPath.c_str(), ip.c_str());
        return false;
    }
    return true;
}

#endif

String urlEncode(const String& str) {
    String encoded = "";
    for (size_t i = 0; i < str.length(); i++) {
        char c = str.charAt(i);
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else if (c == ' ') {
            encoded += '+';
        } else {
            char code0 = (c >> 4) & 0xf;
            char code1 = c & 0xf;
            encoded += '%';
            encoded += (char)(code0 > 9 ? code0 - 10 + 'A' : code0 + '0');
            encoded += (char)(code1 > 9 ? code1 - 10 + 'A' : code1 + '0');
        }
    }
    return encoded;
}
