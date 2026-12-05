#include "HeatmapTelemetryDock.hpp"
#include "../themes/ThemePalette.hpp"
#include <QIcon>
#include <QTransform>
#include <QCloseEvent>
#include <QGridLayout>
#include <QLabel>
#include <QPainter>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>
#include <QToolButton>
#include <cmath>
#include <limits>

// The lab's frame-time graph: the last 90 samples (one per poll), 0..33.3 ms.
class HeatmapFrameGraph : public QWidget {
public:
    explicit HeatmapFrameGraph(const std::vector<double> &history, QWidget *parent)
        : QWidget(parent), history_(history) {
        setObjectName("frameGraph");
        setMinimumHeight(70);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), theme::surface());
        p.setPen(QColor("#999999"));
        p.drawText(4, p.fontMetrics().ascent() + 2, "33.3 ms");
        p.drawText(4, height() - 4, "0 ms");
        p.setPen(QColor("#263B48"));
        p.drawLine(0, height() / 2, width(), height() / 2);
        if (history_.size() < 2) return;
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(QColor("#5DD4D8"), 1.5));
        QPolygonF line;
        for (size_t i = 0; i < history_.size(); ++i)
            line << QPointF(double(i) * width() / 89.0, height() - std::min(history_[i], 33.3) / 33.3 * height());
        p.drawPolyline(line);
    }
private:
    const std::vector<double> &history_;
};

namespace {
bool known(const QVariantMap &m, const char *key) { return m.contains(key) && m.value(key).isValid() && !m.value(key).isNull(); }
double num(const QVariantMap &m, const char *key) {
    bool ok = false;
    const double value = m.value(key).toDouble(&ok);
    return known(m, key) && ok && std::isfinite(value) ? value : std::numeric_limits<double>::quiet_NaN();
}
QString money(double v) { return v > 0 ? QStringLiteral("$") + QString::number(v, 'g', 12) : QStringLiteral("-"); }
QString mb(const QVariantMap &m, const char *key) { return std::isfinite(num(m, key)) ? QString::number(num(m, key) / 1048576.0, 'f', 1) + " MB" : QStringLiteral("Unknown"); }
QString integer(const QVariantMap &m, const char *key) { return known(m, key) ? QString::number(m.value(key).toLongLong()) : QStringLiteral("Unknown"); }
QString ms(const QVariantMap &m, const char *key, int decimals) {
    return QString::number(num(m, key), 'f', decimals) + " ms";
}
QString text(const QVariantMap &m, const char *key) {
    const QString v = m.value(key).toString();
    return v.isEmpty() ? QStringLiteral("-") : v;
}
} // namespace

HeatmapTelemetryDock::HeatmapTelemetryDock(QWidget *parent)
    : DockablePanel("heatmapTelemetryDock", "Heatmap Telemetry", parent) {
    m_timer = new QTimer(this);
    m_timer->setInterval(kRefreshMs);
    connect(m_timer, &QTimer::timeout, this, &HeatmapTelemetryDock::refresh);
    connect(this, &QDockWidget::visibilityChanged, this, &HeatmapTelemetryDock::setExposed);
    buildUi();
    setMinimumWidth(kMinimumWidth); // labels and values side by side, as the lab panel
}

void HeatmapTelemetryDock::addSection(const QString &title) {
    auto *label = new QLabel(title, m_table);
    label->setStyleSheet("QLabel { color: #d0d0d0; font-weight: 700; padding-top: 6px; }");
    m_grid->addWidget(label, m_grid->rowCount(), 0, 1, 2);
}

void HeatmapTelemetryDock::addRow(const QString &name, const QString &key,
                                  std::function<QString(const QVariantMap &)> format) {
    const int row = m_grid->rowCount();
    auto *label = new QLabel(name, m_table);
    label->setStyleSheet("QLabel { color: #a0a0a0; }");
    auto *value = new QLabel("-", m_table);
    value->setObjectName("telemetry." + key);
    value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    value->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred); // a long value never widens the dock
    value->setStyleSheet("QLabel { color: #ddd; }");
    m_grid->addWidget(label, row, 0);
    m_grid->addWidget(value, row, 1);
    m_rows.push_back({key, value, std::move(format)});
}

void HeatmapTelemetryDock::buildUi() {
    if (m_grid) return;
    auto *outer = new QVBoxLayout(m_contentWidget);
    outer->setContentsMargins(8, 8, 8, 8);
    m_contentWidget->setStyleSheet(theme::themed("QWidget { background-color: @surface; }"));
    m_healthSummary = new QLabel("Initializing", m_contentWidget);
    m_healthSummary->setObjectName("telemetry.marketHealth");
    m_healthSummary->setWordWrap(true);
    m_healthSummary->setStyleSheet("color: #ddd; font-weight: bold;");
    m_healthSummary->setTextFormat(Qt::PlainText);
    outer->addWidget(m_healthSummary);
    // Collapsed health: two groups of dim keys and plain values; colour only marks a non-normal state.
    auto* health = new QWidget(m_contentWidget);
    health->setObjectName("telemetry.marketGrid");
    m_healthGrid = new QGridLayout(health);
    m_healthGrid->setContentsMargins(0, 4, 0, 4);
    m_healthGrid->setHorizontalSpacing(16);
    m_healthGrid->setVerticalSpacing(2);
    m_healthGrid->setColumnStretch(1, 1);
    auto group = [this, health](const QString& title) {
        auto* label = new QLabel(title, health);
        label->setStyleSheet(QStringLiteral("color:%1; padding-top:4px;").arg(theme::text2().name()));
        m_healthGrid->addWidget(label, m_healthGrid->rowCount(), 0, 1, 2);
    };
    auto fact = [this, health](HealthFact id, const QString& key) {
        const int row = m_healthGrid->rowCount();
        auto* name = new QLabel(key, health);
        name->setStyleSheet(QStringLiteral("color:%1;").arg(theme::text3().name()));
        auto* value = new QLabel(health);
        value->setObjectName(QStringLiteral("telemetry.health.%1").arg(int(id)));
        value->setTextFormat(Qt::PlainText);
        m_healthGrid->addWidget(name, row, 0);
        m_healthGrid->addWidget(value, row, 1);
        m_healthFacts[size_t(id)] = {name, value};
        setHealthFact(id, QStringLiteral("Unknown"), Tone::Unknown);
    };
    group("Transport");
    fact(HealthFact::Connection, "Connection");
    fact(HealthFact::Subscription, "Subscription");
    fact(HealthFact::BookAge, "Book age");
    group("Chart data");
    fact(HealthFact::HeatmapAge, "Heatmap age");
    fact(HealthFact::History, "History");
    fact(HealthFact::Loading, "Loading");
    fact(HealthFact::OldPicture, "Old picture shown");
    m_healthReason = new QLabel(health);
    m_healthReason->setObjectName("telemetry.healthReason");
    m_healthReason->setWordWrap(true);
    m_healthReason->setTextFormat(Qt::PlainText);
    m_healthReason->setStyleSheet(QStringLiteral("color:%1;").arg(theme::warn().name()));
    m_healthReason->hide();
    m_healthGrid->addWidget(m_healthReason, m_healthGrid->rowCount(), 0, 1, 2);
    outer->addWidget(health);
    m_engineeringToggle = new QToolButton(m_contentWidget);
    m_engineeringToggle->setText("Engineering details");
    m_engineeringToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    // An 8 px dim chevron, smaller than its label (the arrow type drew a full-size glyph).
    m_chevronClosed = QIcon(QStringLiteral(":/svg/menu_chevron.svg"));
    QPixmap open = m_chevronClosed.pixmap(QSize(8, 8), 2.0).transformed(QTransform().rotate(90));
    open.setDevicePixelRatio(2.0); // drawn at 2x so the turned chevron stays crisp on Retina
    m_chevronOpen = QIcon(open);
    m_engineeringToggle->setIcon(m_chevronClosed);
    m_engineeringToggle->setIconSize(QSize(8, 8));
    m_engineeringToggle->setStyleSheet(QStringLiteral("QToolButton { color:%1; }").arg(theme::text3().name()));
    m_engineeringToggle->setCheckable(true);
    m_engineeringToggle->setAccessibleName("Show engineering telemetry");
    outer->addWidget(m_engineeringToggle);
    m_disabled = new QLabel(m_contentWidget);
    m_disabled->setObjectName("telemetryDisabled");
    m_disabled->setWordWrap(true);
    m_disabled->setAlignment(Qt::AlignCenter);
    m_disabled->setStyleSheet("QLabel { color: #8198A6; padding: 16px; }");
    m_disabled->setText("GPU renderer telemetry unavailable. Select the GPU renderer in Settings > Debug "
                        "and open a chart to inspect rendering metrics.");
    outer->addWidget(m_disabled);

    auto *scroll = new QScrollArea(m_contentWidget);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_table = new QWidget(scroll);
    m_grid = new QGridLayout(m_table);
    m_grid->setVerticalSpacing(2);
    m_grid->setColumnStretch(1, 1); // labels at their width, values take the rest
    scroll->setWidget(m_table);
    outer->addWidget(scroll, 1);
    // Keep health facts together at the top. Only the expanded engineering
    // panel may consume spare height; collapsed mode leaves it below the facts.
    outer->addStretch(1);
    const int collapsedSpace = outer->count() - 1;
    scroll->hide();
    connect(m_engineeringToggle, &QToolButton::toggled, this, [this, scroll, outer, collapsedSpace](bool on) {
        outer->setStretch(collapsedSpace, on ? 0 : 1);
        scroll->setVisible(on);
        m_engineeringToggle->setIcon(on ? m_chevronOpen : m_chevronClosed);
    });

    auto *title = new QLabel("RENDER TELEMETRY", m_table);
    title->setStyleSheet("QLabel { color: #d0d0d0; font-weight: 700; }");
    m_grid->addWidget(title, 0, 0, 1, 2);
    auto *graphLabel = new QLabel("Frame p50 · 0–33.3 ms · 90 samples / 22.5 s", m_table);
    graphLabel->setStyleSheet("QLabel { color: #AAB7C0; }");
    m_grid->addWidget(graphLabel, 1, 0, 1, 2);
    m_graph = new HeatmapFrameGraph(m_frameHistory, m_table);
    m_grid->addWidget(m_graph, 2, 0, 1, 2);

    addSection("TICK");
    addRow("Mode", "mode", [](const QVariantMap &m) { return text(m, "mode"); });
    addRow("Tick", "tick", [](const QVariantMap &m) { return money(num(m, "tick")); });
    addRow("Manual tick", "manualTick", [](const QVariantMap &m) { return money(num(m, "manualTick")); });
    addRow("h", "hysteresis", [](const QVariantMap &m) { return QString::number(num(m, "hysteresis")); });
    addRow("Min row px", "minRowPx", [](const QVariantMap &m) { return QString::number(num(m, "minRowPx")); });
    addRow("Row height", "rowPx", [](const QVariantMap &m) { return QString::number(num(m, "rowPx"), 'f', 2) + " px"; });
    addRow("Finest tick in view", "commonTick", [](const QVariantMap &m) { return money(num(m, "commonTick")); });
    addRow("Last re-bin (CPU submit)", "lastBinMs", [](const QVariantMap &m) { return ms(m, "lastBinMs", 3); });
    addRow("Tick changes", "tickChanges", [](const QVariantMap &m) { return integer(m, "tickChanges"); });
    addRow("Crossfade", "crossfadeMs", [](const QVariantMap &m) {
        return integer(m, "crossfadeMs") + " ms" + (m.value("crossfading").toBool() ? " (fading)" : "");
    });
    addRow("Holding old picture", "holding", [](const QVariantMap &m) { return m.value("holding").toBool() ? "yes" : "no"; });
    addRow("Settled", "settled", [](const QVariantMap &m) { return m.value("settled").toBool() ? "yes" : "no"; });
    m_indicator = new QLabel(m_table);
    m_indicator->setObjectName("telemetry.indicator");
    m_indicator->setWordWrap(true);
    m_indicator->setStyleSheet("QLabel { color: #F0B46A; }");
    m_indicator->setVisible(false);
    m_grid->addWidget(m_indicator, m_grid->rowCount(), 0, 1, 2);

    addSection("GPU (NODE)");
    addRow("Resident / cap", "residentBytes", [](const QVariantMap &m) {
        return mb(m, "residentBytes") + " / " + mb(m, "gpuCapBytes");
    });
    addRow("Sources / bins", "sourceBytes", [](const QVariantMap &m) { return mb(m, "sourceBytes") + " / " + mb(m, "binBytes"); });
    addRow("Resident sources", "residentSources", [](const QVariantMap &m) { return integer(m, "residentSources"); });
    addRow("Uploads / passes / fills", "sourcesUploaded", [](const QVariantMap &m) {
        return integer(m, "sourcesUploaded") + " / " + integer(m, "binPasses") + " / " + integer(m, "fillPasses");
    });
    addRow("Evictions / missing", "evictions", [](const QVariantMap &m) {
        return integer(m, "evictions") + " / " + integer(m, "missingReports");
    });
    addRow("Slots ready/fallback/partial", "readySlots", [](const QVariantMap &m) {
        return integer(m, "readySlots") + "/" + integer(m, "fallbackSlots") + "/" + integer(m, "partialSlots");
    });
    addRow("Loading slots", "loadingSlots", [](const QVariantMap &m) { return integer(m, "loadingSlots"); });
    addRow("Refused spans (CPU ceiling)", "refusedSpans", [](const QVariantMap &m) {
        return integer(m, "refusedSpans") + " · " + mb(m, "refusedBytes");
    });

    addSection("LIVE EDGE");
    addRow("Connection", "connection", [](const QVariantMap &m) { return text(m, "connection"); });
    addRow("Version drawn / published", "liveVersion", [](const QVariantMap &m) {
        return integer(m, "liveVersion") + " / " + integer(m, "livePublished");
    });
    addRow("Publish to draw", "livePublishToDrawMs", [](const QVariantMap &m) { return ms(m, "livePublishToDrawMs", 1); });
    addRow("  p50 / p95", "livePublishP95", [](const QVariantMap &m) {
        return QString::number(num(m, "livePublishP50"), 'f', 1) + " / " + ms(m, "livePublishP95", 1);
    });
    addRow("Data age at draw", "liveDataAgeMs", [](const QVariantMap &m) { return ms(m, "liveDataAgeMs", 0); });
    addRow("  p50 / p95", "liveAgeP95", [](const QVariantMap &m) {
        return QString::number(num(m, "liveAgeP50"), 'f', 0) + " / " + ms(m, "liveAgeP95", 0);
    });
    addRow("Window L .. end", "liveL", [](const QVariantMap &m) { return text(m, "liveL") + " .. " + text(m, "liveEnd"); });
    addRow("Span (min)", "liveSpanMin", [](const QVariantMap &m) { return QString::number(num(m, "liveSpanMin"), 'f', 1); });
    addRow("Draws from max(L,E) / E", "liveFrom", [](const QVariantMap &m) { return text(m, "liveFrom") + " / " + text(m, "liveE"); });
    addRow("Uploads / passes", "liveUploads", [](const QVariantMap &m) {
        return integer(m, "liveUploads") + " / " + integer(m, "liveBinPasses");
    });
    addRow("Buffers created / sets", "liveBufferCreations", [](const QVariantMap &m) {
        return integer(m, "liveBufferCreations") + " / " + integer(m, "liveSets");
    });
    addRow("Compose / interval (min)", "liveComposeMs", [](const QVariantMap &m) {
        return QString::number(num(m, "liveComposeMs"), 'f', 2) + " ms / " + integer(m, "liveIntervalMs") + " ms (" +
               integer(m, "liveMinIntervalMs") + ")";
    });

    addSection("DATA (CONTROLLER)");
    addRow("Decoded chunks", "chunkBytes", [](const QVariantMap &m) { return mb(m, "chunkBytes") + " · " + integer(m, "chunkEntries"); });
    addRow("Chunk decodes / fetched", "chunkLoads", [](const QVariantMap &m) {
        return integer(m, "chunkLoads") + " / " + integer(m, "fetchedChunks");
    });
    addRow("Span builds / cache hits", "spanBuilds", [](const QVariantMap &m) {
        return integer(m, "spanBuilds") + " / " + integer(m, "spanCacheHits");
    });
    addRow("Span images alive / claimed", "spanLiveBytes", [](const QVariantMap &m) {
        return mb(m, "spanLiveBytes") + " / " + mb(m, "spanClaimedBytes");
    });
    addRow("Span LRU / building", "spanCacheBytes", [](const QVariantMap &m) {
        return mb(m, "spanCacheBytes") + " / " + mb(m, "spanReservedBytes");
    });
    addRow("Chunks wanted (pinned)", "chunkWantedBytes", [](const QVariantMap &m) { return mb(m, "chunkWantedBytes"); });
    addRow("CPU committed", "cpuCommittedBytes", [](const QVariantMap &m) { return mb(m, "cpuCommittedBytes"); });
    addRow("Snapshots published", "publications", [](const QVariantMap &m) { return integer(m, "publications"); });
    addRow("Process footprint", "footprintBytes", [](const QVariantMap &m) { return mb(m, "footprintBytes"); });

    addSection("RENDER");
    addRow("Frames/s (chart window)", "fps", [](const QVariantMap &m) { return QString::number(num(m, "fps"), 'f', 1); });
    addRow("Frame p50 / p95", "frameMs", [](const QVariantMap &m) {
        return QString::number(num(m, "frameMs"), 'f', 2) + " / " + ms(m, "frameP95Ms", 2);
    });
    addRow("GPU frame (all passes)", "gpuFrameMs", [](const QVariantMap &m) { return ms(m, "gpuFrameMs", 2); });
    addRow("Node prepare", "prepareMs", [](const QVariantMap &m) { return ms(m, "prepareMs", 2); });
    addRow("Kernel", "kernel", [](const QVariantMap &m) { return text(m, "kernel"); });
    m_grid->setRowStretch(m_grid->rowCount(), 1);
    m_table->setVisible(false);
}

void HeatmapTelemetryDock::setHealthFact(HealthFact id, const QString& value, Tone tone) {
    auto& fact = m_healthFacts[size_t(id)];
    const QString glyph = tone == Tone::Warn ? QStringLiteral("! ") : tone == Tone::Error ? QStringLiteral("× ") : QString();
    const QString text = glyph + value;
    if (fact.value->text() != text) fact.value->setText(text);
    if (fact.styled && fact.tone == tone) return; // 4 Hz: restyle only on a tone change
    fact.tone = tone;
    fact.styled = true;
    const QColor colour = tone == Tone::Warn ? theme::warn() : tone == Tone::Error ? theme::error()
                        : tone == Tone::Unknown ? theme::text3() : theme::text();
    fact.value->setStyleSheet(QStringLiteral("color:%1;").arg(colour.name()));
}

QString HeatmapTelemetryDock::healthDetailText() const {
    QStringList lines;
    for (int row = 0; row < m_healthGrid->rowCount(); ++row) {
        auto* key = m_healthGrid->itemAtPosition(row, 0);
        auto* value = m_healthGrid->itemAtPosition(row, 1);
        if (!key || !value || key == value) continue;
        lines << static_cast<QLabel*>(key->widget())->text() + ": " + static_cast<QLabel*>(value->widget())->text();
    }
    if (!m_healthReason->isHidden()) lines << m_healthReason->text();
    return lines.join('\n');
}

void HeatmapTelemetryDock::setProvider(Provider provider) {
    m_provider = std::move(provider);
    if (m_exposed) refresh();
    else m_disabled->setVisible(true);
}

void HeatmapTelemetryDock::setMarketHealth(MarketHealth* health) {
    m_health = health;
    if (m_exposed) refresh();
}

bool HeatmapTelemetryDock::disabledShown() const { return !m_disabled->isHidden(); }

QString HeatmapTelemetryDock::valueText(const QString &key) const {
    if (key == QLatin1String("marketHealth")) return m_healthSummary->text();
    if (key == QLatin1String("marketDetail")) return healthDetailText();
    if (key == QLatin1String("indicator")) return m_indicator->text();
    for (const auto &row : m_rows)
        if (row.key == key) return row.value->text();
    return {};
}

// GUI thread, 4 Hz while visible: one provider read (atomics, shared pointers and
// the service's stats copy) and label texts. No per-frame hook.
void HeatmapTelemetryDock::refresh() {
    if (!m_exposed || window()->isMinimized()) return;
    ++m_refreshes;
    if (m_health) {
        m_health->refreshChartState();
        const auto s = m_health->snapshot();
        m_healthSummary->setText(s.symbol + " · " + s.text());
        using T = MarketHealth::Transport;
        const Tone link = s.transport == T::Connected ? Tone::Normal
                        : s.transport == T::Disconnected ? Tone::Error : Tone::Warn;
        setHealthFact(HealthFact::Connection, s.transport == T::Connected ? QStringLiteral("Connected")
                      : s.transport == T::Reconnecting ? QStringLiteral("Reconnecting")
                      : s.transport == T::Disconnected ? QStringLiteral("Disconnected")
                      : QStringLiteral("Initializing"), link);
        setHealthFact(HealthFact::Subscription, s.acknowledged ? QStringLiteral("Active") : QStringLiteral("Waiting"),
                      s.acknowledged ? Tone::Normal : Tone::Warn);
        const auto age = [this](HealthFact id, std::optional<qint64> ms) {
            setHealthFact(id, MarketHealth::ageText(ms), ms ? Tone::Normal : Tone::Unknown);
        };
        age(HealthFact::BookAge, s.bookAgeMs);
        age(HealthFact::HeatmapAge, s.heatmapAgeMs);
        const bool coverageKnown = !s.coverage.isEmpty() && !s.coverage.contains("unknown", Qt::CaseInsensitive);
        setHealthFact(HealthFact::History, coverageKnown ? s.coverage : QStringLiteral("Unknown"),
                      coverageKnown ? Tone::Normal : Tone::Unknown);
        const auto yesNo = [this](HealthFact id, std::optional<bool> value, Tone whenYes) {
            if (!value) setHealthFact(id, QStringLiteral("Unknown"), Tone::Unknown);
            else setHealthFact(id, *value ? QStringLiteral("Yes") : QStringLiteral("No"), *value ? whenYes : Tone::Normal);
        };
        yesNo(HealthFact::Loading, s.loading, Tone::Normal);
        yesNo(HealthFact::OldPicture, s.holding, Tone::Warn);
        m_healthReason->setText(s.reason.isEmpty() ? QString() : QStringLiteral("! ") + s.reason);
        m_healthReason->setVisible(!s.reason.isEmpty());
    } else {
        m_healthSummary->setText("Unavailable");
        for (size_t id = 0; id < m_healthFacts.size(); ++id)
            setHealthFact(HealthFact(id), QStringLiteral("Unknown"), Tone::Unknown);
        m_healthReason->setText(QStringLiteral("! Market health source unavailable"));
        m_healthReason->show();
    }
    const auto metrics = m_provider ? m_provider() : std::nullopt;
    m_disabled->setVisible(!metrics);
    m_table->setVisible(metrics.has_value());
    if (!metrics) return;
    for (const auto &row : m_rows) {
        QString value = metrics->contains(row.key) && metrics->value(row.key).isValid() && !metrics->value(row.key).isNull()
            ? row.format(*metrics) : QStringLiteral("Unknown");
        if (value.contains("nan", Qt::CaseInsensitive) || value.contains("inf", Qt::CaseInsensitive)) value = "Unknown";
        // GPU timing and footprint use zero for unsupported/not-yet-sampled.
        if ((row.key == "gpuFrameMs" || row.key == "footprintBytes") && num(*metrics, qPrintable(row.key)) <= 0) value = "Unavailable";
        if ((row.key == "liveDataAgeMs" || row.key == "liveAgeP95" || row.key == "livePublishToDrawMs" || row.key == "livePublishP95")
            && (!known(*metrics, "liveVersion") || num(*metrics, "liveVersion") <= 0)) value = "Unknown";
        row.value->setText(value);
        row.value->setToolTip(value);
    }
    const QString indicator = metrics->value("indicator").toString();
    m_indicator->setText(indicator);
    m_indicator->setVisible(!indicator.isEmpty());
    if (std::isfinite(num(*metrics, "frameMs"))) m_frameHistory.push_back(num(*metrics, "frameMs"));
    if (m_frameHistory.size() > 90) m_frameHistory.erase(m_frameHistory.begin());
    m_graph->update();
}

// Polls only while on screen: visibilityChanged also follows the tab selection
// when the dock is tabified (show/hide events do not).
void HeatmapTelemetryDock::setExposed(bool exposed) {
    if (exposed == m_exposed) return;
    m_exposed = exposed;
    if (exposed) {
        refresh();
        m_timer->start();
    } else {
        m_timer->stop();
    }
}

void HeatmapTelemetryDock::closeEvent(QCloseEvent *event) {
    DockablePanel::closeEvent(event);
    if (event->isAccepted()) emit closedByUser();
}
