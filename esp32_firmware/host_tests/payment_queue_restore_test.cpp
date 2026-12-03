#include "../include/PaymentQueueRestore.h"

#include <cassert>
#include <cstdio>

using payrestore::Read;
using payrestore::Slot;

int main() {
    assert(payrestore::slotIndex("rec_00") == 0);
    assert(payrestore::slotIndex("rec_19") == 19);
    assert(payrestore::slotIndex("rec_0") == -1);
    assert(payrestore::slotIndex("rec_01x") == -1);
    assert(payrestore::slotIndex("rec_20") == -1);
    assert(payrestore::slotIndex("probe") == -1);

    assert(payrestore::classify(false, Read::NotFound, false) == Slot::Missing);
    assert(payrestore::classify(true, Read::NotFound, false) == Slot::Invalid); // IDF4 wrong-type fallback
    assert(payrestore::classify(false, Read::Error, false) == Slot::ReadError);
    assert(payrestore::classify(true, Read::Error, false) == Slot::ReadError);
    assert(payrestore::classify(true, Read::Ok, false) == Slot::Invalid);   // short or malformed record
    assert(payrestore::classify(false, Read::Ok, true) == Slot::ReadError); // key census and read disagree
    assert(payrestore::classify(true, Read::Ok, true) == Slot::Present);

    struct Record {
        unsigned tx;
        int pulses;
    };
    Record saved[3] = {{114, 3}, {}, {221, 7}};
    Record queue[3] = {};
    bool occupied[3] = {};
    int failedSlot = -1;
    bool fault = true;
    auto read = [&](size_t i, Record& out) {
        if (i == 2 && fault) return Slot::ReadError;
        if (saved[i].tx == 0) return Slot::Missing;
        out = saved[i];
        return Slot::Present;
    };
    bool healthy = true;
    auto checkStorage = [&] { return healthy; };
    assert(!payrestore::scan(queue, occupied, read, checkStorage, failedSlot));
    assert(failedSlot == 2);
    assert(!occupied[0] && !occupied[1] && !occupied[2]);
    fault = false;
    healthy = false;
    assert(!payrestore::scan(queue, occupied, read, checkStorage, failedSlot));
    assert(failedSlot == -1 && !occupied[0] && !occupied[1] && !occupied[2]);
    healthy = true;
    assert(payrestore::scan(queue, occupied, read, checkStorage, failedSlot));
    assert(occupied[0] && !occupied[1] && occupied[2]);
    assert(queue[0].tx == 114 && queue[0].pulses == 3);
    assert(queue[2].tx == 221 && queue[2].pulses == 7);
    std::puts("payment_queue_restore_test: all passed");
}
