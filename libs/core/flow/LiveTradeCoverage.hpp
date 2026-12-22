#pragma once
#include "FlowAdmission.hpp"
#include <deque>

namespace sentinel::flow {
// Model-thread provisional coverage. A gap can be split by an out-of-order
// reconnect snapshot. Only builder-accepted WS prints become bounds.
class LiveTradeCoverage {
public:
    using Execution = fill::Execution;
    struct Update {
        std::set<int64_t> losses;
        std::vector<fill::Gap> open;
        std::vector<Execution> insert, withdraw;
    };
    // Called before builder deduplication. An excluded WS print can provide
    // comparison evidence but cannot close a candidate.
    bool observe(const ::Trade&, bool excluded, bool duplicate);
    void accept(const ::Trade&, int64_t receive);
    void disconnected(int64_t receive);
    void lose(int64_t ms);
    std::optional<Execution> takeFill(uint64_t id);
    Update refresh(const std::string& symbol, int64_t receive, int64_t keepFrom,
                   const std::shared_ptr<const admission::State>&);
private:
    struct Print {
        Execution value;
        uint32_t ns;
        bool late = false;
        bool operator==(const Print&) const = default;
    };
    struct Candidate {
        Print a, b;
        int64_t since;
        bool disconnect;
        int64_t sent = INT64_MIN;
        bool resolved = false;
        bool conflict = false;
    };
    std::optional<Print> high_;
    std::optional<int64_t> down_;
    std::unordered_map<uint64_t, Print> recent_;
    std::deque<uint64_t> order_;
    std::map<uint64_t, Candidate> gaps_;
    std::map<uint64_t, Print> fills_;
    std::set<int64_t> permanent_;
    bool dirty_ = false;
    uint64_t revision_ = 0;
    void gap(const Print&, const Print&, int64_t since, bool disconnect);
    void resolve(Candidate&, const admission::State&, std::map<uint64_t, Print>&);
};
} // namespace sentinel::flow
