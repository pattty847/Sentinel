#pragma once

#include <QWidget>
class QComboBox;
namespace heatmap { class HeatmapSettingsModel; }

// Fixed examples for comparing appearance settings. They never subscribe to data
// or request chart frames. A repaint reads the same settings as the chart.
namespace chartsettings {
QWidget *candlePreview(heatmap::HeatmapSettingsModel *model, QComboBox *style, QWidget *parent);
QWidget *footprintPreview(heatmap::HeatmapSettingsModel *model, QWidget *parent);

class PalettePreview final : public QWidget {
public:
    PalettePreview(heatmap::HeatmapSettingsModel *model, QWidget *parent);
    void setTone(float gamma, float contrast, float floor);
private:
    void paintEvent(QPaintEvent *) override;
    heatmap::HeatmapSettingsModel *model_;
    float gamma_ = 1, contrast_ = 1, floor_ = 0;
};
} // namespace chartsettings
