#include "FontSettingsDialog.hpp"
#include "../themes/ThemePalette.hpp"
#include "../themes/FontManager.hpp"
#include <QVBoxLayout>
#include <QDialogButtonBox>
#include <QApplication>
#include <QShowEvent>
#include <QPushButton>

FontSettingsDialog::FontSettingsDialog(QWidget* parent)
    : QDialog(parent) {
    setWindowTitle("Font Settings");
    setModal(false);
    resize(400, 248);
    setStyleSheet(theme::themed(
        "QDialog { background-color: @surface; } QLabel { color: @text; }"
        "QLabel#uiFontScope { color: @text2; }"
        "QLabel#uiFontPreview { background: @raised; border: 1px solid @line; padding: 10px; }"
        "QPushButton:focus { border-color: @accent; }"));
    buildUi();
    refreshFonts();
}

void FontSettingsDialog::buildUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setSpacing(8);
    layout->setContentsMargins(14, 14, 14, 12);

    auto* title = new QLabel("&Interface font", this);
    layout->addWidget(title);
    m_fontCombo = new QComboBox(this);
    title->setBuddy(m_fontCombo);
    m_fontCombo->setObjectName("uiFontFamily");
    m_fontCombo->setAccessibleName("UI font family");
    m_fontCombo->setToolTip("Choose a font for the desktop interface. Changes are saved immediately.");
    layout->addWidget(m_fontCombo);

    auto* scope = new QLabel("Menus, settings and tables update and save immediately. "
                             "Chart labels have separate size controls.", this);
    scope->setObjectName("uiFontScope");
    scope->setWordWrap(true);
    layout->addWidget(scope);
    auto* sample = new QLabel(theme::themed(
        "<span style='font-size:14pt'><b>BTC-USD</b> &nbsp; 84,062.50</span><br>"
        "<span style='color:@text2'>Volume</span> &nbsp; 0.00874931 &nbsp; "
        "<span style='color:%1'>+1.28%</span><br>"
        "<span style='color:@text3'>09:42:16 &nbsp; 0123456789 &nbsp; I l 1 O 0</span>").arg(theme::positive().name()), this);
    sample->setObjectName("uiFontPreview");
    sample->setAccessibleName("Font preview at heading and interface sizes");
    sample->setTextFormat(Qt::RichText);
    sample->setMinimumHeight(76);
    layout->addWidget(sample, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    m_revert = buttons->addButton("Revert", QDialogButtonBox::ActionRole);
    m_revert->setObjectName("uiFontRevert");
    m_revert->setToolTip("Restore the font in use when this window opened");
    connect(m_revert, &QPushButton::clicked, this, [this] { m_fontCombo->setCurrentText(m_initialFamily); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    layout->addWidget(buttons);

    connect(m_fontCombo, &QComboBox::currentTextChanged, this, [this](const QString& family) {
        auto* app = qobject_cast<QApplication*>(QApplication::instance());
        if (!app) return;
        if (FontManager::instance().applyFontFamily(family, app))
            m_revert->setEnabled(!m_initialFamily.isEmpty() && family != m_initialFamily);
    });
}

void FontSettingsDialog::refreshFonts() {
    const QSignalBlocker blocker(m_fontCombo);
    m_fontCombo->clear();
    const auto fonts = FontManager::instance().availableFonts();
    m_fontCombo->addItems(fonts);

    m_initialFamily = FontManager::instance().currentFontFamily();
    m_fontCombo->setCurrentText(m_initialFamily);
    m_revert->setEnabled(false);
}

void FontSettingsDialog::showEvent(QShowEvent* event) {
    refreshFonts();
    QDialog::showEvent(event);
}
