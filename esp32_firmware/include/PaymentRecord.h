#ifndef PAYMENT_RECORD_H
#define PAYMENT_RECORD_H

#include <stddef.h>
#include <stdint.h>

constexpr size_t PAYMENT_QUEUE_SLOTS = 20;
constexpr uint32_t PAYMENT_RECORD_MAGIC = 0x50415932UL; // PAY2

struct PaymentRecord {
    uint32_t magic;
    char txId[64];
    char targetId[97];
    uint16_t cardId; // occupies PAY2 padding, valid only with the attribution marker
    int pulses;
    int creditSeconds;
    uint8_t ownerType; // 1 = phone, 2 = controller, 3 = gateway
    uint64_t timestamp;

    // Older firmware reads the same PAY2 record and uses txId up to its NUL. It always wrote zero in the last byte.
    // Keep a NUL before that byte so the rollback image sees the original ID and ignores the metadata.
    static constexpr size_t CARD_MARKER_INDEX = sizeof(txId) - 1;
    static constexpr char CARD_MARKER = 'C';

    void captureCard(uint16_t id) {
        cardId = id;
        txId[CARD_MARKER_INDEX] = CARD_MARKER;
    }

    bool hasCardAttribution() const { return ownerType == 1 && txId[CARD_MARKER_INDEX] == CARD_MARKER; }
    uint16_t paymentCard() const { return hasCardAttribution() ? cardId : 0; }
};

static_assert(offsetof(PaymentRecord, cardId) == 166 && offsetof(PaymentRecord, pulses) == 168 &&
                  offsetof(PaymentRecord, ownerType) == 176,
              "Keep the deployed PAY2 layout");

enum class PhonePaymentAck { Settled, NoMatch, Retry };

template <typename SaveCredit, typename Erase>
PhonePaymentAck settlePhonePayment(const PaymentRecord& rec, bool persisted, SaveCredit saveCredit, Erase erase) {
    if (!persisted) return PhonePaymentAck::Retry;
    uint16_t cardId = rec.paymentCard();
    if (cardId != 0 && !saveCredit(cardId, rec.txId, rec.creditSeconds)) return PhonePaymentAck::Retry;
    return erase() ? PhonePaymentAck::Settled : PhonePaymentAck::Retry;
}

#endif // PAYMENT_RECORD_H
