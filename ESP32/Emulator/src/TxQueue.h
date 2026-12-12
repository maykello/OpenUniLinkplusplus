#ifndef TX_QUEUE_H
#define TX_QUEUE_H

#include <stdint.h>
#include <stddef.h>

// =============================================================================
// TxQueue — statyczna kolejka priorytetowa ramek UniLink (bez alokacji sterty)
// =============================================================================
// Przy równym priorytecie zachowuje FIFO; przy przepełnieniu porzuca najstarszą
// ramkę o najniższym priorytecie (najwyższy numer).
// =============================================================================

namespace Tx {

constexpr uint8_t PRIO_STATUS    = 0;  // 0xC0 / PONG
constexpr uint8_t PRIO_DISC_ID   = 1;  // 0xC5 / 0xD5
constexpr uint8_t PRIO_MAGAZINE  = 2;  // 0x95 / 0x97 / 0x94
constexpr uint8_t PRIO_CD_TEXT   = 3;  // 0xC9 / 0xCD / 0xD9 / 0xDD / 0xD2
constexpr uint8_t PRIO_TIME      = 4;  // 0x90

constexpr uint8_t TX_ITEM_MAX_BYTES = 16;
constexpr size_t  TX_QUEUE_CAPACITY = 16;

struct TxItem {
    uint8_t priority;                    // 0 = najwyzszy
    uint8_t len;
    uint8_t bytes[TX_ITEM_MAX_BYTES];
};

class TxQueue {
public:
    TxQueue();

    bool enqueue(const TxItem& item);
    bool enqueue(uint8_t priority, const uint8_t* bytes, uint8_t len);
    bool dequeue(TxItem& out);

    bool   isEmpty() const { return count_ == 0; }
    bool   isFull()  const { return count_ == TX_QUEUE_CAPACITY; }

    int peekPriority() const {
        int idx = findHighestPriorityIndex();
        return (idx >= 0) ? slots_[idx].item.priority : -1;
    }

    size_t countPriority(uint8_t priority) const {
        size_t n = 0;
        for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
            if (slots_[i].used && slots_[i].item.priority == priority) n++;
        }
        return n;
    }

    size_t dropPriority(uint8_t priority) {
        size_t n = 0;
        for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
            if (slots_[i].used && slots_[i].item.priority == priority) {
                slots_[i].used = false;
                count_--;
                n++;
            }
        }
        return n;
    }

    size_t size()     const { return count_; }
    size_t capacity() const { return TX_QUEUE_CAPACITY; }

    void clear();

private:
    struct Slot {
        TxItem   item;
        uint32_t seq;
        bool     used;
    };

    int findHighestPriorityIndex() const;
    int findDropCandidateIndex() const;

    Slot     slots_[TX_QUEUE_CAPACITY];
    size_t   count_;
    uint32_t nextSeq_;
};

} // namespace Tx

#endif // TX_QUEUE_H
