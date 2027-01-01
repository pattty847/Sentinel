#pragma once
#include "chart/core/CvdSeries.hpp"
#include "chart/core/FootprintLod.hpp"
#include <cmath>
#include <functional>
#include <QObject>
#include <QPointer>
#include <QPointF>
#include <QJsonObject>
#include <string_view>

namespace chart {
class LayerVisibility : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool flowFooter READ flowFooter WRITE writeFlowFooter NOTIFY layerVisibilityChanged)
    Q_PROPERTY(int cvdStripPx READ cvdStripPx WRITE writeCvdStripPx NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString cvdReset READ cvdReset WRITE writeCvdReset NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString cvdStyle READ cvdStyle WRITE writeCvdStyle NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString cvdFillAnchor READ cvdFillAnchor WRITE writeCvdFillAnchor NOTIFY layerVisibilityChanged)
    // Local to this chart session. Label toggles never request market data.
    Q_PROPERTY(bool lastPrice READ lastPrice WRITE setLastPrice NOTIFY axisLabelsChanged)
    Q_PROPERTY(bool barCountdown READ barCountdown WRITE setBarCountdown NOTIFY axisLabelsChanged)
    // "adaptive": thinned text columns. "exact": every bucket is a cell, with a readout row.
    Q_PROPERTY(QString footerMode READ footerMode WRITE writeFooterMode NOTIFY layerVisibilityChanged)
    Q_PROPERTY(int rsiStripPx READ rsiStripPx WRITE writeRsiStripPx NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString paneOrder READ paneOrder NOTIFY paneOrderChanged)
    Q_PROPERTY(QObject* paneModel READ paneModel NOTIFY paneModelChanged)
    Q_PROPERTY(int primaryField READ primaryField NOTIFY primaryFieldChanged)
    Q_PROPERTY(bool heatmapLayerEnabled READ heatmapEnabled NOTIFY layerVisibilityChanged)
    Q_PROPERTY(bool footprintLayerEnabled READ footprintEnabled NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString footprintFill READ footprintFill WRITE writeFootprintFill NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString footprintIntensity READ footprintIntensity WRITE writeFootprintIntensity NOTIFY layerVisibilityChanged)
    Q_PROPERTY(bool candlesVisible READ candlesVisible WRITE setCandlesVisible NOTIFY layerVisibilityChanged)
    Q_PROPERTY(QString footprintCandle READ footprintCandle WRITE writeFootprintCandle NOTIFY layerVisibilityChanged)
    Q_PROPERTY(double footprintDustNotional READ footprintDustNotional WRITE writeFootprintDustNotional NOTIFY layerVisibilityChanged)
    Q_PROPERTY(bool footprintNumbers READ footprintNumbers WRITE writeFootprintNumbers NOTIFY layerVisibilityChanged)
    Q_PROPERTY(bool profilesLayerEnabled READ profilesEnabled WRITE setProfilesEnabled NOTIFY layerVisibilityChanged)
    // The book ladder strip (independent of the primary field; off by default).
    Q_PROPERTY(bool ladderLayerEnabled READ ladderEnabled NOTIFY layerVisibilityChanged)
    Q_PROPERTY(int ladderWidthPx READ ladderWidthPx NOTIFY layerVisibilityChanged)
    // Wall radar on the ladder (works only while the ladder is on; off by default) and its
    // threshold: a multiple of that side's median row size.
    Q_PROPERTY(bool wallRadarEnabled READ wallRadarEnabled NOTIFY layerVisibilityChanged)
    Q_PROPERTY(double wallMultiple READ wallMultiple NOTIFY layerVisibilityChanged)
public:
    static constexpr int kLadderWidthPx = 64, kLadderMinWidthPx = 60, kLadderMaxWidthPx = 240;
    static constexpr double kWallMultiple = 4, kWallMinMultiple = 1.5, kWallMaxMultiple = 20;
    std::function<void(std::string_view, bool, bool)> report;
    std::function<void()> requestUpdate;

    bool supportsFlowPanes() const { return !candlesOnly_; }
    QObject* paneModel() const { return paneModel_; }
    void setPaneModel(QObject* model) {
        if (paneModel_ == model) return;
        paneModel_ = model;
        emit paneModelChanged();
    }
    QString paneOrder() const { return order_; }
    void setPaneOrder(const QString& order) {
        if (order_ == order) return;
        order_ = order;
        emit paneOrderChanged();
    }
    void rememberHeights(int cvd, int rsi) {
        lastCvdHeight_ = cvd > 0 ? cvd : 130;
        lastRsiHeight_ = rsi > 0 ? rsi : 120;
    }
    bool flowFooter() const { return !candlesOnly_ && flowFooter_; }
    void setFlowFooter(bool enabled) {
        if (flowFooter_ == enabled) return;
        flowFooter_ = enabled;
        changed("flowFooter", enabled);
        emit cvdHistoryChanged();
    }
    void writeFlowFooter(bool enabled) {
        setFlowFooter(enabled);
        emit indicatorSettingsRequested({{"flowFooter", enabled}});
    }
    bool footerCells() const { return footerCells_; }
    QString footerMode() const { return footerCells_ ? QStringLiteral("exact") : QStringLiteral("adaptive"); }
    void setFooterMode(const QString& mode) {
        if ((mode != "exact" && mode != "adaptive") || mode == footerMode()) return;
        footerCells_ = mode == "exact";
        changed("footerMode", footerCells_);
    }
    void writeFooterMode(const QString& mode) {
        setFooterMode(mode);
        if (footerMode() == mode) emit indicatorSettingsRequested({{"footerMode", mode}});
    }
    int cvdStripPx() const { return candlesOnly_ ? 0 : cvdStrip_; }
    CvdReset cvdResetRule() const { return cvdReset_; }
    QString cvdReset() const {
        if (cvdReset_ == CvdReset::Visible) return QStringLiteral("visible");
        if (cvdReset_ == CvdReset::Day) return QStringLiteral("day");
        return cvdReset_ == CvdReset::Week ? QStringLiteral("week") : QStringLiteral("session");
    }
    QString cvdStyle() const { return cvdArea_ ? QStringLiteral("area") : QStringLiteral("line"); }
    QString cvdFillAnchor() const { return cvdFillAnchor_; }
    void setCvdStripPx(int px) {
        px = std::clamp(px, 0, 400);
        if (cvdStrip_ == px) return;
        const bool gateChanged = (cvdStrip_ == 0) != (px == 0);
        if (px > 0) lastCvdHeight_ = px;
        cvdStrip_ = px; changed("cvdStripPx", px > 0);
        if (gateChanged) emit cvdHistoryChanged();
    }
    int rsiStripPx() const { return candlesOnly_ ? 0 : rsiStrip_; }
    void setRsiStripPx(int px) {
        px = std::clamp(px, 0, 400);
        if (rsiStrip_ == px) return;
        if (px > 0) lastRsiHeight_ = px;
        rsiStrip_ = px; changed("rsiStripPx", px > 0);
    }
    void showCvd(bool show) { writeCvdStripPx(show ? lastCvdHeight_ : 0); }
    void showRsi(bool show) { writeRsiStripPx(show ? lastRsiHeight_ : 0); }
    void writeRsiStripPx(int px) {
        setRsiStripPx(px);
        emit indicatorSettingsRequested({{"rsiStripPx", rsiStrip_}});
    }
    void setCvdReset(const QString& value) {
        if (value != "visible" && value != "day" && value != "week" && value != "session") return;
        const auto reset = value == "visible" ? CvdReset::Visible :
            value == "day" ? CvdReset::Day : value == "week" ? CvdReset::Week : CvdReset::Session;
        if (cvdReset_ == reset) return;
        cvdReset_ = reset; changed("cvdReset", true);
        if (cvdStrip_ > 0 || flowFooter_) emit cvdHistoryChanged();
    }
    void refreshCvdSessionHistory() {
        if (cvdReset_ == CvdReset::Session) refreshCvdHistory();
    }
    void refreshCvdHistory() {
        if ((cvdStrip_ > 0 || flowFooter_) && cvdReset_ != CvdReset::Visible) emit cvdHistoryChanged();
    }
    void setCvdStyle(const QString& value) {
        if (value != "line" && value != "area") return;
        setFootprintOption(cvdArea_, value == "area", "cvdStyle");
    }
    void setCvdFillAnchor(const QString& value) {
        if (value != "auto" && value != "zero" && value != "edge" && value != "none") return;
        if (cvdFillAnchor_ == value) return;
        cvdFillAnchor_ = value; changed("cvdFillAnchor", true);
    }
    void writeCvdStripPx(int px) {
        setCvdStripPx(px);
        emit indicatorSettingsRequested({{"cvdStripPx", cvdStrip_}});
    }
    void writeCvdReset(const QString& value) {
        setCvdReset(value);
        if (cvdReset() == value) emit indicatorSettingsRequested({{"cvdReset", value}});
    }
    void writeCvdStyle(const QString& value) {
        setCvdStyle(value);
        if (cvdStyle() == value) emit indicatorSettingsRequested({{"cvdStyle", value}});
    }
    void writeCvdFillAnchor(const QString& value) {
        setCvdFillAnchor(value);
        if (cvdFillAnchor_ == value) emit indicatorSettingsRequested({{"cvdFillAnchor", value}});
    }
    void setCandlesOnly(bool value) {
        if (candlesOnly_ == value) return;
        candlesOnly_ = value;
        emit layerVisibilityChanged();
        emit primaryFieldChanged();
    }
    int primaryField() const { return primaryField_; }
    // Preferences survive a temporary instrument restriction. Renderers use the masked getters.
    bool heatmapRequested() const { return heatmap_; }
    bool footprintRequested() const { return footprint_; }
    bool profilesRequested() const { return profiles_; }
    bool heatmapEnabled() const { return !candlesOnly_ && heatmap_; }
    bool footprintEnabled() const { return !candlesOnly_ && footprint_; }
    FootprintFill footprintFillMode() const { return footprintFill_; }
    QString footprintFill() const {
        if (footprintFill_ == FootprintFill::Length) return QStringLiteral("length");
        return footprintFill_ == FootprintFill::Both ? QStringLiteral("both") : QStringLiteral("brightness");
    }
    QString footprintIntensity() const { return footprintWindowIntensity_ ? QStringLiteral("window") : QStringLiteral("bar"); }
    bool candlesVisible() const { return candlesVisible_; }
    void setCandlesVisible(bool visible) {
        if (candlesVisible_ == visible) return;
        candlesVisible_ = visible;
        if (requestUpdate) requestUpdate();
        emit layerVisibilityChanged();
    }
    QString footprintCandle() const { return footprintSpine_ ? QStringLiteral("spine") : QStringLiteral("full"); }
    double footprintDustNotional() const { return footprintDust_; }
    bool footprintNumbers() const { return footprintNumbers_; }
    void setFootprintFill(const QString& value) {
        if (value != "brightness" && value != "length" && value != "both") return;
        const auto fill = value == "length" ? FootprintFill::Length :
            value == "both" ? FootprintFill::Both : FootprintFill::Intensity;
        if (footprintFill_ == fill) return;
        footprintFill_ = fill;
        changed("footprintFill", fill != FootprintFill::Intensity);
    }
    void setFootprintIntensity(const QString& value) {
        if (value != "bar" && value != "window") return;
        const bool window = value == "window";
        if (window == footprintWindowIntensity_) return;
        footprintWindowIntensity_ = window;
        changed("footprintIntensity", window);
    }
    void setFootprintCandle(const QString& value) {
        if (value != "spine" && value != "full") return;
        setFootprintOption(footprintSpine_, value == "spine", "footprintCandle");
    }
    void setFootprintDustNotional(double value) {
        if (!std::isfinite(value) || value < 0 || value == footprintDust_) return;
        footprintDust_ = value; changed("footprintDustNotional", value > 0);
    }
    void writeFootprintDustNotional(double value) {
        setFootprintDustNotional(value);
        if (value == footprintDust_) emit indicatorSettingsRequested({{"footprintDustNotional", value}});
    }
    void setFootprintNumbers(bool value) { setFootprintOption(footprintNumbers_, value, "footprintNumbers"); }
    void writeFootprintFill(const QString& value) {
        setFootprintFill(value);
        if (value == footprintFill()) emit indicatorSettingsRequested({{"footprintFill", value}});
    }
    void writeFootprintIntensity(const QString& value) {
        setFootprintIntensity(value);
        if (value == footprintIntensity()) emit indicatorSettingsRequested({{"footprintIntensity", value}});
    }
    void writeFootprintCandle(const QString& value) {
        setFootprintCandle(value);
        if (value == footprintCandle()) emit indicatorSettingsRequested({{"footprintCandle", value}});
    }
    void writeFootprintNumbers(bool value) {
        setFootprintNumbers(value);
        emit indicatorSettingsRequested({{"footprintNumbers", value}});
    }
    Q_INVOKABLE void openPriceAxisMenu(QPointF global);
    bool lastPrice() const { return lastPrice_; }
    void setLastPrice(bool on) {
        if (lastPrice_ == on) return;
        lastPrice_ = on;
        emit axisLabelsChanged();
    }
    bool barCountdown() const { return barCountdown_; }
    void setBarCountdown(bool on) {
        if (barCountdown_ == on) return;
        barCountdown_ = on;
        emit axisLabelsChanged();
    }
    bool profilesEnabled() const { return !candlesOnly_ && profiles_; }
    Q_INVOKABLE void setProfilesEnabled(bool enabled) { setLayerEnabled("profiles", enabled); }
    bool ladderEnabled() const { return !candlesOnly_ && ladder_; }
    int ladderWidthPx() const { return ladderEnabled() ? ladderWidth_ : 0; }
    // The strip width while the ladder is on, clamped to [kLadderMinWidthPx, kLadderMaxWidthPx].
    int ladderWidthSetting() const { return ladderWidth_; }
    bool wallRadarEnabled() const { return !candlesOnly_ && wallRadar_; }
    double wallMultiple() const { return wallMultiple_; }
    // Clamped to [kWallMinMultiple, kWallMaxMultiple]; a non-finite value is ignored.
    void setWallMultiple(double multiple) {
        if (!std::isfinite(multiple)) return;
        multiple = multiple < kWallMinMultiple ? kWallMinMultiple : multiple > kWallMaxMultiple ? kWallMaxMultiple : multiple;
        if (multiple == wallMultiple_) return;
        wallMultiple_ = multiple;
        if (requestUpdate) requestUpdate();
        emit layerVisibilityChanged();
    }
    void setLadderWidthPx(int px) {
        px = px < kLadderMinWidthPx ? kLadderMinWidthPx : px > kLadderMaxWidthPx ? kLadderMaxWidthPx : px;
        if (px == ladderWidth_) return;
        ladderWidth_ = px;
        if (!ladder_) return;
        if (requestUpdate) requestUpdate();
        emit layerVisibilityChanged();
    }

    void setPrimaryField(int field) {
        if (primaryField_ == field) return;
        primaryField_ = field;
        if (field == 0) heatmap_ = true;
        else if (field == 1) footprint_ = true;
        if (report) report("primaryField", false, false);
        if (requestUpdate) requestUpdate();
        emit primaryFieldChanged();
        emit layerVisibilityChanged();
    }

    // Independent layer patches preserve every other layer; primary-field UI
    // selection continues to use the exclusive setters below.
    void setLayerEnabled(std::string_view name, bool enabled) {
        bool* layer = nullptr;
        if (name == "heatmap") layer = &heatmap_;
        else if (name == "footprint") layer = &footprint_;
        else if (name == "profiles") layer = &profiles_;
        else if (name == "ladder") layer = &ladder_;
        else if (name == "wallRadar") layer = &wallRadar_;
        if (!layer || *layer == enabled) return;
        *layer = enabled;
        changed(name, enabled);
    }

    Q_INVOKABLE void setLadderEnabled(bool enabled) { setLayerEnabled("ladder", enabled); }
    Q_INVOKABLE void setWallRadarEnabled(bool enabled) { setLayerEnabled("wallRadar", enabled); }

    Q_INVOKABLE void setHeatmapEnabled(bool enabled) {
        if (heatmap_ == enabled) {
            if (report) report("heatmap", enabled, true);
            return;
        }
        heatmap_ = enabled;
        changed("heatmap", enabled);
    }

    Q_INVOKABLE void setFootprintEnabled(bool enabled) {
        if (footprint_ == enabled) {
            if (report) report("footprint", enabled, true);
            return;
        }
        footprint_ = enabled;
        changed("footprint", enabled);
    }
signals:
    void paneModelChanged();
    void paneOrderChanged();
    void paneSettingsRequested(const QString& section);
    void cvdHistoryChanged();
    void footprintSnapshotPosted();
    void cvdSnapshotPosted(); // what the CVD pane's coverage detail reads may differ
    void indicatorSettingsRequested(const QJsonObject& patch);
    void primaryFieldChanged();
    void layerVisibilityChanged();
    void axisLabelsChanged();
private:
    void setFootprintOption(bool& option, bool value, std::string_view name) {
        if (option == value) return;
        option = value;
        changed(name, value);
    }
    bool flowFooter_ = false, footerCells_ = true;
    QPointer<QObject> paneModel_;
    QString order_ = QStringLiteral("volume,cvd,rsi");
    bool lastPrice_ = true, barCountdown_ = false;
    int cvdStrip_ = 0, rsiStrip_ = 0;
    int lastCvdHeight_ = 130, lastRsiHeight_ = 120; // retain an explicit resize across hide/show
    CvdReset cvdReset_ = CvdReset::Visible;
    QString cvdFillAnchor_ = QStringLiteral("auto");
    bool cvdArea_ = false;
    double footprintDust_ = 2500;
    FootprintFill footprintFill_ = FootprintFill::Intensity;
    bool footprintWindowIntensity_ = false, footprintSpine_ = true, footprintNumbers_ = true;
    void changed(std::string_view field, bool enabled) {
        if (report) report(field, enabled, false);
        if (requestUpdate) requestUpdate();
        emit layerVisibilityChanged();
    }
    bool candlesVisible_ = true;
    bool candlesOnly_ = false;
    int primaryField_ = 0;
    bool heatmap_ = true;
    bool footprint_ = false;
    bool profiles_ = false;
    bool ladder_ = false;
    int ladderWidth_ = kLadderWidthPx;
    bool wallRadar_ = false;
    double wallMultiple_ = kWallMultiple;
};
} // namespace chart
