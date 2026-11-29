// svkt capture: one bounded pass over the connections' queues (DESIGN section 3).
#pragma once

#include <chrono>
#include <cstddef>

namespace svkt::cli {

// What one drain pass did.
struct DrainResult {
    bool any = false;      // at least one batch was taken
    bool more = false;     // a connection's share ended at its limit: its queue may still hold data
    bool stopped = false;  // write() refused a batch (the output could not be opened, or a write failed)
};

// One round-robin pass over `n` queues. pop(i, batch) takes connection i's next batch (false: its queue is empty),
// write(i, batch) stores it (false: stop the pass). Each connection gets at most `share_bytes` (0: no limit) and at
// most `share_time` of wall time (zero: no limit), but always at least one batch. A producer that refills its queue
// as fast as the output takes it (a slow disk, a network share) therefore cannot keep the pass from returning to the
// caller's checks (Ctrl+C, --seconds, the status lines), nor starve the other connections.
template <class Batch, class Pop, class Write>
DrainResult drain_pass(size_t n, size_t share_bytes, std::chrono::steady_clock::duration share_time, Pop&& pop,
                       Write&& write) {
    using Clock = std::chrono::steady_clock;
    DrainResult r;
    for (size_t i = 0; i < n; ++i) {
        const Clock::time_point t_end = Clock::now() + share_time;
        size_t taken = 0;
        Batch b;
        while (pop(i, b)) {
            r.any = true;
            if (!write(i, b)) {
                r.stopped = true;
                return r;
            }
            taken += b.data.size();
            if ((share_bytes != 0 && taken >= share_bytes) ||
                (share_time > Clock::duration::zero() && Clock::now() >= t_end)) {
                r.more = true;
                break;
            }
        }
    }
    return r;
}

}  // namespace svkt::cli
