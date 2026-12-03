#pragma once

#include <memory>

#include "lsm/internal_key.h"
#include "lsm/iterator.h"

namespace lsm {

// Turns a sorted iterator over internal entries into one over live data as of
// `snapshot_seq`: the newest visible version of each key, without tombstones.
// Unlike the input, it yields and seeks by user key. `pinned` is kept alive for
// the life of the iterator and destroyed after `input`.
[[nodiscard]] std::unique_ptr<Iterator> NewDBIterator(
    std::unique_ptr<Iterator> input, SequenceNumber snapshot_seq,
    std::shared_ptr<const void> pinned = nullptr);

}  // namespace lsm
