#pragma once
#include <QObject>
#include <QString>
#include <memory>
#include "chart/core/TpoStyle.hpp"
struct ClientTpoConfig;
namespace chart {
class ChartLookSettings;
class TpoStyleStore;
// The TPO look of the profile layer (theme, preset, style model and its store).
class ChartTpoQml : public QObject {
    Q_OBJECT
public:
    explicit ChartTpoQml(ChartLookSettings& look);
    Q_INVOKABLE void setTpoTheme(const QString& theme);
    QString tpoTheme() const;
    Q_INVOKABLE void setTpoPreset(const QString& preset);
    QString tpoPreset() const;
    tpo::StyleModel tpoLook() const;
    void setTpoLook(const tpo::StyleModel& look);
    void resetTpoLook();
    void setStyleStore(std::shared_ptr<TpoStyleStore> store);
    void applyTpoConfig(const ClientTpoConfig& tpo);
signals:
    void tpoStyleChanged();
private:
    ChartLookSettings& look_;
};
} // namespace chart
