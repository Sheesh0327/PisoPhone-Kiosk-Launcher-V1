#include "GatewaySessionStore.h"
#include "CoinSlotManager.h"
#include "Config.h"
#include "Diagnostics.h"
#include "HardwareManager.h"
#include "RestartGuard.h"

using sessionstore::RestoreRead;

static constexpr uint32_t RESTORE_LOG_INTERVAL_MS = 60000;

bool NvsPreferencesStore::beginRestore(uint32_t& presentKeys) {
    restoreError_ = nvs_open(sessionstore::NVS_PAY_NAMESPACE, NVS_READWRITE, &restoreHandle_);
    if (restoreError_ != ESP_OK) return false;

    size_t usedEntries = 0;
    restoreError_ = nvs_get_used_entry_count(restoreHandle_, &usedEntries);
    if (restoreError_ != ESP_OK) {
        endRestore();
        return false;
    }
    if (usedEntries == 0) return true;

    // IDF 4.4 typed lookups may return NOT_FOUND for a present key of another type.
    // Capture presence once so an unreadable value never becomes an available slot or zero counter.
    nvs_iterator_t entry = nvs_entry_find(NVS_DEFAULT_PART_NAME, sessionstore::NVS_PAY_NAMESPACE, NVS_TYPE_ANY);
    if (entry == nullptr) {
        restoreError_ = ESP_ERR_INVALID_RESPONSE;
        endRestore();
        return false;
    }
    for (; entry != nullptr; entry = nvs_entry_next(entry)) {
        nvs_entry_info_t info{};
        nvs_entry_info(entry, &info);
        if (std::strcmp(info.key, sessionstore::KEY_LIFE_PULSES) == 0) {
            presentKeys |= sessionstore::LIFE_PULSES_BIT;
        } else if (std::strlen(info.key) == 6 && std::strncmp(info.key, "rec_", 4) == 0 && info.key[4] >= '0' &&
                   info.key[4] <= '9' && info.key[5] >= '0' && info.key[5] <= '9') {
            int index = (info.key[4] - '0') * 10 + (info.key[5] - '0');
            if (index < sessionstore::MAX_SLOTS) presentKeys |= 1UL << index;
        }
    }
    return true;
}

bool NvsPreferencesStore::finishRestore() {
    // A flash error during enumeration or a typed read can invalidate an NVS page.
    // The getters can then skip that page, while the partition stats report its error.
    nvs_stats_t stats{};
    restoreError_ = nvs_get_stats(NVS_DEFAULT_PART_NAME, &stats);
    endRestore();
    return restoreError_ == ESP_OK;
}

RestoreRead NvsPreferencesStore::restoreReadResult(esp_err_t result) {
    if (result == ESP_OK) return RestoreRead::Ok;
    if (result == ESP_ERR_NVS_NOT_FOUND) return RestoreRead::Missing;
    restoreError_ = result;
    return RestoreRead::Error;
}

RestoreRead NvsPreferencesStore::readRestoreLifetime(uint32_t& value) {
    return restoreReadResult(nvs_get_u32(restoreHandle_, sessionstore::KEY_LIFE_PULSES, &value));
}

RestoreRead NvsPreferencesStore::readRestoreRecord(int index, sessionstore::SessionRecord& record) {
    char key[8];
    sessionstore::GatewaySessionStore<NvsPreferencesStore>::slotKey(index, key, sizeof(key));
    size_t length = 0;
    esp_err_t result = nvs_get_blob(restoreHandle_, key, nullptr, &length);
    if (result == ESP_OK && length == sizeof(record)) result = nvs_get_blob(restoreHandle_, key, &record, &length);
    if (result == ESP_OK && length != sizeof(record)) result = ESP_ERR_NVS_INVALID_LENGTH;
    return restoreReadResult(result);
}

void NvsPreferencesStore::reportRestoreFailure(uint32_t nowMs, const char* key, const char* reason) {
    if (hasReportedRestoreFailure_ && uint32_t(nowMs - lastRestoreReportMs_) < RESTORE_LOG_INTERVAL_MS) return;
    hasReportedRestoreFailure_ = true;
    lastRestoreReportMs_ = nowMs;
    if (reason == nullptr) reason = restoreReadError();
    diagLog("[PAY QUEUE] Restore blocked at '%s' (%s). Payments paused.\n", key, reason);
}

static NvsPreferencesStore nvsPayStore;
static sessionstore::GatewaySessionStore<NvsPreferencesStore> storeInstance(nvsPayStore);

void initGatewaySessionStore() {
    if (storeInstance.init((uint32_t)millis())) {
        Serial.printf("[PAY QUEUE] Ready with %d pending session(s), life_pulses=%u.\n", storeInstance.activeCount(),
                      (unsigned)storeInstance.lifetimePulses());
    }
}

sessionstore::GatewaySessionStore<NvsPreferencesStore>& gatewayStore() {
    return storeInstance;
}

bool isPaymentStorageReady() {
    return storeInstance.isStorageReady();
}

bool isPaymentQueueRestored() {
    return storeInstance.isRestored();
}

bool hasUnpersistedPayments() {
    return storeInstance.hasUnpersisted();
}

int getPendingPaymentCount() {
    return storeInstance.activeCount();
}

bool canPerformRebootOrOta() {
    if (!mayRestart(hasUnpersistedPayments(), getCoinSlotState() == CoinSlotState::IDLE, coinPulsesPeek())) {
        static unsigned long lastLogMs = 0;
        if (lastLogMs == 0 || millis() - lastLogMs > 2000) {
            lastLogMs = millis();
            Serial.println(
                "[PAY QUEUE] Reboot/OTA blocked: unpersisted transactions in RAM, or a coin may be in flight.");
        }
        return false;
    }
    return true;
}

void processGatewaySessionStore() {
    String active = getActiveCoinSessionId();
    bool wasRestored = storeInstance.isRestored();
    storeInstance.tick((uint32_t)millis(), getCurrentMasterTimeMs(), std::string(active.c_str()));
    if (!wasRestored && storeInstance.isRestored()) {
        diagLog("[PAY QUEUE] Recovered %d pending session(s), life_pulses=%u, storage writable=%s.\n",
                storeInstance.activeCount(), (unsigned)storeInstance.lifetimePulses(),
                storeInstance.isStorageReady() ? "yes" : "no");
    }
}
