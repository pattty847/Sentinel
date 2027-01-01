#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QJsonObject>
#include <QtGlobal>
#include <optional>
#include <vector>
#include "../render/heatmap/HeatmapWalls.hpp"
#include "../models/ChartInterval.hpp"
#include "marketdata/ExecutionVolumeGroups.hpp"

namespace AgentApi {

struct Request {
    QByteArray method;
    QString path;
    QString query;
    QByteArray body;
};

struct ParseResult {
    enum class Kind { Incomplete, Complete, Error } kind = Kind::Incomplete;
    Request request;
    int status = 0;
    QString code;
    QString message;
};

struct ValidationResult {
    int status = 200;
    QString code;
    QString message;
    QString screenshotName;
    QString screenshotTarget = "main";
    qint64 startMs = 0;
    qint64 endMs = 0;
    qint64 timeframeMs = 0;
    qint64 windowMs = 60000;
    int limit = 100;
    int levels = 20;
    heatmap::WallQuery walls;
    QString afterOperation;
    int waitMs = 0;
};

struct InputCommand {
    QString kind, target;
    double x = 0, y = 0;
    int deltaY = 0;
    QStringList modifiers;
};

struct ControlApply {
    int status = 200;
    QString code, message;
    QJsonObject data;
    quint64 viewportVersion = 0;
    QString pendingSymbol;
};

struct TickSource {
    QString stream;
    quint64 generation, revision;
};
// The live 1 BTC series behind a reply. One revision owns the groups, their
// slots and the separators together: a page of another revision is stale.
struct VolumeSource {
    QString stream;
    quint64 generation = 0, revision = 0;
    qint64 groups = 0;     // priced groups the chart holds
    qint64 separators = 0; // unpriced slots between or after them. Each hides an unknown number of trades
    qint64 retained = 0;   // groups the worker retains, delivered or not
    bool cropped = false;  // some retained groups are outside the delivered window
};
struct Metadata {
    QString sessionId;
    QString symbol;
    quint64 selectionEpoch = 0;
    qint64 observedAtMs = 0;
    bool stale = false;
    QString coverage = "unknown";
    bool truncated = false;
    std::optional<TickSource> ticks{};
    std::optional<VolumeSource> volume{};
};

struct StateSnapshot {
    Metadata meta;
    std::optional<double> frameP50Ms;
    std::optional<double> frameP95Ms;
    std::optional<double> renderRateHz;
    std::optional<bool> frameIdle;
    bool connected = false;
    QJsonObject lastSubscriptionRefusal;
    bool serverConfigReady = false;
    QString serverHost;
    std::optional<int> serverPort;
    std::optional<QStringList> defaultSymbols;
    std::optional<QList<qint64>> configuredTimeframesMs;
    std::optional<QList<qint64>> servedTimeframesMs;
    std::optional<qint64> activeTimeframeMs;
    std::optional<int> retentionColumns;
    std::optional<double> tickSize;
    std::optional<double> bandPct;
    std::optional<double> candleBpsFast;
    std::optional<int> candleTickMultFast;
    std::optional<qint64> candleSilenceMsFast;
    std::optional<double> candleVolumeFast;
    std::optional<double> candleTickSize;
    std::optional<qint64> candleCoalesceMs;
    std::optional<qint64> heatmapReceivedAtMs;
    std::optional<qint64> candlesReceivedAtMs;
    std::optional<qint64> bookReceivedAtMs;
    std::optional<qint64> tradesReceivedAtMs;
    std::optional<bool> heatmapLayer;
    std::optional<bool> candlesLayer;
    std::optional<bool> footprintLayer;
    QJsonObject footprintSettings;
    std::optional<bool> profilesLayer;
    std::optional<QString> profileMeasure, profileSquares, profileSession, profileNaked;
    std::optional<bool> ladderLayer;
    std::optional<bool> wallRadarLayer;
    std::optional<QString> tpoTheme;
};

struct ViewportSnapshot {
    Metadata meta;
    std::optional<qint64> startMs;
    std::optional<qint64> endMs;
    // The stored span on the time axis: endMs - startMs without the weekends the axis skips.
    std::optional<qint64> axisSpanMs;
    std::optional<bool> skipsWeekends; // 1D stock charts only
    std::optional<double> priceMin;
    std::optional<double> priceMax;
    std::optional<qint64> heatmapTimeframeMs;
    std::optional<qint64> candleTimeframeMs;
    std::optional<bool> followLive;
    std::optional<bool> autoScale; // auto price scale (price follows the visible candles)
    std::optional<bool> lockMid; // lock to mid (price centred on the book mid)
    std::optional<quint64> viewportVersion;
    std::optional<double> widthPx;
    std::optional<double> heightPx;
    // The last drawn frame's raster camera: its window, row rung, actual device
    // pixels per time column (fractional at wide zooms), and device pixel ratio.
    struct Drawn {
        double startMs = 0, endMs = 0, priceMin = 0, priceMax = 0;
        int rowPx = 0;
        double colPx = 0;
        double dpr = 1;
    };
    std::optional<Drawn> drawn;
};

struct CandleRow {
    qint64 startMs = 0, endMs = 0;
    double open = 0, high = 0, low = 0, close = 0, volume = 0;
    bool closed = false;
    qint64 seq = 0;
    qint64 exchangeMs = 0; // first observed execution, on a non-clock axis only
    TradeIdCoverage ticks{};
    std::optional<sentinel::marketdata::VolumeGroup> group{}; // the live 1 BTC series only
};
struct CandleSnapshot {
    Metadata meta;
    std::vector<CandleRow> bars;
    std::optional<qint64> nextStartMs;
    qint64 timeframeMs = 0; // selected step even on an empty page
};

struct BookLevel { double price = 0, qty = 0; };
struct BookSnapshot {
    Metadata meta;
    std::optional<double> bestBid, bestAsk, spread;
    std::vector<BookLevel> bids, asks;
    bool bandLimited = true;
    std::optional<double> bandMin, bandMax;
    std::optional<qint64> receivedAtMs;
    bool scanLimited = false;
};

struct TradeRow {
    qint64 receivedAtMs = 0;
    quint64 selectionEpoch = 0;
    QString id;
    QString side = "unknown";
    double price = 0, qty = 0;
    std::optional<qint64> eventTimeMs;
};
struct TradeSummary {
    quint64 count = 0;
    double buyQty = 0, sellQty = 0, unknownQty = 0, deltaQty = 0;
    std::optional<double> vwap;
};
struct TradesSnapshot {
    Metadata meta;
    std::vector<TradeRow> trades;
    TradeSummary summary;
    bool retentionLimited = false;
};

struct WallsSnapshot {
    Metadata meta;
    heatmap::WallsSnapshot data;
};

class TradeTape {
public:
    static constexpr size_t Capacity = 10000;
    static constexpr qint64 RetentionMs = 900000;
    void append(TradeRow row);
    TradesSnapshot snapshot(Metadata meta, qint64 windowMs, size_t limit) const;
private:
    // Allocate the fixed-capacity ring once, outside the caller's stack.
    std::vector<TradeRow> m_rows = std::vector<TradeRow>(Capacity);
    size_t m_head = 0, m_count = 0;
    qint64 m_lastEvictedAtMs = 0;
    quint64 m_epoch = 0;
};

} // namespace AgentApi
