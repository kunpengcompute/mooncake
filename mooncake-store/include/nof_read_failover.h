#pragma once

#include "client_service.h"

namespace mooncake {

// The caller has drained the first BatchGet. Retry only failed reads, into the
// same complete destination slices, before duplicate fan-out or host-to-NPU
// copy.
template <class Lookup, class ReadBatch>
void RetryFailedNofReads(std::vector<tl::expected<void, ErrorCode>>& results,
                         const std::vector<QueryResult>& selected,
                         Lookup lookup, ReadBatch read) {
    struct Pending {
        size_t index;
        const QueryResult* source;
        size_t next;
    };
    auto retryable = [](const auto& result) {
        return !result && (result.error() == ErrorCode::TRANSFER_FAIL ||
                           result.error() == ErrorCode::CHECKSUM_MISMATCH);
    };

    if (results.size() != selected.size()) {
        results.assign(selected.size(),
                       tl::unexpected(ErrorCode::INTERNAL_ERROR));
        return;
    }
    std::vector<Pending> pending;
    for (size_t i = 0; i < results.size(); ++i) {
        if (!retryable(results[i]) || selected[i].replicas.size() != 1 ||
            !selected[i].replicas.front().is_nof_replica())
            continue;
        const auto* source = lookup(i);
        if (source && source->replicas.size() > 1)
            pending.push_back({i, source, 0});
    }

    while (!pending.empty()) {
        std::vector<size_t> indices;
        std::vector<QueryResult> queries;
        for (auto& item : pending) {
            if (!retryable(results[item.index])) continue;
            const auto& primary = selected[item.index].replicas.front();
            const auto& source = *item.source;
            while (item.next < source.replicas.size()) {
                const auto& candidate = source.replicas[item.next++];
                if (candidate.id == primary.id || !candidate.is_nof_replica() ||
                    candidate.status != ReplicaStatus::COMPLETE ||
                    candidate.get_nof_descriptor().logical_size() !=
                        primary.get_nof_descriptor().logical_size())
                    continue;
                if (source.IsLeaseExpired()) {
                    results[item.index] =
                        tl::unexpected(ErrorCode::LEASE_EXPIRED);
                    break;
                }
                indices.push_back(item.index);
                queries.emplace_back(
                    std::vector<Replica::Descriptor>{candidate},
                    source.lease_timeout, source.object_checksum,
                    source.resolved_tenant_id);
                break;
            }
        }
        if (indices.empty()) break;
        const auto attempt = read(indices, queries);
        for (size_t j = 0; j < indices.size(); ++j) {
            if (attempt.size() != indices.size())
                results[indices[j]] = tl::unexpected(ErrorCode::INTERNAL_ERROR);
            else
                results[indices[j]] = attempt[j];
        }
    }
}

}  // namespace mooncake
