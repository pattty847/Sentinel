#include "TradeFillInternal.hpp"
#include "servermodel/PersistenceIo.hpp"
#include <QScopeGuard>
#include <algorithm>
#include <condition_variable>
#include <set>
#include <thread>

namespace sentinel::flow::fill {
namespace {
using namespace detail;
using namespace std::chrono;
namespace fs = std::filesystem;

struct Work {
    Gap gap;
    std::optional<Pin> first;
    int64_t due = 0;
};

int64_t later(int64_t now, int64_t ms) {
    require(now > 0 && now <= INT64_MAX - ms, "invalid trade-fill clock");
    return now + ms;
}

// Subtract closed intervals without expanding a missing uint64 range. Adjacent
// fills supply the two new bounds. A gone id can never stand in for a trade.
std::vector<Work> plan(const Index& index, const Gap& gap, Result* counts = nullptr) {
    check(gap);
    const uint64_t a = gap.a.id, b = gap.b.id;
    for (const auto& bound : {gap.a, gap.b}) {
        if (const auto it = index.ids.find(bound.id); it != index.ids.end())
            require(!it->second.conflict() && it->second.values.front() == bound, "conflicting trade-fill bound");
    }
    std::vector<Interval> covered;
    for (auto r : index.goneRanges) if (r.first < b && r.last > a)
        covered.push_back({std::max(a + 1, r.first), std::min(b - 1, r.last)});
    uint64_t fills = 0, conflicts = 0;
    for (auto it = index.ids.upper_bound(a); it != index.ids.end() && it->first < b; ++it) {
        // A verified endpoint in a gone run proves a contradiction. Keep
        // that id open, but never resubmit the already bracketed interval.
        if (!it->second.backfilled && !it->second.conflict() &&
            std::none_of(index.goneRanges.begin(), index.goneRanges.end(), [&](auto r) {
                return r.first <= it->first && it->first <= r.last;
            })) continue;
        covered.push_back({it->first, it->first});
        ++fills;
        if (it->second.conflict() || !it->second.backfilled) ++conflicts;
    }
    std::sort(covered.begin(), covered.end(), [](Interval x, Interval y) { return x.first < y.first; });
    const auto bound = [&](uint64_t id) -> const Execution* {
        if (id == a) return &gap.a;
        if (id == b) return &gap.b;
        const auto it = index.ids.find(id);
        if (it == index.ids.end() || !it->second.backfilled || it->second.conflict()) return nullptr;
        return &it->second.values.front();
    };
    std::vector<Work> work;
    uint64_t cursor = a + 1, holes = 0;
    const auto open = [&](uint64_t end) {
        if (cursor >= end) return;
        holes += end - cursor;
        const auto* lo = bound(cursor - 1);
        const auto* hi = bound(end);
        if (!lo || !hi) return;
        Work next{{gap.product, *lo, *hi}};
        for (const auto& pending : index.firstObservations) {
            if (pending.missing.first > cursor || pending.missing.last < end - 1) continue;
            const auto due = later(pending.observedMs, retryAbsentMs);
            if (!next.first || due < next.due) {
                next.first = pending.first;
                next.due = due;
            }
        }
        work.push_back(std::move(next));
    };
    for (auto r : covered) {
        open(r.first);
        cursor = std::max(cursor, r.last + 1);
    }
    open(b);
    if (counts) {
        counts->filled = fills - conflicts;
        counts->gone = (b - a - 1) - holes - fills;
        counts->open = holes + conflicts;
        if (conflicts) counts->error = "conflicting trade-fill payloads";
        if (!counts->open) counts->error.clear();
    }
    return work;
}

void sleepFor(milliseconds delay, std::stop_token stop) {
    std::mutex mutex;
    std::unique_lock lock(mutex);
    std::condition_variable_any{}.wait_for(lock, stop, delay, [] { return false; });
}

struct Gate {
    std::mutex mutex;
    steady_clock::time_point next{};
    void take(const Fixture* fixture, std::stop_token stop) {
        const auto now = [&] {
            return fixture ? steady_clock::time_point{milliseconds{fixture->nowMs()}} : steady_clock::now();
        };
        std::lock_guard lock(mutex);
        while (!stop.stop_requested() && now() < next) {
            const auto delay = ceil<milliseconds>(next - now());
            if (fixture) fixture->wait(delay, stop);
            else sleepFor(delay, stop);
        }
        require(!stop.stop_requested(), "stopped");
        next = now() + 500ms;
    }
};

struct Job {
    size_t result;
    Gap gap;
    size_t retries;
};

struct Incoming {
    std::function<std::vector<Gap>(milliseconds, std::stop_token)> take;
    Service::Published published;
    Gate gate;
};

class Worker {
public:
    Worker(const fs::path& root, const Fixture* fixture, std::stop_token stop, Incoming* incoming = nullptr)
        : incoming_(incoming), root_(root), fixture_(fixture), stop_(stop), source_(fixture ? Source::Fixture : Source::Exchange) {}

    std::vector<Result> run(std::span<const Gap> gaps) {
        prepare(root_);
        int error = 0;
        const auto lockPath = root_ / ".trade-fill.lock";
        require(!fs::is_symlink(fs::symlink_status(lockPath)), "invalid trade-fill lock");
        auto lock = persistence::acquireFileLock(lockPath, error);
        require(lock != persistence::noLock, "cannot acquire exclusive trade-fill writer lock");
        auto release = qScopeGuard([&] { persistence::releaseFileLock(lock); });
        enqueueAll(gaps);
        while (!queue_.empty() && !stop_.stop_requested()) {
            const auto due = queue_.begin()->first;
            const auto now = nowMs();
            if (incoming_ && results_.size() < 16'384) {
                // A queued absence or backoff must yield to a fresh live gap.
                auto more = incoming_->take(milliseconds{std::max<int64_t>(0, due - now)}, stop_);
                if (!more.empty()) enqueueAll(more);
                if (!more.empty() || due > now || stop_.stop_requested()) continue;
            } else if (due > now) {
                if (fixture_) fixture_->wait(milliseconds{due - now}, stop_);
                else sleepFor(milliseconds{due - now}, stop_);
                continue;
            }
            auto job = std::move(queue_.begin()->second);
            queue_.erase(queue_.begin());
            queued_.erase({job.gap.product, job.gap.a.id, job.gap.b.id});
            try { process(job); }
            catch (const std::exception& e) { results_[job.result].error = e.what(); }
        }
        for (auto& r : results_) {
            try {
                if (auto it = catalogs_.find(r.gap.product); it != catalogs_.end()) plan(it->second, r.gap, &r);
                if (r.open && r.error.empty()) r.error = stop_.stop_requested() ? "stopped" : "unbracketed open range";
            } catch (const std::exception& e) { r.error = e.what(); }
        }
        return std::move(results_);
    }

private:
    void enqueueAll(std::span<const Gap> gaps) {
        const auto first = results_.size();
        for (const auto& gap : gaps) {
            try {
                check(gap);
                results_.push_back({gap, 0, 0, gap.b.id - gap.a.id - 1});
            } catch (const std::exception& e) {
                if (!incoming_ && gaps.size() == 1) throw;
                results_.push_back({gap, 0, 0, 0, 0, 0, e.what()});
            }
        }
        std::stable_sort(results_.begin() + ptrdiff_t(first), results_.end(), [](const Result& x, const Result& y) {
            return x.gap.b.ms > y.gap.b.ms;
        });
        for (size_t i = first; i < results_.size() && !stop_.stop_requested(); ++i) {
            const auto& gap = results_[i].gap;
            if (!results_[i].error.empty()) continue;
            try {
                if (!catalogs_.contains(gap.product)) catalogs_.emplace(gap.product, read(root_, gap.product, {}, source_));
                enqueue({i, gap, 0});
            }
            catch (const std::exception& e) { results_[i].error = e.what(); }
        }
    }

    int64_t nowMs() const {
        return fixture_ ? fixture_->nowMs() : duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    void enqueue(const Job& job, int64_t earliest = 0) {
        for (auto& w : plan(catalogs_.at(job.gap.product), job.gap)) {
            const auto due = std::max(earliest, w.due);
            if (queued_.emplace(w.gap.product, w.gap.a.id, w.gap.b.id).second)
                queue_.emplace(due > nowMs() ? due : 0, Job{job.result, std::move(w.gap), job.retries});
        }
    }

    Page fetch(const Request& req, Result& result) {
        static Gate exchange;
        auto& local = incoming_ ? incoming_->gate : fixtureGate_;
        (fixture_ ? local : exchange).take(fixture_, stop_);
        ++result.requests;
        auto reply = fixture_ ? fixture_->fetch(req) : client_.fetchExchangeTrades(req.product, req.after, req.limit);
        require(!stop_.stop_requested(), "stopped");
        if (!reply.status) {
            for (const auto* stage : {"DNS resolve", "connect", "SNI error", "TLS handshake", "HTTP write", "HTTP read"})
                if (reply.error.starts_with(std::string(stage) + ":")) throw Retry(std::string(stage) + " failed");
            throw Retry("trade page transport failed");
        }
        if (reply.status == 429 || reply.status >= 500) throw Retry("HTTP " + std::to_string(reply.status));
        if (reply.status != 200) throw std::runtime_error("HTTP " + std::to_string(reply.status));
        require(reply.error.empty(), "incomplete trade page or invalid CB-AFTER");
        if (reply.status == 200) ++result.pages;
        const auto fetched = fixture_ && fixture_->observedMs ? fixture_->observedMs() : nowMs();
        return {req, fetched, std::move(reply)};
    }

    void process(const Job& job) {
        auto& index = catalogs_.at(job.gap.product);
        // Another queued gap may already have filled part or all of this one.
        const auto work = plan(index, job.gap);
        if (work.empty()) return;
        if (work.size() != 1 || work[0].gap != job.gap || work[0].due > nowMs()) return enqueue(job);
        auto& result = results_[job.result];
        Evidence data;
        try {
            data = validate(job.gap, [&](const Request& req) { return fetch(req, result); });
        } catch (const nlohmann::json::exception&) {
            // The JSON parser can include response fragments in what().
            throw std::runtime_error("invalid trade page JSON");
        } catch (const Retry& e) {
            static constexpr int64_t delays[] = {30'000, 120'000, 600'000};
            result.error = e.what();
            if (job.retries < std::size(delays))
                enqueue({job.result, job.gap, job.retries + 1}, later(nowMs(), delays[job.retries]));
            return;
        }
        require(!stop_.stop_requested(), "stopped");
        if (!data.missing.empty()) data.first = work[0].first;
        publish(root_, source_, data, index);
        if (incoming_ && incoming_->published) incoming_->published(job.gap.product);
        if (!data.missing.empty() && !data.first) enqueue({job.result, job.gap, 0});
    }

    Incoming* incoming_;
    const fs::path& root_;
    const Fixture* fixture_;
    std::stop_token stop_;
    Source source_;
    CoinbaseRestClient client_{CoinbaseRestClient::exchangeHost};
    Gate fixtureGate_;
    std::map<std::string, Index> catalogs_;
    std::vector<Result> results_;
    std::multimap<int64_t, Job> queue_;
    std::set<std::tuple<std::string, uint64_t, uint64_t>> queued_;
};
} // namespace

struct Service::Impl {
    using Clock = std::chrono::steady_clock;
    using Key = std::tuple<std::string, uint64_t, uint64_t>;
    fs::path root;
    std::optional<Fixture> fixture;
    Failure failure;
    Incoming incoming;
    std::mutex mutex;
    std::condition_variable_any ready;
    std::vector<Gap> pending;
    std::map<Key, Clock::time_point> submitted;
    std::stop_source cancel;
    std::thread thread;

    Impl(fs::path path, std::optional<Fixture> test, Published notify, Failure report)
        : root(std::move(path)), fixture(std::move(test)), failure(std::move(report)) {
        require(root.is_absolute() && root != root.root_path(), "invalid trade-fill service root");
        if (fixture) require(fixture->fetch && fixture->nowMs && fixture->wait, "incomplete trade-fill fixture");
        incoming.published = std::move(notify);
        incoming.take = [this](milliseconds delay, std::stop_token stop) {
            std::unique_lock lock(mutex);
            if (delay.count() > 0) ready.wait_for(lock, stop, delay, [&] { return !pending.empty(); });
            std::vector<Gap> out;
            out.swap(pending);
            return out;
        };
        thread = std::thread([this] { run(cancel.get_token()); });
    }

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            auto batch = incoming.take(1h, stop);
            if (batch.empty() || stop.stop_requested()) continue;
            try {
                Worker worker(root, fixture ? &*fixture : nullptr, stop, &incoming);
                const auto results = worker.run(batch);
                for (const auto& result : results)
                    if (failure && !result.error.empty() && !stop.stop_requested())
                        failure(result.gap.product, result.error);
            } catch (const std::exception& e) {
                if (failure && !stop.stop_requested()) failure(batch.front().product, e.what());
            }
        }
    }
};

Service::Service(fs::path root, PublicExchange, Published published, Failure failure)
    : impl_(std::make_unique<Impl>(std::move(root), std::nullopt, std::move(published), std::move(failure))) {}
Service::Service(fs::path root, Fixture fixture, Published published, Failure failure)
    : impl_(std::make_unique<Impl>(std::move(root), std::move(fixture), std::move(published), std::move(failure))) {}
Service::~Service() { stop(); }
void Service::stop() {
    impl_->cancel.request_stop();
    impl_->ready.notify_all();
    if (impl_->thread.joinable()) impl_->thread.join();
}
void Service::submit(std::span<const Gap> gaps) {
    const auto now = Impl::Clock::now();
    std::lock_guard lock(impl_->mutex);
    if (impl_->cancel.stop_requested()) return;
    auto& seen = impl_->submitted;
    std::erase_if(seen, [&](const auto& item) { return item.second <= now; });
    for (const auto& gap : gaps) {
        if (seen.size() >= 16'384 || impl_->pending.size() >= 16'384) break;
        try { detail::check(gap); }
        catch (const std::exception&) {
            // The worker reports this invalid candidate. It cannot reserve
            // the key for an hour and suppress a subsequent valid one.
            impl_->pending.push_back(gap);
            continue;
        }
        const Impl::Key key{gap.product, gap.a.id, gap.b.id};
        if (seen.emplace(key, now + 1h).second) impl_->pending.push_back(gap);
    }
    if (!impl_->pending.empty()) impl_->ready.notify_one();
}

std::vector<Result> backfill(const fs::path& root, std::span<const Gap> gaps, std::stop_token stop) {
    return Worker(root, nullptr, stop).run(gaps);
}

std::vector<Result> replay(const fs::path& root, std::span<const Gap> gaps, const Fixture& fixture, std::stop_token stop) {
    detail::require(fixture.fetch && fixture.nowMs && fixture.wait, "incomplete trade-fill fixture");
    return Worker(root, &fixture, stop).run(gaps);
}
} // namespace sentinel::flow::fill
