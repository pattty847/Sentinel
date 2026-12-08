#pragma once
#include "profile/Profile.hpp"
#include <memory>

struct ProfileResult {
    std::shared_ptr<const sentinel::profile::Profile> profile;
    sentinel::profile::Statistics time, volume;
    int64_t lastDataMinuteEndMs = 0; // exclusive epoch-ms end of newest traded minute; 0 when empty
};
struct ProfileSnapshot {
    std::string symbol, error;
    std::vector<ProfileResult> profiles; // includes the padding sessions
    size_t slabBytes = 0, slabBudget = 0, slabCount = 0, chunkBytes = 0, chunkWantedBytes = 0;
    uint64_t folds = 0, builds = 0, revalidations = 0;
};
using ProfileSnapshotPtr = std::shared_ptr<const ProfileSnapshot>;
