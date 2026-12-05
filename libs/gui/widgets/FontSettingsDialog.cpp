#include "FontSettingsDialog.hpp"
#include "../themes/ThemePalette.hpp"
#include "../themes/FontManager.hpp"
#include <QVBoxLayout>
#include <QDialogButtonBox>
#include <QApplication>
#include <QShowEvent>

FontSettingsDialog::FontSettingsDialog(QWidget* parent)
    : QDialog(parent) {
    setWindowTitle("Font Settings");
    setModal(false);
    resize(320, 160);
    setStyleSheet(theme::themed("QDialog { background-color: @surface; }"));
    buildUi();
    refreshFonts();
}

void FontSettingsDialog::buildUi() {
    QVBoxLayout* layout = new QVBoxLayout(this);

    m_fontCombo = new QComboBox(this);
    m_fontCombo->setObjectName("uiFontFamily");
    m_fontCombo->setAccessibleName("UI font family");
    m_fontCombo->setToolTip("Select UI font family");
    m_fontCombo->setStyleSheet(theme::themed(
        "QComboBox { background-color: @raised; color: @text; border: 1px solid @line; padding: 6px; }"
        "QComboBox::drop-down { border: none; }"
        "QComboBox QAbstractItemView { background-color: @raised; color: @text; border: 1px solid @popupLine;"
        " selection-background-color: @menuHover; }"));
    layout->addWidget(m_fontCombo);

    m_previewLabel = new QLabel("Preview: Sentinel UI  0123456789", this);
    m_previewLabel->setStyleSheet("QLabel { padding: 6px; color: #E6EDF3; }");
    layout->addWidget(m_previewLabel);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    buttons->setStyleSheet(
        "QDialogButtonBox QPushButton { background-color: #2B5A7A; color: #FFFFFF; border: none; padding: 6px 12px; border-radius: 4px; }"
        "QDialogButtonBox QPushButton:hover { background-color: #3472A0; }"
    );
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    layout->addWidget(buttons);

    connect(m_fontCombo, &QComboBox::currentTextChanged, this, [](const QString& family) {
        auto* app = qobject_cast<QApplication*>(QApplication::instance());
        if (!app) return;
        FontManager::instance().applyFontFamily(family, app);
    });
}

void FontSettingsDialog::refreshFonts() {
    const QSignalBlocker blocker(m_fontCombo);
    m_fontCombo->clear();
    const auto fonts = FontManager::instance().availableFonts();
    m_fontCombo->addItems(fonts);

    const QString current = FontManager::instance().currentFontFamily();
    if (!current.isEmpty()) {
        const int index = m_fontCombo->findText(current);
        if (index >= 0) {
            m_fontCombo->setCurrentIndex(index);
        }
    }
}

void FontSettingsDialog::showEvent(QShowEvent* event) {
    refreshFonts();
    QDialog::showEvent(event);
}
