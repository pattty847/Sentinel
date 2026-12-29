#pragma once

#include "heatmap/HeatmapChartSettings.hpp"
#include <QWidget>
#include <vector>

class QTableWidget;
class QPushButton;
class QCheckBox;

// One side of the Custom palette. Position controls may round the displayed text.
// The backing stops preserve every untouched digit when a different field changes.
class HeatmapGradientEditor : public QWidget {
    Q_OBJECT
public:
    explicit HeatmapGradientEditor(const QString &objectName, QWidget *parent = nullptr);
    void setStops(const std::vector<heatmap::GradientStop> &stops);
    const std::vector<heatmap::GradientStop> &stops() const { return stops_; }
    QTableWidget *table() const { return table_; }
    void addStop();
    void removeStop();
    void setStopColor(int row, const QString &color);
signals:
    void edited();
    void restoreRequested();
protected:
    bool eventFilter(QObject *object, QEvent *event) override;
private:
    void createRow(int row);
    void updateButtons();
    void editColour(int row);
    std::vector<heatmap::GradientStop> stops_;
    QTableWidget *table_ = nullptr;
    QPushButton *add_ = nullptr, *remove_ = nullptr;
    QCheckBox *fadeLow_ = nullptr;
    QString lowBeforeFade_;
};
