#include "ChartSettingsNavigation.hpp"
#include "../config/ChartSettingsSections.hpp"
#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QFormLayout>
#include <QGroupBox>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QTabBar>
#include <QTabWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

namespace {
// Explicit synonyms make familiar trader terms searchable without indexing long
// explanations, hidden UI internals or the hundreds of time zone choices.
QString synonyms(const QString &name) {
    if (name == "footprintFill") return "distribution histogram";
    if (name == "footprintDustNotional") return "filter tiny trades";
    if (name == "manualTick") return "price increments resolution";
    if (name == "cvdStripPx") return "cumulative volume delta";
    if (name == "rsiStripPx") return "relative strength index oscillator momentum";
    if (name == "volumeConnected") return "joined adjacent spacing gaps between volume bars";
    if (name == "footerMode") return "adaptive text colored cells";
    if (name == "palettePreset") return "gradient stops colors colours bid ask look";
    if (name == "timeZoneId") return "clock timezone";
    if (name == "skipStockWeekends") return "saturday sunday weekday trading days";
    if (name == "showStockSessions") return "extended hours background shading equity";
    if (name == "stockPremarketColor") return "colour pre-market extended hours";
    if (name == "stockAfterHoursColor") return "colour after-hours postmarket post-market extended hours";
    if (name == "stockOvernightColor") return "colour night extended hours";
    if (name == "liveMinIntervalMs") return "live feed refresh";
    if (name == "showTelemetry") return "debug diagnostics performance";
    if (name == "textMinPx") return "font typography";
    return {};
}

bool containsAll(const QString &text, const QStringList &terms) {
    return std::all_of(terms.cbegin(), terms.cend(), [&](const QString &term) {
        return text.contains(term, Qt::CaseInsensitive);
    });
}
} // namespace

ChartSettingsNavigation::ChartSettingsNavigation(QTabWidget *pages, QWidget *resetActions, QWidget *parent)
    : QWidget(parent), pages_(pages), resets_(resetActions) {
    pages_->setDocumentMode(true);
    pages_->setFocusPolicy(Qt::NoFocus);
    // QTabWidget still counts the hidden tab bar's minimum width. On
    // macOS its unscrollable tabs can prevent the compact picker appearing.
    pages_->setUsesScrollButtons(true);
    pages_->tabBar()->hide();
    pages_->tabBar()->setFocusPolicy(Qt::NoFocus);

    auto *layout = new QVBoxLayout(this);
    layout->setSpacing(8);
    layout->setContentsMargins(0, 0, 0, 0);
    auto *header = new QHBoxLayout;
    header->setSpacing(12);
    search_ = new QLineEdit(this);
    search_->setObjectName("settingsSearch");
    search_->setAccessibleName("Find settings");
    search_->setPlaceholderText("Find settings");
    search_->setClearButtonEnabled(true);
    search_->setToolTip(tr("Find a section or control (%1). Press Return to edit a match and Escape to clear.")
                        .arg(QKeySequence(QKeySequence::Find).toString(QKeySequence::NativeText)));
    for (auto *button : search_->findChildren<QToolButton *>())
        button->setToolTip("Clear the settings search.");
    search_->installEventFilter(this);
    header->addWidget(search_, 1);
    auto *find = new QShortcut(QKeySequence::Find, parent);
    connect(find, &QShortcut::activated, this, [this] {
        search_->setFocus(Qt::ShortcutFocusReason);
        search_->selectAll();
    });
    connect(new QShortcut(QKeySequence::NextChild, parent), &QShortcut::activated, this, [this] { step(1); });
    connect(new QShortcut(QKeySequence::PreviousChild, parent), &QShortcut::activated, this, [this] { step(-1); });

    compact_ = new QComboBox(this);
    compact_->setObjectName("settingsPicker");
    compact_->hide();
    compact_->setAccessibleName("Settings section");
    compact_->setToolTip("Choose a section of the chart settings.");
    compact_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    header->addWidget(compact_);
    heading_ = new QLabel(this);
    heading_->setObjectName("settingsHeading");
    header->addWidget(heading_);
    note_ = new QLabel("Changes take effect immediately.", this);
    note_->setObjectName("settingsNote");
    note_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    note_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    header->addWidget(note_, 1);
    layout->addLayout(header);

    auto *body = new QHBoxLayout;
    body->setSpacing(0);
    sections_ = new QListWidget(this);
    sections_->setObjectName("settingsSections");
    sections_->setAccessibleName("Settings sections");
    sections_->setToolTip("Choose a section to edit its settings.");
    sections_->setFrameShape(QFrame::NoFrame);
    sections_->setUniformItemSizes(true);
    sections_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sections_->verticalScrollBar()->setToolTip("Scroll through the settings sections.");
    const int rail = std::max(128, fontMetrics().horizontalAdvance("Find settings") + 40);
    sections_->setFixedWidth(rail);
    search_->setFixedWidth(rail);
    body->addWidget(sections_);
    body->addWidget(pages_, 1);
    empty_ = new QLabel("No matching settings", this);
    empty_->setObjectName("settingsEmpty");
    empty_->setAlignment(Qt::AlignCenter);
    body->addWidget(empty_, 1);
    layout->addLayout(body, 1);

    index_.resize(pages_->count());
    matches_.resize(pages_->count());
    for (int i = 0; i < pages_->count(); ++i) {
        const auto name = pages_->tabText(i);
        auto *item = new QListWidgetItem(name, sections_);
        // Qt's native list delegate can ignore the vertical QSS padding.
        item->setSizeHint(QSize(0, std::max(30, sections_->fontMetrics().height() + 12)));
        item->setToolTip("Open " + name + " settings.");
        indexPage(i);
    }
    connect(search_, &QLineEdit::textChanged, this, &ChartSettingsNavigation::search);
    connect(sections_, &QListWidget::currentRowChanged, pages_, &QTabWidget::setCurrentIndex);
    connect(compact_, &QComboBox::currentIndexChanged, this, [this](int i) {
        if (i >= 0) pages_->setCurrentIndex(compact_->itemData(i).toInt());
    });
    connect(pages_, &QTabWidget::currentChanged, this, &ChartSettingsNavigation::showSection);
    search();
}

void ChartSettingsNavigation::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    const bool compact = width() < sections_->width() + 426;
    search_->setMaximumWidth(compact ? QWIDGETSIZE_MAX : sections_->width());
    sections_->setVisible(!compact);
    heading_->setVisible(!compact);
    compact_->setVisible(compact);
    // A deep link can paint synchronously, before QLabel has relaid out a
    // longer name. Reserve the widest title in the polished heading font.
    int widest = 0;
    for (int i = 0; i < pages_->count(); ++i)
        widest = std::max(widest, heading_->fontMetrics().horizontalAdvance(pages_->tabText(i)));
    heading_->setMinimumWidth(widest + 4);
    note_->setVisible(!compact && width() >= sections_->width() + widest + note_->sizeHint().width() + 28);
    // Commit the rail/picker switch before a deep link measures its page.
    layout()->activate();
}

void ChartSettingsNavigation::indexPage(int index) {
    auto *page = pages_->widget(index);
    // Associate all controls of a compound row (a slider and value, for example)
    // with the same label. Widgets under a table belong to their editor.
    QHash<QWidget *, QLabel *> labels;
    for (auto *form : page->findChildren<QFormLayout *>()) {
        for (int row = 0; row < form->rowCount(); ++row) {
            auto *label = form->itemAt(row, QFormLayout::LabelRole);
            auto *field = form->itemAt(row, QFormLayout::FieldRole);
            if (!label || !field) continue;
            auto *caption = qobject_cast<QLabel *>(label->widget());
            if (auto *layout = field->layout()) {
                for (int i = 0; i < layout->count(); ++i)
                    if (auto *child = layout->itemAt(i)->widget()) labels.insert(child, caption);
            } else if (auto *child = field->widget()) {
                labels.insert(child, caption);
            }
        }
    }
    const auto section = pages_->tabText(index);
    for (auto *widget : page->findChildren<QWidget *>()) {
        auto *combo = qobject_cast<QComboBox *>(widget);
        auto *button = qobject_cast<QAbstractButton *>(widget);
        if (!combo && !button && !qobject_cast<QAbstractSpinBox *>(widget) && !qobject_cast<QSlider *>(widget)) continue;
        if (widget->objectName() == "settingsHelp") continue;
        bool inTable = false;
        QString group;
        auto *label = labels.value(widget);
        for (auto *p = widget->parentWidget(); p && p != page; p = p->parentWidget()) {
            if (qobject_cast<QAbstractItemView *>(p)) inTable = true;
            if (auto *box = qobject_cast<QGroupBox *>(p)) group += " " + box->title();
            if (!label) label = labels.value(p);
        }
        if (inTable) continue;
        QStringList words{section, group, widget->objectName(), synonyms(widget->objectName())};
        if (label) words << label->text();
        if (button) words << button->text();
        if (combo && !combo->isEditable())
            for (int i = 0; i < combo->count(); ++i) words << combo->itemText(i);
        index_[index].append({words.join(' '), {widget, label}});
    }
}

void ChartSettingsNavigation::search() {
    const auto query = search_->text().simplified();
    const auto terms = query.split(' ', Qt::SkipEmptyParts);
    const QSignalBlocker blockList(sections_), blockPicker(compact_);
    compact_->clear();
    int first = -1;
    for (int i = 0; i < pages_->count(); ++i) {
        const QString section = pages_->tabText(i);
        matches_[i] = {};
        bool found = containsAll(section, terms);
        if (!found) {
            for (const auto &entry : index_[i]) {
                if (entry.target.control->isVisibleTo(pages_->widget(i)) && containsAll(entry.words, terms)) {
                    matches_[i] = entry.target;
                    found = true;
                    break;
                }
            }
        }
        sections_->item(i)->setHidden(!found);
        if (!found) continue;
        compact_->addItem(section, i);
        if (first < 0 || section.compare(query, Qt::CaseInsensitive) == 0) first = i;
    }
    const bool any = first >= 0;
    empty_->setVisible(!any);
    pages_->setVisible(any);
    resets_->setVisible(any);
    compact_->setEnabled(any);
    if (!any) {
        highlight(nullptr);
        heading_->setText("Search");
        return;
    }
    const int target = terms.isEmpty() ? pages_->currentIndex() : first;
    if (target == pages_->currentIndex()) showSection(target);
    else pages_->setCurrentIndex(target);
}

void ChartSettingsNavigation::showSection(int index) {
    if (index < 0) return;
    const QSignalBlocker blockList(sections_), blockPicker(compact_);
    sections_->setCurrentRow(index);
    compact_->setCurrentIndex(compact_->findData(index));
    heading_->setText(pages_->tabText(index));
    highlight(matches_[index].label);
    // Settle the viewport, then the form at its new width. A deep link can
    // grab or focus a control before the next round of layout requests.
    if (auto *page = pages_->currentWidget(); page->isVisible()) {
        QCoreApplication::sendPostedEvents(page, QEvent::LayoutRequest);
        if (auto *scroll = qobject_cast<QScrollArea *>(page))
            scroll->widget()->layout()->activate();
    }
    if (!search_->text().isEmpty()) scrollTo(matches_[index].control);
}

void ChartSettingsNavigation::highlight(QLabel *label) {
    if (highlight_ == label) return;
    for (auto *target : {highlight_, label}) {
        if (!target) continue;
        target->setProperty("settingsMatch", target == label);
        target->style()->unpolish(target);
        target->style()->polish(target);
        target->update();
    }
    highlight_ = label;
}

void ChartSettingsNavigation::scrollTo(QWidget *target) {
    auto *scroll = qobject_cast<QScrollArea *>(pages_->currentWidget());
    if (!scroll) return;
    if (target) scroll->ensureWidgetVisible(target, 10, 30);
    else scroll->verticalScrollBar()->setValue(0);
}

bool ChartSettingsNavigation::selectSection(const QString &name) {
    const QString paneKey = name == "CVD" ? "cvdStripPx" : name == "RSI" ? "rsiStripPx"
                          : name == "Flow footer" ? "flowFooter" : "";
    const QString section = paneKey.isEmpty() ? chartsettings::sectionName(name) : QStringLiteral("Order Flow");
    if (section.isEmpty()) return false;
    for (int i = 0; i < pages_->count(); ++i) {
        if (pages_->tabText(i) != section) continue;
        clearSearch();
        pages_->setCurrentIndex(i);
        auto *page = pages_->widget(i);
        if (!paneKey.isEmpty()) {
            auto *target = page->findChild<QWidget *>(paneKey);
            if (target) target->setFocus(Qt::OtherFocusReason);
            scrollTo(target);
        } else if (name == "Live") scrollTo(page->findChild<QWidget *>("liveMinIntervalMs"));
        else if (name == "Debug") scrollTo(page->findChild<QWidget *>("showTelemetry"));
        else scrollTo(nullptr);
        return true;
    }
    return false;
}

bool ChartSettingsNavigation::clearSearch() {
    if (search_->text().isEmpty()) return false;
    search_->clear();
    return true;
}

void ChartSettingsNavigation::step(int direction) {
    const int count = compact_->count();
    if (count) compact_->setCurrentIndex((compact_->currentIndex() + direction + count) % count);
}

void ChartSettingsNavigation::focusResult() {
    if (pages_->isHidden()) return;
    const int index = pages_->currentIndex();
    auto *field = matches_[index].control;
    if (!field && !index_[index].isEmpty()) field = index_[index].first().target.control;
    if (!field || !field->isEnabled()) return;
    field->setFocus(Qt::ShortcutFocusReason);
    scrollTo(field);
}

bool ChartSettingsNavigation::eventFilter(QObject *object, QEvent *event) {
    if (object == search_ && event->type() == QEvent::KeyPress) {
        switch (static_cast<QKeyEvent *>(event)->key()) {
        case Qt::Key_Up: step(-1); return true;
        case Qt::Key_Down: step(1); return true;
        case Qt::Key_Return:
        case Qt::Key_Enter: focusResult(); return true;
        case Qt::Key_Escape: return clearSearch();
        }
    }
    return QWidget::eventFilter(object, event);
}
