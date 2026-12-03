// Host test for GatewaySessionStore.h: pulse accumulation, immediate life_pulses write,
// ack refusal while ARMED/DRAINING, NVS erase failure (ACK_INCOMPLETE), re-arming when 16/16
// slots full, dual-clock NTP jump safety, TTL eviction, write retry + probeStorage recovery,
// and factory-reset preservation.

#include "../include/GatewaySessionStore.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace sessionstore;

static int failures = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            failures++;                                                                                                \
            printf("FAIL line %d: %s\n", __LINE__, #c);                                                                \
        }                                                                                                              \
    } while (0)

struct MockNvs {
    std::map<std::string, std::map<std::string, std::vector<uint8_t>>> namespaces;
    std::map<std::string, std::map<std::string, uint32_t>> ulongs;
    std::string activeNs;
    bool open = false;

    bool failBegin = false;
    bool failFinishRestore = false;
    int failWrites = 0;
    bool failRemove = false;
    std::string failReadKey;
    std::string reportedKey;
    std::string reportedReason;
    int restoreAttempts = 0;

    bool begin(const char* ns, bool) {
        if (failBegin) return false;
        activeNs = ns;
        open = true;
        return true;
    }

    void end() { open = false; }

    bool beginRestore(uint32_t& presentKeys) {
        restoreAttempts++;
        if (!begin(NVS_PAY_NAMESPACE, false)) return false;
        if (isKey(KEY_LIFE_PULSES)) presentKeys |= LIFE_PULSES_BIT;
        for (int i = 0; i < MAX_SLOTS; i++) {
            char key[8];
            GatewaySessionStore<MockNvs>::slotKey(i, key, sizeof(key));
            if (isKey(key)) presentKeys |= 1UL << i;
        }
        return true;
    }

    void endRestore() { end(); }

    bool finishRestore() {
        endRestore();
        return !failFinishRestore;
    }

    const char* restoreReadError() const { return "storage read failed"; }

    void reportRestoreFailure(uint32_t, const char* key, const char* reason) {
        reportedKey = key;
        reportedReason = reason != nullptr ? reason : restoreReadError();
    }

    RestoreRead readRestoreRecord(int index, SessionRecord& record) {
        char key[8];
        GatewaySessionStore<MockNvs>::slotKey(index, key, sizeof(key));
        if (!open || failReadKey == key) return RestoreRead::Error;
        auto it = namespaces[activeNs].find(key);
        if (it == namespaces[activeNs].end()) return RestoreRead::Missing;
        if (it->second.size() != sizeof(record)) return RestoreRead::Error;
        std::memcpy(&record, it->second.data(), sizeof(record));
        return RestoreRead::Ok;
    }

    RestoreRead readRestoreLifetime(uint32_t& value) {
        if (!open || failReadKey == KEY_LIFE_PULSES) return RestoreRead::Error;
        auto it = ulongs[activeNs].find(KEY_LIFE_PULSES);
        if (it == ulongs[activeNs].end()) return RestoreRead::Missing;
        value = it->second;
        return RestoreRead::Ok;
    }

    size_t putBytes(const char* key, const void* buf, size_t len) {
        if (!open) return 0;
        if (failWrites > 0) {
            failWrites--;
            return 0;
        }
        const uint8_t* p = (const uint8_t*)buf;
        namespaces[activeNs][key] = std::vector<uint8_t>(p, p + len);
        return len;
    }

    size_t putULong(const char* key, uint32_t val) {
        if (!open) return 0;
        if (failWrites > 0) {
            failWrites--;
            return 0;
        }
        ulongs[activeNs][key] = val;
        return sizeof(uint32_t);
    }

    bool isKey(const char* key) {
        if (!open) return false;
        return namespaces[activeNs].count(key) > 0 || ulongs[activeNs].count(key) > 0;
    }

    bool remove(const char* key) {
        if (!open || failRemove) return false;
        namespaces[activeNs].erase(key);
        ulongs[activeNs].erase(key);
        return true;
    }

    void clearNamespace(const char* ns) {
        namespaces.erase(ns);
        ulongs.erase(ns);
    }
};

int main() {
    // 1. Pulse accumulation + immediate life_pulses persistence + factory-reset preservation
    {
        MockNvs nvs;
        nvs.ulongs["pisowifi_cfg"]["dummy"] = 1;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(store.init(1000));
        CHECK(store.isRestored());
        CHECK(store.isStorageReady());
        CHECK(store.lifetimePulses() == 0);

        CHECK(store.recordPulses("sessA", 2, 1000, 1760000000000ULL));
        CHECK(store.recordPulses("sessA", 3, 2000, 1760000001000ULL));
        CHECK(store.pendingPulses("sessA") == 5);
        CHECK(store.lifetimePulses() == 5);
        // Persisted immediately to NVS without a deferred flush
        CHECK(nvs.ulongs["pay_queue"]["life_pulses"] == 5);
        CHECK(nvs.namespaces["pay_queue"].count("rec_00") == 1);

        // Simulated operator factory reset wipes pisowifi_cfg but preserves pay_queue across reboot
        nvs.clearNamespace("pisowifi_cfg");
        GatewaySessionStore<MockNvs> rebooted(nvs);
        CHECK(rebooted.init(500));
        CHECK(rebooted.pendingPulses("sessA") == 5);
        CHECK(rebooted.lifetimePulses() == 5);
    }

    // 2. Ack refused while ARMED/DRAINING (SLOT_BUSY), and NVS erase failure (ACK_INCOMPLETE)
    {
        MockNvs nvs;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(store.init(1000));
        CHECK(store.recordPulses("sessB", 4, 1500, 0));

        int acked = 0;
        CHECK(store.acknowledge("sessB", true, acked) == AckResult::Busy);
        CHECK(store.pendingPulses("sessB") == 4);

        nvs.failRemove = true;
        CHECK(store.acknowledge("sessB", false, acked) == AckResult::StorageError);
        CHECK(store.pendingPulses("sessB") == 4);

        nvs.failRemove = false;
        CHECK(store.acknowledge("sessB", false, acked) == AckResult::Ok);
        CHECK(acked == 4);
        CHECK(store.pendingPulses("sessB") == 0);
        CHECK(store.lifetimePulses() == 4);
    }

    // 3. Mid-window re-arm allowed when 16/16 slots full; new session rejected if all 16 are fresh
    {
        MockNvs nvs;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(store.init(1000));
        uint64_t t0 = 1760000000000ULL;
        for (int i = 0; i < MAX_SLOTS; i++) {
            CHECK(store.recordPulses("s" + std::to_string(i), 1, (uint32_t)(1000 + i * 100), t0 + (uint64_t)i * 100));
        }
        CHECK(store.activeCount() == 16);
        CHECK(store.canAcceptSession("s15", 5000, t0 + 4000, "s15"));
        CHECK(!store.canAcceptSession("s_new", 5000, t0 + 4000, "s15"));

        // After 31 minutes, pressure TTL (30m) evicts stale slots except the active session
        uint32_t t31m = 1000 + 31U * 60U * 1000U;
        uint64_t m31m = t0 + 31ULL * 60ULL * 1000ULL;
        CHECK(store.canAcceptSession("s_new", t31m, m31m, "s0"));
        CHECK(store.hasSession("s0")); // active session was protected from eviction
    }

    // 4. Dual-clock NTP jump safety: pre-sync session (createdAtMasterMs == 0) must NOT be evicted on sync
    {
        MockNvs nvs;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(store.init(1000));
        CHECK(store.recordPulses("pre_sync", 2, 2000, 0));
        // Wall clock suddenly syncs to year 2025 (1760000000000 ms) at monotonic t = 5000ms
        CHECK(store.evictExpired(5000, 1760000000000ULL, "") == 0);
        CHECK(store.pendingPulses("pre_sync") == 2);
        // Only evicted after monotonic 24h elapses
        CHECK(store.evictExpired(2000U + 24U * 3600U * 1000U, 1760000000000ULL + 24ULL * 3600ULL * 1000ULL, "") == 1);
        CHECK(store.pendingPulses("pre_sync") == 0);
    }

    // 5. NVS write retry + probeStorage recovery
    {
        MockNvs nvs;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(store.init(1000));
        // 2 write failures still succeed within 3 retries inside recordPulses
        nvs.failWrites = 2;
        CHECK(store.recordPulses("retry_ok", 1, 1000, 0));
        CHECK(store.isStorageReady());
        CHECK(!store.hasUnpersisted());

        // >6 write failures exhaust immediate 3 retries for both life_pulses and rec_XX
        nvs.failWrites = 100;
        CHECK(store.recordPulses("retry_later", 2, 2000, 0));
        CHECK(!store.isStorageReady());
        CHECK(store.hasUnpersisted());
        CHECK(store.persistFailures() == 1);

        // Once flash recovers, tick() persists pending data and restores storageReady_
        nvs.failWrites = 0;
        store.tick(4000, 0, ""); // backoff 1s for slot (from 2000ms) and immediate for lifeDirty
        store.tick(8000, 0, "");
        CHECK(!store.hasUnpersisted());
        CHECK(store.isStorageReady());
        CHECK(store.isRestored());
        CHECK(nvs.restoreAttempts == 1);
        GatewaySessionStore<MockNvs> rebooted(nvs);
        CHECK(rebooted.init(500));
        CHECK(rebooted.pendingPulses("retry_later") == 2);
        CHECK(rebooted.lifetimePulses() == 3);

        // Also test probeStorage() recovery when an unpersisted slot was acked while storageReady_ == false
        nvs.failWrites = 100;
        CHECK(store.recordPulses("probe_case", 1, 10000, 0));
        CHECK(!store.isStorageReady());
        int acked = 0;
        CHECK(store.acknowledge("probe_case", false, acked) == AckResult::Ok);
        CHECK(!store.isStorageReady());
        nvs.failWrites = 0;
        store.tick(16000, 0, ""); // lifeDirty flushes
        store.probeStorage(22000);
        CHECK(store.isStorageReady());
    }

    // 6. Restore after a failed open, then verify writes before accepting further coins.
    {
        MockNvs nvs;
        GatewaySessionStore<MockNvs> beforeReboot(nvs);
        CHECK(beforeReboot.init(1000));
        CHECK(beforeReboot.recordPulses("paid", 5, 2000, 0));
        nvs.ulongs["pay_queue"]["life_pulses"] = 120;
        const auto savedRecords = nvs.namespaces["pay_queue"];

        GatewaySessionStore<MockNvs> rebooted(nvs);
        nvs.failBegin = true;
        CHECK(!rebooted.init(1000));
        CHECK(!rebooted.isRestored());
        CHECK(!rebooted.recordPulses("new", 1, 1100, 0));
        CHECK(!rebooted.canAcceptSession("paid", 1100, 0, ""));
        int acked = 0;
        CHECK(rebooted.acknowledge("paid", false, acked) == AckResult::StorageError);
        CHECK(rebooted.evictExpired((uint32_t)TTL_NORMAL_MS + 1000, TTL_NORMAL_MS * 2, "") == 0);
        CHECK(nvs.namespaces["pay_queue"] == savedRecords);

        nvs.failBegin = false;
        nvs.failWrites = 1;
        rebooted.tick(5999, 0, "");
        CHECK(!rebooted.isRestored());
        rebooted.tick(6000, 0, "");
        CHECK(rebooted.isRestored());
        CHECK(!rebooted.isStorageReady());
        CHECK(!rebooted.canAcceptSession("paid", 6000, 0, ""));
        CHECK(rebooted.pendingPulses("paid") == 5);
        CHECK(rebooted.lifetimePulses() == 120);
        CHECK(nvs.namespaces["pay_queue"] == savedRecords);

        rebooted.tick(11000, 0, "");
        CHECK(rebooted.isStorageReady());
        CHECK(nvs.restoreAttempts == 3); // initial seeding, failed boot open, successful restore
        CHECK(rebooted.canAcceptSession("paid", 11000, 0, ""));
        CHECK(rebooted.acknowledge("paid", false, acked) == AckResult::Ok);
        CHECK(acked == 5);
        CHECK(rebooted.acknowledge("paid", false, acked) == AckResult::Ok);
        CHECK(acked == 0);
        CHECK(rebooted.recordPulses("new", 1, 12000, 0));
        CHECK(rebooted.lifetimePulses() == 121);
    }

    // 7. A mid-scan error hides all records; a known key disappearing on retry must never become an empty slot.
    {
        MockNvs nvs;
        GatewaySessionStore<MockNvs> beforeReboot(nvs);
        CHECK(beforeReboot.init(1000));
        CHECK(beforeReboot.recordPulses("first", 4, 2000, 0));
        CHECK(beforeReboot.recordPulses("second", 6, 3000, 0));
        const auto savedRecords = nvs.namespaces["pay_queue"];

        GatewaySessionStore<MockNvs> rebooted(nvs);
        const uint32_t start = UINT32_MAX - PROBE_INTERVAL_MS / 2;
        nvs.failReadKey = "rec_01";
        CHECK(!rebooted.init(start));
        CHECK(nvs.reportedKey == "rec_01");
        CHECK(!rebooted.hasSession("first"));
        CHECK(rebooted.activeCount() == 0);
        CHECK(rebooted.lifetimePulses() == 0);
        CHECK(nvs.namespaces["pay_queue"] == savedRecords);

        nvs.failReadKey.clear();
        auto missing = nvs.namespaces["pay_queue"].extract("rec_01");
        rebooted.tick(start + PROBE_INTERVAL_MS - 1, 0, "");
        CHECK(nvs.restoreAttempts == 2);
        rebooted.tick(start + PROBE_INTERVAL_MS, 0, "");
        CHECK(nvs.restoreAttempts == 3);
        CHECK(!rebooted.isRestored());
        CHECK(nvs.reportedKey == "rec_01");
        CHECK(nvs.reportedReason == "present key is unreadable or has a different type");

        nvs.namespaces["pay_queue"].insert(std::move(missing));
        rebooted.tick(start + 2 * PROBE_INTERVAL_MS, 0, "");
        CHECK(rebooted.isStorageReady());
        CHECK(rebooted.activeCount() == 2);
        CHECK(rebooted.pendingPulses("first") == 4);
        CHECK(rebooted.pendingPulses("second") == 6);
        CHECK(rebooted.lifetimePulses() == 10);
    }

    // 8. Preserve short or unrecognized records and reject a lifetime counter of the wrong type.
    for (size_t size : {size_t{3}, sizeof(SessionRecord)}) {
        MockNvs nvs;
        const std::vector<uint8_t> invalid(size, 0x5a);
        nvs.namespaces["pay_queue"]["rec_03"] = invalid;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(!store.init(1000));
        store.tick(6000, 0, "");
        CHECK(!store.isRestored());
        CHECK(nvs.reportedKey == "rec_03");
        CHECK(nvs.namespaces["pay_queue"]["rec_03"] == invalid);
        CHECK(nvs.ulongs["pay_queue"].count(KEY_PROBE) == 0);
    }
    {
        MockNvs nvs;
        const std::vector<uint8_t> invalid{1};
        nvs.namespaces["pay_queue"][KEY_LIFE_PULSES] = invalid;
        GatewaySessionStore<MockNvs> store(nvs);
        CHECK(!store.init(1000));
        CHECK(!store.isRestored());
        CHECK(nvs.reportedKey == KEY_LIFE_PULSES);
        CHECK(nvs.namespaces["pay_queue"][KEY_LIFE_PULSES] == invalid);
    }

    // 9. A partition read error after the typed reads keeps the loaded values unpublished.
    {
        MockNvs nvs;
        nvs.ulongs["pay_queue"][KEY_LIFE_PULSES] = 120;
        GatewaySessionStore<MockNvs> store(nvs);
        nvs.failFinishRestore = true;
        CHECK(!store.init(1000));
        CHECK(!store.isRestored());
        CHECK(store.lifetimePulses() == 0);
        CHECK(nvs.reportedKey == NVS_PAY_NAMESPACE);
        nvs.failFinishRestore = false;
        store.tick(6000, 0, "");
        CHECK(store.isRestored());
        CHECK(store.lifetimePulses() == 120);
    }

    printf("session_store_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
