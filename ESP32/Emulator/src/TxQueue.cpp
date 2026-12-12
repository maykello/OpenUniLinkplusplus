#include "TxQueue.h"

namespace Tx {

TxQueue::TxQueue()
    : count_(0), nextSeq_(0) {
    for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
        slots_[i].used = false;
        slots_[i].seq  = 0;
        slots_[i].item.priority = 0;
        slots_[i].item.len      = 0;
        for (uint8_t b = 0; b < TX_ITEM_MAX_BYTES; ++b) {
            slots_[i].item.bytes[b] = 0;
        }
    }
}

void TxQueue::clear() {
    for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
        slots_[i].used = false;
    }
    count_ = 0;
}

int TxQueue::findHighestPriorityIndex() const {
    int best = -1;
    for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
        if (!slots_[i].used) {
            continue;
        }
        if (best < 0) {
            best = static_cast<int>(i);
            continue;
        }
        // Wyzszy priorytet = nizszy numer. Przy remisie wybierz starszy (min seq).
        const Slot& cand = slots_[i];
        const Slot& cur  = slots_[best];
        if (cand.item.priority < cur.item.priority ||
            (cand.item.priority == cur.item.priority && cand.seq < cur.seq)) {
            best = static_cast<int>(i);
        }
    }
    return best;
}

int TxQueue::findDropCandidateIndex() const {
    int worst = -1;
    for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
        if (!slots_[i].used) {
            continue;
        }
        if (worst < 0) {
            worst = static_cast<int>(i);
            continue;
        }
        // Najnizszy priorytet = najwyzszy numer. Przy remisie porzuc najstarszy.
        const Slot& cand = slots_[i];
        const Slot& cur  = slots_[worst];
        if (cand.item.priority > cur.item.priority ||
            (cand.item.priority == cur.item.priority && cand.seq < cur.seq)) {
            worst = static_cast<int>(i);
        }
    }
    return worst;
}

bool TxQueue::enqueue(const TxItem& item) {
    TxItem norm = item;
    if (norm.len > TX_ITEM_MAX_BYTES) {
        norm.len = TX_ITEM_MAX_BYTES;
    }

    if (count_ < TX_QUEUE_CAPACITY) {
        for (size_t i = 0; i < TX_QUEUE_CAPACITY; ++i) {
            if (!slots_[i].used) {
                slots_[i].item = norm;
                slots_[i].seq  = nextSeq_++;
                slots_[i].used = true;
                ++count_;
                return true;
            }
        }
        return false;
    }

    int drop = findDropCandidateIndex();
    if (drop < 0) {
        return false;
    }

    if (norm.priority > slots_[drop].item.priority) {
        return false;
    }

    slots_[drop].item = norm;
    slots_[drop].seq  = nextSeq_++;
    slots_[drop].used = true;
    return true;
}

bool TxQueue::enqueue(uint8_t priority, const uint8_t* bytes, uint8_t len) {
    TxItem item;
    item.priority = priority;
    if (len > TX_ITEM_MAX_BYTES) {
        len = TX_ITEM_MAX_BYTES;
    }
    item.len = len;
    for (uint8_t i = 0; i < TX_ITEM_MAX_BYTES; ++i) {
        item.bytes[i] = (bytes != nullptr && i < len) ? bytes[i] : 0;
    }
    return enqueue(item);
}

bool TxQueue::dequeue(TxItem& out) {
    int idx = findHighestPriorityIndex();
    if (idx < 0) {
        return false;
    }
    out = slots_[idx].item;
    slots_[idx].used = false;
    --count_;
    return true;
}

} // namespace Tx
