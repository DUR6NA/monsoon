// Per-torrent state of BEP 52 hash transfer (Torrent members are defined in
// torrent_hashes.cpp): fetching missing piece layers from peers, pieces whose
// verdict waits for those layers, and what we keep around to answer peers'
// hash requests. Network thread only.
#pragma once

#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "base/hash.hpp"
#include "base/types.hpp"
#include "engine/hash_fetch.hpp"
#include "storage/merkle.hpp"

namespace mn::engine {

struct HashTransferState {
    // Requesting (only while some layer is missing).
    std::unique_ptr<PieceLayerFetcher> fetch;
    TimePoint fetch_started{};
    TimePoint last_progress{};  // last verified answer
    // v2 pieces downloaded before their file's layer arrived: the root their
    // blocks hash to. They stay "hashing" in the picker (not verified, not
    // announced, not in resume data) until the layer settles them.
    std::map<u32, Hash32> pending;
    // A recheck ran while layers were missing (it could only mark those files'
    // pieces missing): run it again once they are known.
    bool recheck_when_complete = false;

    // Serving.
    std::unordered_map<Hash32, size_t> file_by_root;                // built on the first request
    std::unordered_map<size_t, storage::merkle::MerkleTree> trees;  // piece-layer trees, built on demand
    struct Blocks {
        u32 piece;
        std::vector<Hash32> hashes;
    };
    std::deque<Blocks> block_cache;            // recently computed block hashes (most recent last)
    std::unordered_map<u64, int> disk_jobs;    // block-hash reads in flight, per peer
    int disk_jobs_total = 0;
};

}  // namespace mn::engine
