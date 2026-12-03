#ifndef PAYMENT_QUEUE_RESTORE_H
#define PAYMENT_QUEUE_RESTORE_H

#include <cstddef>
#include <cstring>

namespace payrestore {

enum class Slot { Present, Missing, Invalid, ReadError };
enum class Read { Ok, NotFound, Error };

// The queue has at most 20 keys named rec_00 to rec_19. Ignore unrelated namespace entries.
inline int slotIndex(const char* key) {
    if (std::strncmp(key, "rec_", 4) != 0 || key[4] < '0' || key[4] > '1' || key[5] < '0' || key[5] > '9' ||
        key[6] != '\0')
        return -1;
    return (key[4] - '0') * 10 + (key[5] - '0');
}

// IDF 4 may return NOT_FOUND when a stored value has the wrong type. The key census
// distinguishes an absent record from an existing record the typed reader could not read.
inline Slot classify(bool listed, Read result, bool valid) {
    if (result == Read::NotFound) return listed ? Slot::Invalid : Slot::Missing;
    if (result != Read::Ok || !listed) return Slot::ReadError;
    return valid ? Slot::Present : Slot::Invalid;
}

// Records are scratch space until this succeeds. Only publish which slots are occupied after
// every read succeeded, so a failed scan cannot expose or make room beside a partial snapshot.
template <typename Record, size_t N, typename ReadSlot, typename CheckStorage>
bool scan(Record (&records)[N], bool (&occupied)[N], ReadSlot read, CheckStorage healthy, int& failedSlot) {
    bool found[N] = {};
    failedSlot = -1;
    for (size_t i = 0; i < N; ++i) {
        Slot result = read(i, records[i]);
        if (result != Slot::Present && result != Slot::Missing) {
            failedSlot = static_cast<int>(i);
            return false;
        }
        found[i] = result == Slot::Present;
    }
    if (!healthy()) return false;
    std::memcpy(occupied, found, sizeof(found));
    return true;
}

} // namespace payrestore

#endif
