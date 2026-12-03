// WebSocket server for phones: slot arming and encrypted coin events (UDP discovery is in Discovery.cpp,
// the serial command line in SerialCli.cpp).

#include "PushParams.h"
#include "WebSocketsUdp.h"
#include "CoinSlotManager.h"
#include "ControllerWebSocket.h"
#include "PaymentQueueManager.h"
#include "WebServerModule.h"
#include "Config.h"
#include "HardwareManager.h"
#include "Security.h"
#include "DeviceManager.h"
#include "DeviceNetwork.h"
#include "Diagnostics.h"
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiUdp.h>

String extractUrlParam(String url, String param) {
    int start = url.indexOf(param);
    if (start == -1) return "";
    start += param.length();
    int end = url.indexOf('&', start);
    if (end == -1) {
        end = url.indexOf(' ', start);
    }
    if (end == -1) {
        end = url.length();
    }
    return url.substring(start, end);
}

void sendWsText(WiFiClient& client, String text) {
    if (!client.connected()) return;
    size_t len = text.length();
    uint8_t header[10];
    size_t headerLen = 0;

    header[0] = 0x81; // FIN + text frame
    if (len <= 125) {
        header[1] = (uint8_t)len;
        headerLen = 2;
    } else if (len <= 65535) {
        header[1] = 126;
        header[2] = (uint8_t)((len >> 8) & 0xFF);
        header[3] = (uint8_t)(len & 0xFF);
        headerLen = 4;
    } else {
        header[1] = 127;
        for (int i = 0; i < 8; i++) {
            header[2 + i] = (uint8_t)((len >> ((7 - i) * 8)) & 0xFF);
        }
        headerLen = 10;
    }

    client.write(header, headerLen);
    client.write((const uint8_t*)text.c_str(), len);
}

void sendWsPong(WiFiClient& client, const uint8_t* payload, size_t len) {
    if (!client.connected()) return;
    uint8_t header[2];
    header[0] = 0x8A; // FIN + Pong frame
    header[1] = (uint8_t)(len & 0x7F);
    client.write(header, 2);
    if (len > 0 && payload != NULL) {
        client.write(payload, len);
    }
}

static bool readExactBytes(WiFiClient& client, uint8_t* buf, size_t count, unsigned long deadlineMs) {
    size_t readCount = 0;
    unsigned long start = millis();
    while (readCount < count) {
        if (!client.connected()) return false;
        int avail = client.available();
        if (avail > 0) {
            int toRead = (int)min((size_t)avail, count - readCount);
            int bytesRead = client.read(buf + readCount, toRead);
            if (bytesRead <= 0) return false;
            readCount += bytesRead;
        } else {
            if ((long)(millis() - (start + deadlineMs)) >= 0) {
                return false;
            }
            delay(1);
        }
    }
    return true;
}

String readWsText(WiFiClient& client) {
    if (!client.available()) return "";

    const unsigned long FRAME_DEADLINE_MS = 300;
    const size_t MAX_WS_MESSAGE_SIZE = 2048;
    String assembledText = "";
    bool inFragmentedMessage = false;

    unsigned long overallStart = millis();

    while (client.connected()) {
        if ((long)(millis() - (overallStart + FRAME_DEADLINE_MS)) >= 0) {
            Serial.println("[WS] Strict frame deadline exceeded. Dropping connection.");
            client.stop();
            return "";
        }

        if (!client.available()) {
            if (!inFragmentedMessage) {
                return "";
            }
            delay(2);
            continue;
        }

        uint8_t header[2];
        if (!readExactBytes(client, header, 2, 100)) {
            Serial.println("[WS] Failed to read frame header within deadline. Dropping.");
            client.stop();
            return "";
        }

        bool fin = (header[0] & 0x80) != 0;
        uint8_t rsv = header[0] & 0x70;
        uint8_t opcode = header[0] & 0x0F;
        bool isMasked = (header[1] & 0x80) != 0;
        uint64_t payloadLen = header[1] & 0x7F;

        // RFC 6455: RSV bits must be 0 unless negotiated
        if (rsv != 0) {
            Serial.println("[WS] Protocol error: non-zero RSV bits. Dropping.");
            client.stop();
            return "";
        }

        // Client-to-server frames MUST be masked
        if (!isMasked) {
            Serial.println("[WS] Protocol error: unmasked client frame. Dropping.");
            client.stop();
            return "";
        }

        // Extended payload length parsing
        if (payloadLen == 126) {
            uint8_t extLen[2];
            if (!readExactBytes(client, extLen, 2, 100)) {
                Serial.println("[WS] Failed to read 16-bit extended length. Dropping.");
                client.stop();
                return "";
            }
            payloadLen = ((uint64_t)extLen[0] << 8) | extLen[1];
        } else if (payloadLen == 127) {
            uint8_t extLen[8];
            if (!readExactBytes(client, extLen, 8, 100)) {
                Serial.println("[WS] Failed to read 64-bit extended length. Dropping.");
                client.stop();
                return "";
            }
            payloadLen = 0;
            for (int i = 0; i < 8; i++) {
                payloadLen = (payloadLen << 8) | extLen[i];
            }
        }

        // Control frame checks (RFC 6455: payload <= 125, FIN must be 1)
        bool isControl = (opcode >= 0x08);
        if (isControl) {
            if (!fin || payloadLen > 125) {
                Serial.println("[WS] Protocol error: invalid control frame. Dropping.");
                client.stop();
                return "";
            }
        }

        // Enforce maximum buffer limit
        if (payloadLen > MAX_WS_MESSAGE_SIZE || (assembledText.length() + payloadLen > MAX_WS_MESSAGE_SIZE)) {
            Serial.printf("[WS] Payload length %llu exceeds safe limit %u. Dropping.\n", payloadLen,
                          (unsigned int)MAX_WS_MESSAGE_SIZE);
            client.stop();
            return "";
        }

        // Read 4-byte masking key
        uint8_t mask[4] = {0};
        if (!readExactBytes(client, mask, 4, 100)) {
            Serial.println("[WS] Failed to read mask key. Dropping.");
            client.stop();
            return "";
        }

        // Read payload bytes with deadline
        uint8_t* payloadBuf = nullptr;
        if (payloadLen > 0) {
            payloadBuf = (uint8_t*)malloc((size_t)payloadLen);
            if (!payloadBuf) {
                Serial.println("[WS] Out of memory for payload. Dropping.");
                client.stop();
                return "";
            }
            if (!readExactBytes(client, payloadBuf, (size_t)payloadLen, 150)) {
                Serial.println("[WS] Failed to read full payload within deadline. Dropping.");
                free(payloadBuf);
                client.stop();
                return "";
            }
            // Unmask payload
            for (size_t i = 0; i < (size_t)payloadLen; i++) {
                payloadBuf[i] ^= mask[i % 4];
            }
        }

        // Handle Control Frames without breaking fragmented text assembly
        if (opcode == 0x08) { // Connection Close
            Serial.println("[WS] Received Close frame.");
            if (payloadBuf) free(payloadBuf);
            client.stop();
            return "CLOSE";
        }
        if (opcode == 0x09) { // Ping -> Send Pong
            sendWsPong(client, payloadBuf, (size_t)payloadLen);
            if (payloadBuf) free(payloadBuf);
            if (!inFragmentedMessage) {
                return "PING";
            }
            continue;
        }
        if (opcode == 0x0A) { // Pong -> Ignore
            if (payloadBuf) free(payloadBuf);
            if (!inFragmentedMessage) {
                return "PONG";
            }
            continue;
        }

        // Handle Data Frames (0x01 = Text, 0x00 = Continuation)
        if (opcode == 0x01 || (opcode == 0x00 && inFragmentedMessage)) {
            if (opcode == 0x01 && inFragmentedMessage) {
                Serial.println("[WS] Protocol error: new text frame before fragment complete. Dropping.");
                if (payloadBuf) free(payloadBuf);
                client.stop();
                return "";
            }

            if (payloadBuf && payloadLen > 0) {
                assembledText.concat((const char*)payloadBuf, (unsigned int)payloadLen);
            }
            if (payloadBuf) free(payloadBuf);

            if (fin) {
                return assembledText;
            } else {
                inFragmentedMessage = true;
                continue;
            }
        } else {
            Serial.printf("[WS] Unsupported or unexpected opcode 0x%02X. Dropping.\n", opcode);
            if (payloadBuf) free(payloadBuf);
            client.stop();
            return "";
        }
    }

    return assembledText;
}

// FW-07: a handshake is read a little on every pass of loop() instead of in one blocking loop of up to 2 s, so a connection that sends
// nothing (a port scan, `nc <box> 81`) cannot stall coin handling. One handshake at a time; a second client waits in the server's backlog.
// (a pointer, deleted after routing: the connection then lives exactly as the local `newClient` used to, and its socket is closed by
// the same stop() calls as before, not held open by a second long-lived copy)
static WiFiClient* hsClient = nullptr;
static String hsRequest, hsSecKey, hsLine;
static bool hsActive = false;
static unsigned long hsStartMs = 0;

// True when the headers are complete (a blank line), a read error or a too long line ends it early with what was read.
static bool pumpHandshake() {
    while (hsClient->connected() && hsClient->available()) {
        int c = hsClient->read();
        if (c < 0) break;
        if (c != '\n') {
            if (hsLine.length() < 512) hsLine += (char)c;
            continue;
        }
        String line = hsLine;
        hsLine = "";
        if (hsRequest.length() == 0) hsRequest = line;
        line.trim();
        String lowerLine = line;
        lowerLine.toLowerCase();
        if (lowerLine.startsWith("sec-websocket-key:")) {
            hsSecKey = line.substring(18);
            hsSecKey.trim();
        }
        if (line.length() == 0) return true; // Blank line signals end of headers
    }
    return false;
}

// The rest of a handshake once its request line and headers are read: route it, check the phone, and arm the coin slot.
static void routeWebSocketHandshake(WiFiClient& newClient, const String& request, const String& secKey) {
    // Extract URI Path from HTTP Request line (e.g., "GET /ws/coinslot?session_id=... HTTP/1.1")
    String reqPath = "";
    int firstSpace = request.indexOf(' ');
    if (firstSpace != -1) {
        int secondSpace = request.indexOf(' ', firstSpace + 1);
        String fullUri =
            (secondSpace != -1) ? request.substring(firstSpace + 1, secondSpace) : request.substring(firstSpace + 1);
        int qMark = fullUri.indexOf('?');
        reqPath = (qMark != -1) ? fullUri.substring(0, qMark) : fullUri;
    }
    reqPath.trim();

    // Strict Endpoint Routing:
    // 1. Controller endpoints: /coinslot or /ws/coinslot (never registers to trackedDevices or pairing queue)
    if (reqPath == "/coinslot" || reqPath == "/ws/coinslot") {
        handleControllerWebSocketHandshake(newClient, request, secKey);
        return;
    }

    // 2. PisoPhone Terminal endpoints: must target /ws (or /ws/terminal)
    if (reqPath != "/ws" && reqPath != "/ws/terminal" && reqPath != "/") {
        Serial.printf("[-] WS Rejected: Unknown endpoint '%s'\n", reqPath.c_str());
        newClient.print("HTTP/1.1 404 Not Found\r\n\r\nInvalid WebSocket Endpoint");
        newClient.stop();
        return;
    }

    String reqDeviceId = extractUrlParam(request, "device_id=");
    String tsStr = extractUrlParam(request, "ts=");
    String sig = extractUrlParam(request, "sig=");
    reqDeviceId.trim();
    tsStr.trim();
    sig.trim();

    if (reqDeviceId.length() == 0 || tsStr.length() == 0 || sig.length() == 0 || secKey.length() == 0) {
        newClient.print("HTTP/1.1 400 Bad Request\r\n\r\nMissing auth/WebSocket headers");
        newClient.stop();
        return;
    }

    // 1. Verify HMAC Signature
    if (getSharedSecret().length() > 0) {
        String expectedSig = calculateHMAC(reqDeviceId + ":" + tsStr, getSharedSecret());
        if (!signatureMatches(sig, expectedSig)) {
            Serial.printf("[-] WS Auth Failed for %s: Signature Mismatch\n", reqDeviceId.c_str());
            newClient.print("HTTP/1.1 403 Forbidden\r\n\r\nInvalid Signature");
            newClient.stop();
            return;
        }
    }

    // 1b. Freshness, then nonce recording: a captured handshake must not open the coin slot again later
    unsigned long long ts = strtoull(tsStr.c_str(), NULL, 10);
    if (getSharedSecret().length() > 0 && !checkReplayProtection(reqDeviceId, ts)) {
        Serial.printf("[-] WS Auth Failed for %s: stale or replayed timestamp\n", reqDeviceId.c_str());
        newClient.print("HTTP/1.1 403 Forbidden\r\n\r\nStale Timestamp");
        newClient.stop();
        return;
    }
    if (ts > 0) {
        recordDeviceNonce(reqDeviceId, ts);
    }

    // 1c. Verify Slot Expiration & Lockdown
    String clientIp = newClient.remoteIP().toString();
    int wsSlotIdx = findSlotIndexForDevice(reqDeviceId, clientIp);
    if (wsSlotIdx < 0) {
        updateDynamicDeviceList(reqDeviceId, clientIp);
        Serial.printf("[-] WS Mutex Rejected for %s (%s): Device is not paired to any slot on this ESP32\n",
                      reqDeviceId.c_str(), clientIp.c_str());
        newClient.print(
            "HTTP/1.1 423 Locked\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: 29\r\n\r\n{\"error\":\"SLOT_NOT_PAIRED\"}");
        delay(10);
        newClient.stop();
        return;
    }
    bool wsIsActive = isSlotActive(wsSlotIdx);
    if (!wsIsActive) {
        Serial.printf("[-] WS Mutex Rejected for %s: Slot Expired / Lockdown Active (Slot #%d)\n", reqDeviceId.c_str(),
                      phoneSlots[wsSlotIdx].slotNum);
        newClient.print(
            "HTTP/1.1 423 Locked\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: 26\r\n\r\n{\"error\":\"SLOT_EXPIRED\"}");
        delay(10);
        newClient.stop();
        return;
    }

    // 2. Hardware Mutex Check (Single-Client Lock)
    if (isCoinSlotBusy(reqDeviceId, CoinSlotOwnerType::PHONE)) {
        Serial.printf("[-] WS Mutex Rejected for %s: Slot BUSY with %s\n", reqDeviceId.c_str(),
                      getActiveCoinSessionId().c_str());
        newClient.print(
            "HTTP/1.1 409 Conflict\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: 23\r\n\r\n{\"event\":\"SLOT_BUSY\"}");
        delay(10);
        newClient.stop();
        return;
    }

    // The phone treats the upgrade as ready when it falls back from HTTP arming.
    if (!isPaymentStorageReady()) {
        newClient.print(
            "HTTP/1.1 503 Service Unavailable\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
            "{\"error\":\"STORAGE_UNAVAILABLE\"}");
        newClient.stop();
        return;
    }

    // Save the nonce and synchronize master clock.
    recordDeviceNonce(reqDeviceId, ts);
    if (ts > 0) updateMasterTime(ts, reqDeviceId);

    // 3. Complete RFC6455 Handshake
    String acceptKey = computeSecWebSocketAccept(secKey);
    String response = "HTTP/1.1 101 Switching Protocols\r\n";
    response += "Upgrade: websocket\r\n";
    response += "Connection: Upgrade\r\n";
    response += "Sec-WebSocket-Accept: " + acceptKey + "\r\n\r\n";

    newClient.print(response);
    newClient.setNoDelay(true);

    if (isWsConnected && wsClient.connected()) {
        wsClient.stop();
    }
    wsClient = newClient;
    isWsConnected = true;
    wsSessionDeviceId = reqDeviceId;

    bool reserved = reserveCoinSlot(
        reqDeviceId, CoinSlotOwnerType::PHONE, ARM_TTL,
        [](const String& devId, int pulses) { triggerUniversalCoinEvent(pulses, devId); },
        [](const String& devId, const char* reason) {
            if (isWsConnected && wsClient.connected()) {
                if (strcmp(reason, "TTL_EXPIRED") == 0 || strcmp(reason, "MAX_DURATION") == 0) {
                    sendWsText(wsClient, "{\"event\":\"TIMEOUT\"}");
                }
                wsClient.stop();
            }
            isWsConnected = false;
            wsSessionDeviceId = "";
        });

    if (!reserved) {
        sendWsText(wsClient, "{\"event\":\"ERROR\",\"reason\":\"SLOT_UNAVAILABLE\"}");
        wsClient.stop();
        isWsConnected = false;
        wsSessionDeviceId = "";
        Serial.printf("[-] WS reservation failed for %s after handshake.\n", reqDeviceId.c_str());
        return;
    }

    diagCount(DiagCounter::WsConnects);
    diagLog("[⚡ WS Port 81] WebSocket ARMED securely for %s (TTL: %lu s)\n", reqDeviceId.c_str(), ARM_TTL / 1000);
    sendWsText(wsClient, "{\"event\":\"ARMED\"}");
}

void processWebSocketServer() {
    if (!hsActive && wsServer.hasClient()) {
        WiFiClient accepted = wsServer.available();
        if (accepted) {
            hsClient = new WiFiClient(accepted);
            hsClient->setTimeout(500);
            hsRequest = "";
            hsSecKey = "";
            hsLine = "";
            hsStartMs = millis();
            hsActive = true;
        }
    }
    if (hsActive) {
        bool complete = pumpHandshake();
        if (complete || !hsClient->connected() || millis() - hsStartMs >= 2000) {
            hsActive = false;
            WiFiClient* done = hsClient;
            hsClient = nullptr;
            routeWebSocketHandshake(*done, hsRequest, hsSecKey);
            delete done;
        }
    }

    // Process active WebSocket client frames or disconnection
    if (isWsConnected) {
        String boundDevId = wsSessionDeviceId;
        if (!wsClient.connected()) {
            diagLog("[*] WS Client %s disconnected.\n", boundDevId.c_str());
            isWsConnected = false;
            wsSessionDeviceId = "";
            // Only release if the session arming TTL is no longer active
            if (!isCoinSlotArmed()) {
                releaseCoinSlot(boundDevId, CoinSlotOwnerType::PHONE, false);
            }
            return;
        }

        if (wsClient.available()) {
            String frameText = readWsText(wsClient);
            if (frameText.length() > 0) {
                // Pong replies come from the phone's WebSocket stack even when the app is
                // abandoned, so they must not keep the slot armed.
                if (frameText != "PING" && frameText != "PONG" && frameText != "CLOSE" && frameText != "DONE") {
                    refreshCoinSlotTtl(boundDevId, CoinSlotOwnerType::PHONE, ARM_TTL);
                }

                StaticJsonDocument<pushparams::kAckDocBytes>
                    ackDoc; // FW-13: the largest legal ACK is more than 256 bytes
                DeserializationError ackErr = deserializeJson(ackDoc, frameText);
                if (!ackErr && String(ackDoc["event"] | "") == "ACK") {
                    String ackDevId = String(ackDoc["device_id"] | "");
                    String ackTxId = String(ackDoc["tx_id"] | "");
                    String ackSig = String(ackDoc["v_sig"] | "");
                    String ackTs = String(ackDoc["ts"] | "");
                    String ackPulses = String(ackDoc["amount"] | "1");

                    if (ackDevId.length() > 0 && ackTxId.length() > 0 && ackDevId == boundDevId) {
                        // Signed, like the HTTP ack: an ACK removes the coins from the retry queue for good.
                        bool sigValid = getSharedSecret().length() == 0;
                        if (!sigValid && ackSig.length() > 0 && ackTs.length() > 0) {
                            String expectedSig = calculateHMAC(
                                "v1:" + ackDevId + ":" + ackTxId + ":" + ackPulses + ":" + ackTs, getSharedSecret());
                            sigValid = signatureMatches(ackSig, expectedSig);
                        }
                        if (!sigValid) {
                            Serial.printf("[⚡ WS Port 81] Rejected ACK for '%s': missing or invalid signature\n",
                                          ackTxId.c_str());
                        }
                        if (sigValid && acknowledgePhonePayment(ackDevId, ackTxId) == PhonePaymentAck::Settled) {
                            Serial.printf("[⚡ WS Port 81] Durable phone ACK accepted for tx_id='%s' (device: %s)\n",
                                          ackTxId.c_str(), ackDevId.c_str());
                        }
                    } else {
                        Serial.printf("[⚡ WS Port 81] Rejected mismatched ACK: dev='%s' vs bound='%s'\n",
                                      ackDevId.c_str(), boundDevId.c_str());
                    }
                }
            }
            if (frameText == "DONE" || frameText == "CLOSE") {
                Serial.printf("[⚡ WS Port 81] 'DONE' received for %s. Requesting slot release.\n", boundDevId.c_str());
                releaseCoinSlot(boundDevId, CoinSlotOwnerType::PHONE, false);
                return;
            }
        } else {
            // Actively ping client every 3 seconds to detect socket disconnect promptly
            static unsigned long lastPhoneWsPingMs = 0;
            if (millis() - lastPhoneWsPingMs >= 3000) {
                lastPhoneWsPingMs = millis();
                uint8_t pingFrame[2] = {0x89, 0x00};
                if (wsClient.write(pingFrame, 2) != 2) {
                    Serial.printf("[*] WS Client %s ping write failed. Releasing.\n", boundDevId.c_str());
                    wsClient.stop();
                    isWsConnected = false;
                    wsSessionDeviceId = "";
                    releaseCoinSlot(boundDevId, CoinSlotOwnerType::PHONE, false);
                    return;
                }
            }
        }
    }

    // Process active Controller WebSocket connection
    processControllerWebSocket();
}
