// Durable queue of coin payments that the phone (or controller) has not acknowledged yet.
// A coin is enqueued the moment it is detected, persisted to NVS, pushed to the target, and then
// retried every 10 s until acknowledged or expired. Arming is refused while storage is unwritable or
// the queue is nearly full, so a coin is never accepted that cannot be recorded.

#include "PaymentQueueManager.h"
#include "PaymentQueueRestore.h"
#if PISO_HAS_PHONES
#include "WebServerAccounts.h"
#include "ControllerWebSocket.h"
#endif
#include "DeviceNetwork.h"
#include "Config.h"
#include "Diagnostics.h"
#include "CoinSlotManager.h"
#include "HardwareManager.h"
#include "RestartGuard.h"
#include "IdleCoin.h"
#include "OrphanLedger.h"
#include "OrphanPayments.h"

#include <Preferences.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const int MAX_PAYMENT_QUEUE_SIZE = PAYMENT_QUEUE_SLOTS;
static const unsigned long RETRY_INTERVAL_MS = 10000;
// A record the target never acknowledges (phone unpaired, replaced or factory reset) would
// otherwise be retried forever, and enough of them block all arming via isPaymentQueueFull().
static const uint64_t PAYMENT_TTL_MS = 24ULL * 60ULL * 60ULL * 1000ULL;
static const uint64_t PAYMENT_TTL_UNDER_PRESSURE_MS = 30ULL * 60ULL * 1000ULL;

static PaymentRecord paymentQueue[MAX_PAYMENT_QUEUE_SIZE];
static bool paymentSlotUsed[MAX_PAYMENT_QUEUE_SIZE] = {false};
static bool paymentSlotPersisted[MAX_PAYMENT_QUEUE_SIZE] = {false};
static unsigned long lastPersistAttemptMs[MAX_PAYMENT_QUEUE_SIZE] = {0};
static uint8_t persistRetryCount[MAX_PAYMENT_QUEUE_SIZE] = {0};
static unsigned long lastDispatchMs[MAX_PAYMENT_QUEUE_SIZE] = {0};
static unsigned long firstSeenMs[MAX_PAYMENT_QUEUE_SIZE] = {0};
static int activePaymentCount = 0;
static SemaphoreHandle_t paymentQueueMutex = nullptr;
static bool paymentQueueRestored = false;
static bool paymentStorageReady = false;
static unsigned long lastRestoreAttemptMs = 0;
static uint32_t restoreFailures = 0;
// IDF may invalidate an unreadable entry internally. Once seen, it cannot become a free slot on a cold retry.
static uint32_t observedPaymentKeys = 0;

static String recordKey(int index) {
    char key[8];
    snprintf(key, sizeof(key), "rec_%02d", index);
    return String(key);
}

// The code the queue keeps for an owner type: 1 = PHONE, 2 = CONTROLLER, 3 = GATEWAY.
static uint8_t ownerCodeOf(CoinSlotOwnerType ownerType) {
#if PISO_HAS_PHONES
    if (ownerType == CoinSlotOwnerType::CONTROLLER) return 2;
#endif
#if PISO_HAS_GATEWAY
    if (ownerType == CoinSlotOwnerType::GATEWAY) return 3;
#endif
    return 1;
}

static bool knownOwnerType(CoinSlotOwnerType ownerType) {
#if PISO_HAS_PHONES
    if (ownerType == CoinSlotOwnerType::PHONE || ownerType == CoinSlotOwnerType::CONTROLLER) return true;
#endif
#if PISO_HAS_GATEWAY
    if (ownerType == CoinSlotOwnerType::GATEWAY) return true;
#endif
    return false;
}

static bool knownOwnerCode(uint8_t code) {
#if PISO_HAS_PHONES
    if (code == 1 || code == 2) return true;
#endif
#if PISO_HAS_GATEWAY
    if (code == 3) return true;
#endif
    return false;
}

static bool validRecord(const PaymentRecord& rec) {
    return rec.magic == PAYMENT_RECORD_MAGIC && rec.txId[0] != '\0' && rec.targetId[0] != '\0' && rec.pulses > 0 &&
           memchr(rec.txId, '\0', sizeof(rec.txId)) && memchr(rec.targetId, '\0', sizeof(rec.targetId)) &&
           knownOwnerCode(rec.ownerType) && (rec.paymentCard() == 0 || rec.creditSeconds > 0);
}

static bool persistRecord(int index, const PaymentRecord& rec) {
    Preferences storage;
    if (!storage.begin("pay_queue", false)) return false;
    String key = recordKey(index);
    size_t written = storage.putBytes(key.c_str(), &rec, sizeof(rec));
    storage.end();
    return written == sizeof(rec);
}

static bool eraseRecord(int index) {
    nvs_handle_t storage;
    if (nvs_open("pay_queue", NVS_READWRITE, &storage) != ESP_OK) return false;
    String key = recordKey(index);
    esp_err_t status = nvs_erase_key(storage, key.c_str());
    if (status == ESP_OK || status == ESP_ERR_NVS_NOT_FOUND) status = nvs_commit(storage);
    nvs_close(storage);
    return status == ESP_OK;
}

static void resetSlotLocked(int index) {
    memset(&paymentQueue[index], 0, sizeof(PaymentRecord));
    if (paymentSlotUsed[index]) activePaymentCount--;
    paymentSlotUsed[index] = false;
    paymentSlotPersisted[index] = false;
    lastPersistAttemptMs[index] = 0;
    persistRetryCount[index] = 0;
    lastDispatchMs[index] = 0;
    firstSeenMs[index] = 0;
}

static void lockQueue() {
    if (paymentQueueMutex != nullptr) xSemaphoreTake(paymentQueueMutex, portMAX_DELAY);
}

static void unlockQueue() {
    if (paymentQueueMutex != nullptr) xSemaphoreGive(paymentQueueMutex);
}

static void logRestoreFailure(const char* reason, int slot = -1) {
    if (++restoreFailures == 1 || restoreFailures % 60 == 0) {
        diagLog("[PAY QUEUE] Restore failed (%s, slot %d). Payments paused until recovery.\n", reason, slot);
    }
}

// get_used_entry_count propagates page read errors. It also lets us distinguish a genuinely empty
// namespace from IDF 4's null iterator on an allocation failure.
static esp_err_t listPaymentKeys(nvs_handle_t storage, uint32_t& mask) {
    size_t entries = 0;
    esp_err_t status = nvs_get_used_entry_count(storage, &entries);
    if (status != ESP_OK || entries == 0) return status;
    nvs_iterator_t it = nvs_entry_find("nvs", "pay_queue", NVS_TYPE_ANY);
    if (!it) return ESP_FAIL;
    while (it) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        int slot = payrestore::slotIndex(info.key);
        if (slot >= 0) mask |= 1UL << slot;
        it = nvs_entry_next(it); // IDF 4 releases the iterator at the end
    }
    return ESP_OK;
}

void initPaymentQueue() {
    lastRestoreAttemptMs = millis();
    if (paymentQueueMutex == nullptr) paymentQueueMutex = xSemaphoreCreateMutex();
    if (paymentQueueMutex == nullptr) {
        logRestoreFailure("no queue mutex");
        return;
    }
    lockQueue();
    if (paymentQueueRestored) {
        unlockQueue();
        return;
    }
    nvs_handle_t storage;
    esp_err_t status = nvs_open("pay_queue", NVS_READWRITE, &storage); // also opens a fresh namespace on first boot
    if (status != ESP_OK) {
        unlockQueue();
        logRestoreFailure(esp_err_to_name(status));
        return;
    }
    int failedSlot = -1;
    status = listPaymentKeys(storage, observedPaymentKeys);
    auto read = [&](size_t i, PaymentRecord& rec) {
        char key[8];
        snprintf(key, sizeof(key), "rec_%02u", (unsigned)i);
        uint32_t bit = 1UL << i;
        bool listed = (observedPaymentKeys & bit) != 0;
        size_t length = 0;
        status = nvs_get_blob(storage, key, nullptr, &length);
        bool valid = false;
        if (status == ESP_OK) {
            observedPaymentKeys |= bit;
            if (listed && length == sizeof(rec)) {
                status = nvs_get_blob(storage, key, &rec, &length);
                valid = status == ESP_OK && length == sizeof(rec) && validRecord(rec);
            }
        }
        auto result = payrestore::Read::Error;
        if (status == ESP_OK) result = payrestore::Read::Ok;
        if (status == ESP_ERR_NVS_NOT_FOUND) result = payrestore::Read::NotFound;
        return payrestore::classify(listed, result, valid);
    };
    // A page invalidated by a flash read fault can disappear from later key lookups.
    auto healthy = [&]() {
        nvs_stats_t stats;
        status = nvs_get_stats("nvs", &stats);
        return status == ESP_OK;
    };
    bool loaded = status == ESP_OK && payrestore::scan(paymentQueue, paymentSlotUsed, read, healthy, failedSlot);
    nvs_close(storage);
    if (!loaded) {
        unlockQueue();
        logRestoreFailure(status == ESP_OK ? "invalid payment record" : esp_err_to_name(status), failedSlot);
        return;
    }

    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; ++i) {
        if (!paymentSlotUsed[i]) continue;
        paymentSlotPersisted[i] = true;
        firstSeenMs[i] = millis();
        ++activePaymentCount;
    }
    paymentQueueRestored = true;
    paymentStorageReady = restoreFailures == 0; // a recovered store must pass the write probe before a new reservation
    int count = activePaymentCount;
    unlockQueue();
    diagLog("[PAY QUEUE] Restored queue with %d pending payment(s).\n", count);
}

bool isPaymentQueueRestored() {
    lockQueue();
    bool restored = paymentQueueRestored;
    unlockQueue();
    return restored;
}

bool isPaymentQueueFull() {
    lockQueue();
    // Reserve at least 2 slots for in-flight pulses so they can safely drain
    bool full = !paymentStorageReady || (activePaymentCount >= MAX_PAYMENT_QUEUE_SIZE - 2);
    unlockQueue();
    return full;
}

bool isPaymentStorageReady() {
    lockQueue();
    bool ready = paymentStorageReady;
    unlockQueue();
    return ready;
}

bool hasUnpersistedPayments() {
    lockQueue();
    bool unpersisted = false;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (paymentSlotUsed[i] && !paymentSlotPersisted[i]) {
            unpersisted = true;
            break;
        }
    }
    unlockQueue();
    return unpersisted;
}

int getPendingPaymentCount() {
    lockQueue();
    int count = paymentQueueRestored ? activePaymentCount : -1;
    unlockQueue();
    return count;
}

void recordIdleCoin(int pulses) {
    if (pulses <= 0) return;
    // A stray pulse train at an idle slot writes flash, so at most one record every 5 s (IdleCoin.h); the rest are only counted
    // in the log.
    static unsigned long lastMs = 0;
    if (!mayRecordIdleCoin(lastMs, millis())) {
        Serial.printf("[PAY QUEUE] %d pulse(s) at an idle slot, not recorded again within 5 s.\n", pulses);
        return;
    }
    lastMs = millis();
    // The coin may be real money that nothing is waiting for: write it down where the operator will see it (FW-06).
    orphanRecord(generateTxId("idle-").c_str(), "", ownerCodeOf(CoinSlotOwnerType::ANY), (uint32_t)pulses, 0, 0,
                 orphans::NOT_QUEUED);
}

bool canPerformRebootOrOta() {
    // FW-01: also not while a coin may be in flight (slot in use, or a pulse counted but not yet turned into a payment)
    if (!mayRestart(hasUnpersistedPayments(), getCoinSlotState() == CoinSlotState::IDLE, coinPulsesPeek())) {
        static unsigned long lastLogMs = 0; // the reset pin asks on every loop pass while it is held
        if (lastLogMs == 0 || millis() - lastLogMs > 2000) {
            lastLogMs = millis();
            Serial.println(
                "[PAY QUEUE] Reboot/OTA blocked: unpersisted transactions in RAM, or a coin may be in flight.");
        }
        return false;
    }
    return true;
}

bool enqueuePendingPayment(const String& txId, const String& targetId, int pulses, CoinSlotOwnerType ownerType,
                           int creditSeconds) {
    uint8_t ownerCode = ownerCodeOf(ownerType);
    size_t txIdLimit = ownerCode == 1 ? PaymentRecord::CARD_MARKER_INDEX : sizeof(PaymentRecord::txId);
    if (txId.length() == 0 || txId.length() >= txIdLimit || targetId.length() == 0 ||
        targetId.length() >= sizeof(((PaymentRecord*)0)->targetId) || pulses <= 0 || !knownOwnerType(ownerType)) {
        Serial.println("[PAY QUEUE] Rejected invalid payment record.");
        return false;
    }

    lockQueue();
    if (!paymentQueueRestored) {
        unlockQueue();
        return false;
    }
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (paymentSlotUsed[i] && String(paymentQueue[i].txId) == txId) {
            unlockQueue();
            return true;
        }
    }

#if PISO_HAS_GATEWAY
    // A gateway (router) window keeps ONE record, its running total: the router collects and acknowledges the whole
    // window at its end, so a record per coin filled the queue and refused (lost) every coin after about the 20th for a
    // customer paying with many small coins. Phones and controllers acknowledge each coin, so they keep one per coin.
    if (ownerType == CoinSlotOwnerType::GATEWAY) {
        for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
            if (!paymentSlotUsed[i] || paymentQueue[i].ownerType != 3 || targetId != paymentQueue[i].targetId) continue;
            paymentQueue[i].pulses += pulses;
            PaymentRecord total = paymentQueue[i];
            diagCount(DiagCounter::PaymentsQueued);
            if (!persistRecord(i, total)) {
                // the total stays in RAM and is written again with backoff, like a new record
                diagCount(DiagCounter::PersistFailures);
                paymentStorageReady = false;
                paymentSlotPersisted[i] = false;
                lastPersistAttemptMs[i] = millis();
                persistRetryCount[i] = 1;
                unlockQueue();
                diagLog("[PAY QUEUE] NVS write failed for the gateway total of '%s'. Retained in RAM.\n",
                        targetId.c_str());
                return true;
            }
            paymentSlotPersisted[i] = true;
            paymentStorageReady = true;
            unlockQueue();
            diagLog("[PAY QUEUE] Gateway window '%s' now holds %d pulse(s).\n", targetId.c_str(), total.pulses);
            return true;
        }
    }
#endif

    int freeIndex = -1;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (!paymentSlotUsed[i]) {
            freeIndex = i;
            break;
        }
    }
    if (freeIndex < 0) {
        unlockQueue();
        Serial.println("[PAY QUEUE] Cannot record payment: queue is full.");
        // The coin is in the box and cannot be remembered by the queue: write it down where the operator will see it.
        orphanRecord(txId.c_str(), targetId.c_str(), ownerCode, (uint32_t)pulses, (uint32_t)creditSeconds, 0,
                     orphans::NOT_QUEUED);
        return false;
    }

    PaymentRecord rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic = PAYMENT_RECORD_MAGIC;
    strncpy(rec.txId, txId.c_str(), sizeof(rec.txId) - 1);
    strncpy(rec.targetId, targetId.c_str(), sizeof(rec.targetId) - 1);
    rec.pulses = pulses;
    rec.creditSeconds = creditSeconds;
    rec.ownerType = ownerCode;
#if PISO_HAS_PHONES
    if (ownerType == CoinSlotOwnerType::PHONE) {
        rec.captureCard(creditSeconds > 0 ? accountCardForPayment(targetId) : 0);
    }
#endif
    rec.timestamp = getCurrentMasterTimeMs();

    // Retain in RAM under all conditions (never lose in-flight transactions or change tx_id)
    paymentQueue[freeIndex] = rec;
    paymentSlotUsed[freeIndex] = true;
    paymentSlotPersisted[freeIndex] = false;
    lastPersistAttemptMs[freeIndex] = millis();
    persistRetryCount[freeIndex] = 0;
    lastDispatchMs[freeIndex] = 0;
    firstSeenMs[freeIndex] = millis();
    activePaymentCount++;

    diagCount(DiagCounter::PaymentsQueued);

    // Attempt durable NVS flash persistence
    if (!persistRecord(freeIndex, rec)) {
        diagCount(DiagCounter::PersistFailures);
        paymentStorageReady = false;
        persistRetryCount[freeIndex] = 1;
        unlockQueue();
        diagLog("[PAY QUEUE] NVS write failed for tx_id='%s'. Retained in RAM; persistence will retry with backoff.\n",
                txId.c_str());
        return true;
    }

    paymentSlotPersisted[freeIndex] = true;
    paymentStorageReady = true;
    lastDispatchMs[freeIndex] = millis();
    unlockQueue();

    diagLog("[PAY QUEUE] Persisted tx_id='%s' for '%s' (%d pulse(s)).\n", txId.c_str(), targetId.c_str(), pulses);
    return true;
}

#if PISO_HAS_PHONES
static bool acknowledgeMatchingPayment(const String& txId, const String* sessionId, uint8_t requiredOwnerType) {
    if (txId.length() == 0) return false;

    lockQueue();
    int foundIndex = -1;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (!paymentSlotUsed[i] || String(paymentQueue[i].txId) != txId) continue;
        if (requiredOwnerType != 0 && paymentQueue[i].ownerType != requiredOwnerType) continue;
        if (sessionId != nullptr && String(paymentQueue[i].targetId) != *sessionId) continue;
        foundIndex = i;
        break;
    }
    if (foundIndex < 0) {
        unlockQueue();
        return false;
    }

    if (!eraseRecord(foundIndex)) {
        unlockQueue();
        Serial.printf("[PAY QUEUE] Failed to erase acknowledged tx_id='%s'.\n", txId.c_str());
        return false;
    }

    resetSlotLocked(foundIndex);
    unlockQueue();
    diagCount(DiagCounter::PaymentsAcked);
    diagLog("[PAY QUEUE] Acknowledged tx_id='%s'.\n", txId.c_str());
    return true;
}
#endif

#if PISO_HAS_PHONES
bool paymentQueueMayReferenceCard(uint32_t cardId) {
    lockQueue();
    bool referenced = !paymentQueueRestored;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE && !referenced; i++) {
        referenced = paymentSlotUsed[i] && paymentQueue[i].paymentCard() == cardId;
    }
    unlockQueue();
    return referenced;
}

PhonePaymentAck acknowledgePhonePayment(const String& deviceId, const String& txId, bool bankOnly) {
    if (deviceId.length() == 0 || txId.length() == 0) return PhonePaymentAck::NoMatch;
    if (!isPaymentQueueRestored()) return PhonePaymentAck::Retry;

    // All phone ACK sources run on the loop task. Copy the record so the SPIFFS save runs outside the queue lock.
    PaymentRecord rec;
    int slot = -1;
    bool persisted = false;
    lockQueue();
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (paymentSlotUsed[i] && paymentQueue[i].ownerType == 1 && txId == paymentQueue[i].txId &&
            deviceId == paymentQueue[i].targetId) {
            rec = paymentQueue[i];
            slot = i;
            persisted = paymentSlotPersisted[i];
            break;
        }
    }
    unlockQueue();
    if (slot < 0) return PhonePaymentAck::NoMatch;
    if (bankOnly && rec.paymentCard() == 0) return PhonePaymentAck::Retry;
    PhonePaymentAck ack = settlePhonePayment(
        rec, persisted,
        [slot, bankOnly](uint16_t cardId, const char* id, int seconds) {
            return savePhonePaymentCredit(slot, cardId, id, seconds, bankOnly);
        },
        [&] { return acknowledgeMatchingPayment(txId, &deviceId, 1); });
    if (ack == PhonePaymentAck::Settled && !rec.hasCardAttribution()) {
        diagLog("[PAY QUEUE] Legacy phone payment '%s' had no saved card attribution.\n", rec.txId);
    }
    return ack;
}

int getPendingPhonePaymentsJson(const String& deviceId, String& outJsonArray) {
    if (deviceId.length() == 0) return 0;
    if (!isPaymentQueueRestored()) return -1;
    lockQueue();
    int foundCount = 0;
    outJsonArray = "[";
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (paymentSlotUsed[i] && paymentQueue[i].ownerType == 1 &&
            (String(paymentQueue[i].targetId) == deviceId || strlen(paymentQueue[i].targetId) == 0)) {
            if (foundCount > 0) outJsonArray += ",";
            outJsonArray += "{\"tx_id\":\"" + String(paymentQueue[i].txId) + "\",";
            outJsonArray += "\"amount\":" + String(paymentQueue[i].pulses) + ",";
            outJsonArray += "\"seconds\":" + String(paymentQueue[i].creditSeconds) + "}";
            foundCount++;
        }
    }
    outJsonArray += "]";
    unlockQueue();
    return foundCount;
}

bool acknowledgeControllerPayment(const String& sessionId, const String& txId) {
    if (!isPaymentQueueRestored()) return false;
    return acknowledgeMatchingPayment(txId, &sessionId, 2);
}

void dispatchPendingControllerPayments(const String& sessionId) {
    if (sessionId.length() == 0 || !isPaymentQueueRestored()) return;

    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        PaymentRecord rec;
        bool matches = false;
        lockQueue();
        if (paymentSlotUsed[i] && paymentSlotPersisted[i] && paymentQueue[i].ownerType == 2 &&
            String(paymentQueue[i].targetId) == sessionId) {
            rec = paymentQueue[i];
            lastDispatchMs[i] = millis();
            matches = true;
        }
        unlockQueue();

        if (matches) {
            sendControllerPaymentEvent(sessionId, String(rec.txId), rec.pulses);
        }
    }
}
#endif

#if PISO_HAS_GATEWAY
int getPendingGatewayPulses(const String& targetId) {
    if (!isPaymentQueueRestored()) return -1;
    if (targetId.length() == 0) return 0;
    lockQueue();
    int total = 0;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (paymentSlotUsed[i] && paymentQueue[i].ownerType == 3 && String(paymentQueue[i].targetId) == targetId) {
            total += paymentQueue[i].pulses;
        }
    }
    unlockQueue();
    return total;
}

int acknowledgeGatewayPayments(const String& targetId) {
    if (!isPaymentQueueRestored()) return -1;
    if (targetId.length() == 0) return 0;
    int pulses = 0;
    lockQueue();
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (!paymentSlotUsed[i] || paymentQueue[i].ownerType != 3 || String(paymentQueue[i].targetId) != targetId) {
            continue;
        }
        if (!eraseRecord(i)) continue; // keep it queued if flash refuses; the gateway can ack again
        pulses += paymentQueue[i].pulses;
        resetSlotLocked(i);
        diagCount(DiagCounter::PaymentsAcked);
    }
    unlockQueue();
    return pulses;
}
#endif

int clearPaymentQueue(bool recordOrphans) {
    if (!isPaymentQueueRestored()) return -1;
    lockQueue();
    if (recordOrphans) {
        // Write every payment down first. If one cannot be written, nothing is removed: a payment is never dropped untraced.
        unsigned long now = millis();
        for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
            if (!paymentSlotUsed[i]) continue;
            uint32_t ageS = (uint32_t)((now - firstSeenMs[i]) / 1000UL);
            if (!orphanRecord(paymentQueue[i].txId, paymentQueue[i].targetId, paymentQueue[i].ownerType,
                              (uint32_t)paymentQueue[i].pulses, (uint32_t)paymentQueue[i].creditSeconds, ageS,
                              orphans::CLEARED_BY_ADMIN)) {
                unlockQueue();
                Serial.println(
                    "[PAY QUEUE] Clear refused: a payment could not be written to the orphaned-payments ledger.");
                return -1;
            }
        }
    }
    int cleared = activePaymentCount;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        resetSlotLocked(i);
    }
    activePaymentCount = 0;
    Preferences storage;
    if (storage.begin("pay_queue", false)) {
        storage.clear();
        storage.end();
        paymentStorageReady = true;
    }
    unlockQueue();
    Serial.printf("[PAY QUEUE] Cleared %d pending payment(s).\n", cleared);
    return cleared;
}

static void evictExpiredPayments(unsigned long now) {
    uint64_t masterNow = getCurrentMasterTimeMs();
    lockQueue();
    const bool underPressure = activePaymentCount >= MAX_PAYMENT_QUEUE_SIZE - 2;
    uint64_t ttl = underPressure ? PAYMENT_TTL_UNDER_PRESSURE_MS : PAYMENT_TTL_MS;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        if (!paymentSlotUsed[i]) continue;
        // Uptime age resets on reboot, so also use the master-clock age when both are known.
        uint64_t age = (uint64_t)(now - firstSeenMs[i]);
        uint64_t recTs = paymentQueue[i].timestamp;
        if (masterNow > 0 && recTs > 0 && masterNow > recTs && masterNow - recTs > age) {
            age = masterNow - recTs;
        }
        if (age < ttl) continue;
        // Write the payment down for the operator BEFORE dropping it. If that fails it stays queued and is tried again in a
        // minute, so a payment never disappears without a trace.
        if (!orphanRecord(paymentQueue[i].txId, paymentQueue[i].targetId, paymentQueue[i].ownerType,
                          (uint32_t)paymentQueue[i].pulses, (uint32_t)paymentQueue[i].creditSeconds,
                          (uint32_t)(age / 1000ULL),
                          underPressure ? orphans::EXPIRED_UNDER_PRESSURE : orphans::EXPIRED)) {
            continue;
        }
        if (paymentSlotPersisted[i] && !eraseRecord(i)) continue;
        diagLog("[PAY QUEUE] Evicted unacknowledged tx_id='%s' for '%s' (%d pulse(s)) after %llu s.\n",
                paymentQueue[i].txId, paymentQueue[i].targetId, paymentQueue[i].pulses, age / 1000ULL);
        resetSlotLocked(i);
        diagCount(DiagCounter::PaymentsEvicted);
    }
    unlockQueue();
}

// paymentStorageReady drops to false when an NVS write fails. It used to be restored only when a
// still-queued record later persisted, so if that record was acknowledged or evicted first the
// flag stayed false for good and every arm request was refused until a reboot. This probes the
// storage with a tiny write and restores the flag as soon as flash accepts writes again.
static void probePaymentStorage(unsigned long now) {
    static unsigned long lastProbeMs = 0;
    static uint32_t failedProbes = 0;
    if (now - lastProbeMs < 5000UL) return;

    lockQueue();
    bool needProbe = !paymentStorageReady;
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE && needProbe; i++) {
        // Records that are still waiting for persistence recover the flag themselves.
        if (paymentSlotUsed[i] && !paymentSlotPersisted[i]) needProbe = false;
    }
    unlockQueue();
    if (!needProbe) return;
    lastProbeMs = now;

    Preferences storage;
    bool ok = storage.begin("pay_queue", false);
    if (ok) {
        ok = storage.putUInt("probe", (uint32_t)now) > 0;
        if (ok) storage.remove("probe");
        storage.end();
    }
    if (ok) {
        lockQueue();
        paymentStorageReady = true;
        unlockQueue();
        diagLog("[PAY QUEUE] Payment storage recovered after %u failed probe(s); arming re-enabled.\n",
                (unsigned)failedProbes);
        failedProbes = 0;
    } else if (++failedProbes == 1 || failedProbes % 60 == 0) {
        diagLog("[PAY QUEUE] Payment storage still unwritable (probe failure #%u); arming stays disabled. "
                "Check NVS space.\n",
                (unsigned)failedProbes);
    }
}

void processPendingPaymentRetries() {
    unsigned long now = millis();
    if (!isPaymentQueueRestored()) {
        if (now - lastRestoreAttemptMs < 5000UL) return;
        initPaymentQueue();
        if (!isPaymentQueueRestored()) return;
        now = millis(); // restored records have firstSeenMs from the just-completed scan
    }
    probePaymentStorage(now);

    static unsigned long lastEvictionCheckMs = 0;
    if (now - lastEvictionCheckMs >= 60000UL) {
        lastEvictionCheckMs = now;
        evictExpiredPayments(now);
    }

    // 1. Retry unpersisted records in RAM with exponential backoff
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        PaymentRecord rec;
        bool needPersist = false;
        int currentAttempt = 0;

        lockQueue();
        if (paymentSlotUsed[i] && !paymentSlotPersisted[i]) {
            uint8_t count = persistRetryCount[i] > 5 ? 5 : persistRetryCount[i];
            unsigned long backoffMs = 1000UL << count; // 1s, 2s, 4s, 8s, 16s, 32s
            if ((long)(now - (lastPersistAttemptMs[i] + backoffMs)) >= 0) {
                rec = paymentQueue[i];
                lastPersistAttemptMs[i] = now;
                currentAttempt = persistRetryCount[i] + 1;
                needPersist = true;
            }
        }
        unlockQueue();

        if (needPersist) {
            Serial.printf("[PAY QUEUE] Retrying NVS persistence for tx_id='%s' (attempt %d)...\n", rec.txId,
                          currentAttempt);
            if (persistRecord(i, rec)) {
                lockQueue();
                paymentSlotPersisted[i] = true;
                paymentStorageReady = true;
                lastDispatchMs[i] = millis();
                unlockQueue();
                Serial.printf("[PAY QUEUE] NVS persistence recovered for tx_id='%s'.\n", rec.txId);
            } else {
                lockQueue();
                if (persistRetryCount[i] < 10) persistRetryCount[i]++;
                unlockQueue();
                Serial.printf("[PAY QUEUE] Persistence retry failed for tx_id='%s'. Retained in RAM.\n", rec.txId);
            }
        }
    }

    // 2. Dispatch / retry only durably persisted records
    for (int i = 0; i < MAX_PAYMENT_QUEUE_SIZE; i++) {
        PaymentRecord rec;
        bool shouldDispatch = false;

        lockQueue();
        if (paymentSlotUsed[i] && paymentSlotPersisted[i] &&
            (lastDispatchMs[i] == 0 || (long)(now - (lastDispatchMs[i] + RETRY_INTERVAL_MS)) >= 0)) {
            rec = paymentQueue[i];
            lastDispatchMs[i] = now;
            shouldDispatch = true;
        }
        unlockQueue();

        if (!shouldDispatch) continue;
#if PISO_HAS_PHONES
        if (rec.ownerType == 2) {
            sendControllerPaymentEvent(String(rec.targetId), String(rec.txId), rec.pulses);
        } else if (rec.ownerType == 1) {
            retryPhonePayment(String(rec.targetId), rec.pulses, rec.creditSeconds, String(rec.txId));
        }
#endif
    }
}
