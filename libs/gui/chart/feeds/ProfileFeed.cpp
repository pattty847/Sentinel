#include "ProfileFeed.hpp"
#include "chart/shell/ProfileLookSettings.hpp"
#include "chart/core/ChartViewController.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "models/DisplayTime.hpp"
#include <QJsonArray>
#include <cmath>

namespace p = sentinel::profile;
namespace {
QJsonValue rangeJson(const std::optional<p::RowRange>& r) {
    if (!r) return QJsonValue::Null;
    return QJsonObject{{"lowRow", qint64(r->lowRow)}, {"highRow", qint64(r->highRow)}};
}
QJsonObject statsJson(const p::Statistics& s) {
    QJsonObject out{{"total", qint64(s.total)}, {"unlocatedVolume", qint64(s.unlocatedVolume)},
                    {"extremes", rangeJson(s.extremes)}, {"initialBalance", rangeJson(s.initialBalance)},
                    {"valueArea", QJsonValue::Null}};
    if (s.valueArea) out["valueArea"] = QJsonObject{{"pocRow", qint64(s.valueArea->poc)},
        {"lowRow", qint64(s.valueArea->lowRow)}, {"highRow", qint64(s.valueArea->highRow)}};
    return out;
}
QJsonValue runJson(const std::optional<p::LevelRun>& run) {
    if (!run) return QJsonValue::Null;
    const char* end = run->end == p::LevelEnd::Touched ? "touched" : run->end == p::LevelEnd::Open ? "open" : "unresolved";
    return QJsonObject{{"row", qint64(run->row)}, {"price2", qint64(run->price2)}, {"fromMs", qint64(run->fromMs)}, {"toMs", qint64(run->toMs)}, {"end", end}};
}
QJsonObject nakedJson(const p::NakedLevels& levels) {
    return {{"poc", runJson(levels.poc)}, {"vah", runJson(levels.vah)}, {"val", runJson(levels.val)}};
}
}
namespace chart {
ProfileFeed::ProfileFeed() : enabled_(qEnvironmentVariable("SENTINEL_PROFILE_DATA") == "1") {
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &ProfileFeed::refresh);
}
ProfileFeed::~ProfileFeed() {
    disconnect(changed_); // clearSelection emits; the bound chart view may already be gone
    if (controller_) controller_->clearSelection();
}
void ProfileFeed::setController(ProfileStreamController* controller) {
    if (controller_ && controller_ != controller) controller_->clearSelection();
    disconnect(changed_);
    controller_ = controller;
    if (controller_) changed_ = connect(controller_, &ProfileStreamController::profilesChanged, this, &ProfileFeed::profilesChanged);
    applyLevels();
    refresh(); emit profilesChanged();
}
void ProfileFeed::bind(ChartViewController& view) {
    ports_.symbol = [&view] { return view.session().symbol; };
    ports_.zone = [] { return DisplayTime::instance().timeZone(); };
    ports_.window = [&view] {
        const auto cam = view.camera().rasterCameraNow();
        const auto s = view.snapshot();
        return cam.valid ? std::pair<int64_t, int64_t>{int64_t(std::floor(cam.drawnStartMs)), int64_t(std::ceil(cam.drawnEndMs))}
                         : std::pair<int64_t, int64_t>{s.start, s.end};
    };
    connect(view.viewPtr(), &GridViewState::viewportChanged, this, &ProfileFeed::onFrameChanged);
    connect(view.viewPtr(), &GridViewState::panVisualOffsetChanged, this, &ProfileFeed::onFrameChanged);
    connect(&view, &ChartViewController::symbolChanged, this, &ProfileFeed::refresh);
    connect(&DisplayTime::instance(), &DisplayTime::zoneChanged, this, &ProfileFeed::refresh);
}
void ProfileFeed::bindSource(IGridDataSource& source) {
    auto* remote = qobject_cast<RemoteGridDataSource*>(&source);
    setController(remote ? &remote->profiles() : nullptr);
}
void ProfileFeed::setUnit(SessionCalendar::Unit unit) { unit_ = unit; refresh(); }
void ProfileFeed::setEnabled(bool enabled) {
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    if (!enabled_) { timer_.stop(); if (controller_) controller_->clearSelection(); }
    else { refresh(); }
    emit profilesChanged();
}
void ProfileFeed::onFrameChanged() { if (enabled_ && !timer_.isActive()) timer_.start(0); }
void ProfileFeed::refresh() {
    timer_.stop();
    if (!enabled_ || !controller_ || !ports_.symbol || !ports_.window || !ports_.zone) return;
    const auto [from, to] = ports_.window();
    controller_->setViewport(ports_.symbol(), from, to, ports_.zone(), unit_);
}
ProfileSnapshotPtr ProfileFeed::data() const {
    if (!enabled_ || !controller_) return {};
    const auto data = controller_->snapshot();
    // The controller keeps the previous publication during a selection change.
    if (ports_.symbol && data->symbol != ports_.symbol().toStdString()) return {};
    return data;
}
void ProfileFeed::setLookSettings(ProfileLookSettings* look) {
    if (look_) disconnect(look_, nullptr, this, nullptr);
    look_ = look;
    if (!look_) return;
    // The session unit selects new calendar specs; squares and measure re-fold cached data.
    connect(look_, &ProfileLookSettings::sessionChanged, this, [this] { if (look_) setUnit(look_->unit()); });
    connect(look_, &ProfileLookSettings::changed, this, &ProfileFeed::applyLevels);
    setUnit(look_->unit());
    applyLevels();
}
void ProfileFeed::applyLevels() {
    // The worker scans naked levels only while they are drawn.
    if (controller_) controller_->setLevels(look_ && look_->naked() != QLatin1String("off"));
}
const ProfileLookSettings* ProfileFeed::lookSettings() const { return look_; }
QString ProfileFeed::measure() const { return look_ ? look_->measure() : QStringLiteral("time"); }
void ProfileFeed::setMeasure(const QString& value) { if (look_) look_->setMeasure(value); }
QJsonObject ProfileFeed::resultJson(const ProfileResult& result) {
    const auto& d = result.profile->data();
    const auto& c = d.coverage;
    const QString state = c.hasHoles() ? "hole" : c.building() ? "building" : "complete";
    qint64 traded = 0, occupied = 0;
    if (result.periods)
        for (const auto& period : *result.periods) {
            traded += !period.rows.empty();
            for (const auto& run : period.rows) occupied += run.highRow - run.lowRow + 1;
        }
    return {{"title", QString::fromStdString(result.title)}, {"startMs", qint64(d.spec.t0)}, {"endMs", qint64(d.spec.t1)}, {"periodLenMs", qint64(d.spec.periodLen)},
        {"tickUnits", qint64(d.grid.profileTick)}, {"priceScale", qint64(d.grid.priceScale)}, {"baseScale", qint64(d.grid.baseScale)},
        {"time", statsJson(result.time)}, {"volume", statsJson(result.volume)},
        {"naked", QJsonObject{{"time", nakedJson(result.nakedTime)}, {"volume", nakedJson(result.nakedVolume)}}},
        {"periods", QJsonObject{{"count", qint64(result.periods ? result.periods->size() : 0)},
                                {"traded", traded}, {"occupiedRows", occupied}}},
        {"coverage", QJsonObject{{"state", state}, {"completeMinutes", qint64(c.complete)},
            {"unrecordedMinutes", qint64(c.unrecorded)}, {"partialMinutes", qint64(c.partial)},
            {"buildingMinutes", qint64(c.live)}}}};
}
QJsonObject ProfileFeed::snapshot() {
    if (!enabled_) return {{"status", "disabled"}, {"profiles", QJsonArray{}}};
    if (!controller_ || !ports_.window || !ports_.zone) return {{"status", "unavailable"}, {"profiles", QJsonArray{}}};
    const auto data = controller_->snapshot();
    const auto [from, to] = ports_.window();
    QJsonArray profiles;
    for (const auto& result : data->profiles) {
        const auto& spec = result.profile->data().spec;
        if (spec.t0 < to && spec.t1 > from) profiles.append(resultJson(result));
    }
    return {{"status", data->error.empty() ? (profiles.empty() ? "building" : "ready") : "unavailable"},
        {"error", QString::fromStdString(data->error)}, {"profiles", profiles},
        {"unit", SessionCalendar::unitName(unit_)},
        {"zone", QString::fromUtf8(ports_.zone().id())},
        {"slabBytes", qint64(data->slabBytes)}, {"slabBudget", qint64(data->slabBudget)}, {"slabCount", qint64(data->slabCount)},
        {"chunkBytes", qint64(data->chunkBytes)}, {"chunkWantedBytes", qint64(data->chunkWantedBytes)}};
}
} // namespace chart
