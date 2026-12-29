#pragma once

#include "../themes/ThemePalette.hpp"
#include <QApplication>
#include <QClipboard>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QTextDocument>

namespace secUi {
inline QPushButton* action(const QString& text, const QString& name) {
    auto* button = new QPushButton(text);
    button->setObjectName(name);
    button->setAutoDefault(false);
    button->setStyleSheet(theme::themed(QStringLiteral(
        "QPushButton {background:@raised; color:@text; border:1px solid @line; border-radius:3px; padding:4px 7px;}"
        "QPushButton#secFetchFilings:enabled, QPushButton#secApplyContact:enabled,"
        "QPushButton#secContact[required=true] {background:@primary;}"
        "QPushButton:hover, QPushButton:focus {border-color:@accent;}"
        "QPushButton:pressed {background:@sel;}"
        "QPushButton:disabled {background:transparent; color:@textOff; border-color:@line;}")));
    return button;
}

// The standalone report dock can give its table area to the details. The
// stock chart keeps its candles visible above a smaller expandable view.
class Diagnostics final : public QWidget {
public:
    explicit Diagnostics(QWidget* reports = nullptr) : m_reports(reports) {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(4);
        m_details->setObjectName("secDetails");
        m_details->setAccessibleName("SEC diagnostic details");
        m_details->setReadOnly(true);
        m_details->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
        m_details->setStyleSheet(theme::themed(
            "QPlainTextEdit {color:@text; background:@raised; border:1px solid @line; padding:5px;"
            "selection-background-color:@sel; selection-color:@text;}"
            "QPlainTextEdit:focus {border-color:@selLine;}"));
        if (!m_reports) m_details->setMaximumHeight(110);
        layout->addWidget(m_details, 1);
        auto* actions = new QHBoxLayout;
        if (!m_reports) {
            auto* source = new QLabel("SEC insiders");
            source->setStyleSheet(theme::themed("color:@text2;"));
            actions->addWidget(source);
        }
        actions->addWidget(m_show);
        actions->addWidget(m_copy);
        actions->addStretch();
        layout->addLayout(actions);
        connect(m_show, &QPushButton::clicked, this, [this] { expand(m_details->isHidden()); });
        connect(m_copy, &QPushButton::clicked, this, [this] {
            QApplication::clipboard()->setText(m_text);
            m_copy->setText("Copied");
            QTimer::singleShot(1500, m_copy, [this] { m_copy->setText("Copy Details"); });
        });
        setDetails({});
    }

    void setDetails(const QString& text) {
        m_text = text;
        if (text.isEmpty()) hide();
        m_details->clear();
        m_copy->setText("Copy Details");
        expand(false);
        if (!text.isEmpty()) show();
    }

private:
    void expand(bool show) {
        // Hide the old view before revealing its replacement. Otherwise Qt
        // briefly enforces both minimum heights when retrying from details.
        if (m_reports && show) m_reports->hide();
        if (show && m_details->document()->isEmpty()) m_details->setPlainText(m_text);
        m_details->setVisible(show);
        m_show->setText(show ? (m_reports ? "Back to reports" : "Hide details") : "Show details");
        setSizePolicy(QSizePolicy::Preferred, show && m_reports ? QSizePolicy::Expanding : QSizePolicy::Fixed);
        if (m_reports && !show) m_reports->show();
        if (show) m_details->setFocus();
    }

    QWidget* m_reports;
    QString m_text;
    QPlainTextEdit* m_details = new QPlainTextEdit;
    QPushButton* m_show = action("Show details", "secShowDetails");
    QPushButton* m_copy = action("Copy Details", "secCopyDetails");
};
} // namespace secUi
