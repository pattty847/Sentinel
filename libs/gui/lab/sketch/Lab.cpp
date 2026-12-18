#include "Lab.hpp"
#include <QComboBox>
#include <QButtonGroup>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QActionGroup>
#include <QPainter>
#include <QPushButton>
#include <QShortcut>
#include <QVBoxLayout>

namespace sketch {
namespace {
const char* labStyle = R"(
QWidget { background:#101419; color:#ecf0f5; font-size:14px; }
QWidget#band, QWidget#panel { background:#141a20; }
QWidget#mast { background:#11171d; border-bottom:1px solid #242d37; }
QWidget#band { border-bottom:1px solid #242d37; }
QLabel#instrument { font-size:14px; font-weight:600; color:#e1e9f3; }
QLabel#count { color:#91a3b5; font-size:13px; }
QLabel#simulation { color:#81c8bf; font-size:11px; font-weight:600; letter-spacing:1px; }
QWidget#band QPushButton { border:1px solid transparent; background:transparent; color:#c7d2de; padding:6px 9px; }
QWidget#band QPushButton:disabled { color:#586877; }
QWidget#band QPushButton:hover { background:#24303b; }
QWidget#band QPushButton#duration { background:#1d2833; border:1px solid #303c47; color:#e9eff4; }
QWidget#band QPushButton#duration:hover { border-color:#80c9c3; }
QWidget#panel { border-left:1px solid #2b323c; }
QLabel { background:transparent; }
QLabel#brand { font-size:19px; font-weight:650; }
QLabel#title { font-size:25px; font-weight:650; color:#ffc46a; }
QLabel#eyebrow { font-size:12px; font-weight:600; color:#98a8ba; letter-spacing:1px; }
QLabel#muted { color:#acbacb; font-size:13px; }
QLabel#hint { color:#a3ccff; font-size:14px; }
QPushButton, QComboBox { padding:6px 11px; min-height:19px; background:#202731;
    border:1px solid #303946; border-radius:6px; }
QPushButton:hover, QComboBox:hover { background:#2b3541; border-color:#5c6b81; }
QPushButton:pressed { background:#3b4857; }
QPushButton:disabled { color:#687482; background:#191e25; }
QPushButton:focus, QComboBox:focus { border-color:#8dbbec; }
QComboBox { padding-right:21px; }
QComboBox::drop-down { width:0; border:none; }
QComboBox QAbstractItemView, QMenu { background:#202731; padding:6px;
    selection-background-color:#384656; selection-color:white; }
QMenu::item { padding:6px 14px; }
QMenu::item:selected { background:#354354; }
QPushButton#save:enabled { color:#17191c; background:#ffc46a; font-weight:650; border:1px solid #ffc46a; }
QPushButton#save:hover:enabled { background:#ffd491; }
QPushButton#mode { background:transparent; border:0; border-bottom:2px solid transparent;
    border-radius:0; color:#97a8b8; padding:8px 10px; font-weight:600; }
QPushButton#mode:checked { border-bottom:2px solid #ffc46a; color:#ffce85; }
QPushButton#mode:hover { color:#ffffff; }
QWidget#band QPushButton:checked { background:#213937; color:#73e0c6; }
QPushButton#library { background:#1d2833; color:#d6e2ed; border-color:#33414d; padding:6px 14px; }
QPushButton#library:hover { border-color:#80c9c3; }
QWidget#mast QComboBox { background:#192129; border-color:#28333f; }
QWidget#mast QComboBox:hover { border-color:#597287; }
QWidget#band QComboBox { background:#1d2833; border-color:#303c47; }
QMenu::separator { height:1px; margin:4px 8px; background:#3d4954; }
QFrame#rule { background:#303844; max-height:1px; }
)";
QLabel* label(const QString& text, const char* id = "muted") {
    auto* out = new QLabel(text);
    out->setTextFormat(Qt::PlainText);
    out->setObjectName(id);
    return out;
}
QHBoxLayout* row(QWidget* parent = nullptr) {
    auto* layout = new QHBoxLayout(parent);
    layout->setSpacing(9);
    if (parent) layout->setContentsMargins(18,11,18,11);
    return layout;
}
class Choice final : public QComboBox {
    void paintEvent(QPaintEvent* event) override {
        QComboBox::paintEvent(event);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(QColor("#9daec3"),1.5,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
        p.translate(width()-14, height()/2);
        p.drawPolyline(QPolygonF{{-4,-2},{0,2},{4,-2}});
    }
};

QComboBox* combo(QStringList items, int index = 0) {
    auto* c = new Choice;
    c->addItems(items);
    c->setCurrentIndex(index);
    c->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    c->setFocusPolicy(Qt::StrongFocus);
    return c;
}
QWidget* band() {
    auto* w = new QWidget;
    w->setObjectName("band");
    return w;
}

class MatchButton final : public QPushButton {
public:
    int score = 0;
    bool selected = false;
    MatchButton() { setFixedHeight(36); }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto r = rect().adjusted(1,1,-1,-1);
        p.setPen(selected ? QColor("#ba9254") : QColor("#303944"));
        p.setBrush(underMouse() ? QColor("#313944") : QColor("#202630"));
        p.drawRoundedRect(r,5,5);
        p.fillRect(10,height()-5,(width()-20)*score/100,2,selected ? QColor("#ffc46a") : QColor("#647c97"));
        p.setPen(selected ? QColor("#ffcd80") : QColor("#d2dce9"));
        p.drawText(r.adjusted(10,0,0,-2),Qt::AlignVCenter|Qt::AlignLeft,text());
        p.drawText(r.adjusted(0,0,-10,-2),Qt::AlignVCenter|Qt::AlignRight,QString::number(score));
    }
};

QString explain(Tool t) {
    switch (t) {
    case Tool::Line: return "Join the first point to the last. Bends and backtracking reduce the line score.";
    case Tool::Box: return "Fit four straight edges to the bounds. A missing side or a large end gap lowers the score.";
    case Tool::Ellipse: return "Fit a smooth oval inside the bounds. Check how closely the ink follows the whole rim.";
    case Tool::Retracement: return "Three sides, starting high. The first arm sets the time span. Level 0 is at the low, 1 at the high.";
    case Tool::Extension: return "Three sides, starting low. Project the rise beyond 1 to 1.272 and 1.618. Levels outside the chart are clipped.";
    default: return "Keep the original path. This also happens when no outline meets the minimum fit score.";
    }
}
} // namespace

Lab::Lab(QDir library) : canvas_(new Canvas(this)), board_(new Board(this)), pages_(new QStackedWidget), library_(std::move(library)) {
    setMinimumWidth(1040);
    canvas_->setObjectName("plot");
    setWindowTitle("Sentinel  /  Sketch Lab");
    setStyleSheet(labStyle);
    resize(1270,820);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    layout->addWidget(header());
    pages_->addWidget(drawingPage());
    auto* analysisPage = new QWidget;
    auto* main = row(analysisPage);
    main->setContentsMargins(0,0,0,0);
    main->setSpacing(0);
    auto* left = new QVBoxLayout;
    left->setSpacing(0);
    left->addWidget(options());
    left->addWidget(canvas_,1);
    left->addWidget(footer());
    main->addLayout(left,1);
    main->addWidget(inspector());
    pages_->addWidget(analysisPage);
    layout->addWidget(pages_,1);
    board_->changed = [this]{ updateBoard(); };
    if (library_.mkpath(".")) board_->openArchive(library_.filePath("BTC-USD.drawings"));
    else board_->status="Storage unavailable";
    setDrawing(true);
    canvas_->changed = [this]{ updateResult(); };
    new QShortcut(QKeySequence(Qt::Key_Escape),this,[this]{
        if (board_->isVisible()) board_->escape();
        else canvas_->cancel();
    });
    new QShortcut(QKeySequence::Undo,this,[this]{ if (board_->isVisible()) board_->undo(); });
    new QShortcut(QKeySequence::Redo,this,[this]{ if (board_->isVisible()) board_->redo(); });
    new QShortcut(QKeySequence::Save,this,[this]{ if (canvas_->isVisible() && save_->isEnabled()) saveCurrent(); });
    new QShortcut(QKeySequence("R"),this,[this]{ if (canvas_->isVisible()) canvas_->replay(); });
    new QShortcut(QKeySequence("Space"),this,[this]{ if (canvas_->isVisible()) cycle(); });
    refreshLibrary();
    updateResult();
}

void Lab::initialize() {
    if (!canvas_->hasStroke()) canvas_->example(Tool::Retracement);
}

QWidget* Lab::header() {
    auto* bar = band();
    bar->setObjectName("mast");
    auto* h = row(bar);
    h->setContentsMargins(18,9,18,9);
    auto* mark = label("");
    QPixmap icon(64,64);
    icon.setDevicePixelRatio(2);
    icon.fill(Qt::transparent);
    QPainter painter(&icon);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QPen(QColor("#ffc46a"),2.7,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    painter.drawPolyline(QPolygonF{{26,6},{12,6},{5,13},{21,13}});
    painter.setPen(QPen(QColor("#7ddac6"),2.7,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    painter.drawPolyline(QPolygonF{{6,26},{20,26},{27,19},{11,19}});
    painter.setBrush(QColor("#11171d"));
    painter.drawEllipse(QPointF(6,26),2.3,2.3);
    painter.setPen(QPen(QColor("#ffc46a"),2.7));
    painter.drawEllipse(QPointF(26,6),2.3,2.3);
    painter.end();
    mark->setPixmap(icon);
    h->addWidget(mark);
    h->addWidget(label("Sketch Lab","brand"));
    h->addSpacing(10);
    auto* modes = new QButtonGroup(this);
    draw_ = new QPushButton("Draw");
    inspect_ = new QPushButton("Inspect");
    for (auto* b : {draw_,inspect_}) {
        b->setObjectName("mode");
        b->setCheckable(true);
        modes->addButton(b);
        h->addWidget(b);
    }
    connect(draw_,&QPushButton::clicked,this,[this]{ setDrawing(true); });
    connect(inspect_,&QPushButton::clicked,this,[this]{ setDrawing(false); });
    h->addStretch();
    h->addWidget(label("Hold"));
    auto* hold = combo({"Instant","250 ms","300 ms","400 ms","500 ms"},2);
    hold->setObjectName("hold");
    h->addWidget(hold);
    connect(hold,&QComboBox::currentIndexChanged,this,[this,hold]{
        board_->holdMs = canvas_->holdMs = hold->currentText().section(' ',0,0).toInt();
        updateHint();
    });
    h->addWidget(label("Drift"));
    auto* drift = combo({"3 px","5 px","9 px"},1);
    h->addWidget(drift);
    connect(drift,&QComboBox::currentIndexChanged,this,[this,drift]{
        board_->slop = canvas_->slop = drift->currentText().section(' ',0,0).toInt();
    });
    h->addWidget(label("Min fit"));
    auto* threshold = combo({"45","60","75","90"},1);
    h->addWidget(threshold);
    connect(threshold,&QComboBox::currentIndexChanged,this,[this,threshold]{
        board_->threshold = canvas_->threshold = threshold->currentText().toInt();
        canvas_->reclassify();
    });
    h->addSpacing(8);
    files_ = new QPushButton;
    files_->setObjectName("library");
    h->addWidget(files_);
    connect(files_,&QPushButton::clicked,this,&Lab::browse);
    return bar;
}

void Lab::setDrawing(bool draw) {
    if (!draw) board_->acceptPreview();
    pages_->setCurrentIndex(draw ? 0 : 1);
    (draw ? draw_ : inspect_)->setChecked(true);
    if (draw) board_->setFocus();
    updateBoard();
}

QPushButton* Lab::durationButton() {
    auto* button = new QPushButton;
    button->setObjectName("duration");
    button->setAccessibleName("Auto-accept delay");
    button->setMinimumWidth(94);
    auto* menu = new QMenu(button);
    menu->setMinimumWidth(140);
    auto* group = new QActionGroup(menu);
    auto pick = [this,button](QAction* action) {
        button->setText(action->text() + "  ▾");
        board_->setDuration(action->data().toInt());
        if (board_->sheet().preview()) board_->setFocus();
    };
    for (int seconds : {2,3,4,5,6,8,10,15,20,30,0}) {
        if (!seconds) menu->addSeparator();
        auto* action = menu->addAction(seconds ? QString::number(seconds)+" s" : "Manual");
        action->setData(seconds*1000);
        action->setCheckable(true);
        group->addAction(action);
        if (action->data().toInt()==board_->durationMs) {
            action->setChecked(true);
            pick(action);
        }
    }
    connect(group,&QActionGroup::triggered,this,pick);
    connect(menu,&QMenu::aboutToShow,this,[this]{ board_->durationMenu(true); });
    connect(menu,&QMenu::aboutToHide,this,[this]{ board_->durationMenu(false); });
    connect(button,&QPushButton::clicked,menu,[button,menu]{
        menu->popup(button->mapToGlobal(QPoint(0,button->height()+4)));
    });
    return button;
}

QWidget* Lab::drawingPage() {
    auto* page = new QWidget;
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    auto* tools = band();
    auto* h = row(tools);
    h->setContentsMargins(14,6,14,6);
    h->setSpacing(5);
    h->addWidget(label("BTC / USD","instrument"));
    h->addWidget(label("SIM","simulation"));
    auto* tf=combo({"1m","5m","15m","30m","1h"},1);
    tf->setObjectName("timeframe");
    connect(tf,&QComboBox::currentIndexChanged,this,[this](int i){
        board_->setInterval(std::array{1,5,15,30,60}.at(i));
    });
    h->addWidget(tf);
    auto* layer=combo({"Candles","Heatmap","Footprint","TPO"});
    layer->setObjectName("chartLayer");
    connect(layer,&QComboBox::currentIndexChanged,this,[this](int i){ board_->setLayer(Layer(i)); });
    h->addWidget(layer);
    h->addWidget(auto_=new QPushButton("Auto"));
    auto_->setCheckable(true);
    connect(auto_,&QPushButton::clicked,this,[this](bool on){ board_->autoFit=on; if (on) board_->fit(); });
    auto* reset=new QPushButton("Recenter");
    connect(reset,&QPushButton::clicked,this,[this]{ board_->navigate({}); });
    h->addWidget(reset);
    h->addStretch();
    h->addWidget(count_ = label("","count"));
    auto* hide=hide_=new QPushButton("Hide all");
    hide->setCheckable(true);
    connect(hide,&QPushButton::clicked,this,[this](bool v){
        board_->acceptPreview(); board_->hidden=v; board_->update(); updateBoard();
    });
    h->addWidget(hide);
    h->addWidget(manage_=new QPushButton("Manage"));
    connect(manage_,&QPushButton::clicked,this,[this]{libraryDialog(true);});
    layout->addWidget(tools);
    auto* toolbar=band();
    h=row(toolbar);
    h->setContentsMargins(14,5,14,5);
    h->addWidget(tools_=new QPushButton("★  Tools"));
    tools_->setObjectName("drawingTools");
    tools_->setShortcut(QKeySequence("T"));
    connect(tools_,&QPushButton::clicked,this,[this]{libraryDialog(false);});
    auto* magnet=combo({"Magnet off","Weak magnet","Strong magnet"});
    magnet->setObjectName("magnet");
    connect(magnet,&QComboBox::currentIndexChanged,this,[this](int i){ board_->magnet=Magnet(i); });
    h->addWidget(magnet);
    h->addStretch();
    h->addWidget(label("Layout"));
    auto* position = combo({"Inline","Docked","Compact"},int(board_->placement));
    position->setObjectName("placement");
    connect(position,&QComboBox::currentIndexChanged,this,[this](int i){
        board_->placement = Placement(i);
        board_->positionPicker();
    });
    h->addWidget(position);
    h->addWidget(label("Auto-accept"));
    h->addWidget(durationButton());
    h->addSpacing(6);
    h->addWidget(undo_ = new QPushButton("↶  Undo"));
    h->addWidget(redo_ = new QPushButton("↷  Redo"));
    h->addWidget(erase_ = new QPushButton("Clear all"));
    connect(undo_,&QPushButton::clicked,board_,&Board::undo);
    connect(redo_,&QPushButton::clicked,board_,&Board::redo);
    connect(erase_,&QPushButton::clicked,board_,&Board::clearBoard);
    layout->addWidget(toolbar);
    layout->addWidget(board_,1);
    count_->setToolTip("Saved locally · BTC / USD simulation");
    return page;
}

void Lab::updateBoard() {
    const auto& sheet = board_->sheet();
    const auto n = sheet.marks().size();
    hide_->setChecked(board_->hidden);
    hide_->setText(board_->hidden ? "Show all" : "Hide all");
    auto_->setChecked(board_->autoFit);
    manage_->setEnabled(n>0);
    count_->setText(QString("%1 drawing%2").arg(n).arg(n==1 ? "" : "s"));
    undo_->setEnabled(sheet.canUndo());
    redo_->setEnabled(sheet.canRedo());
    int locked = 0;
    for (int i=0; i<sheet.visibleCount(); ++i) if (sheet.visible(i).locked) ++locked;
    erase_->setText(locked ? "Clear unlocked" : "Clear all");
    erase_->setEnabled(locked<sheet.visibleCount());
}

QWidget* Lab::options() {
    auto* bar = band();
    auto* h = row(bar);
    h->addWidget(label("BTC / USD    5m","instrument"));
    h->addWidget(label("SIMULATED","eyebrow"));
    h->addStretch();
    examples_ = combo({"Examples","Line","Ellipse","Rectangle","Retracement","Extension"});
    connect(examples_,&QComboBox::activated,this,[this](int i){
        if (i) canvas_->example(Tool(i-1));
        examples_->setCurrentIndex(0);
    });
    h->addWidget(examples_);
    stage_ = combo({"1   Raw points","2   Even points","3   Fitted","4   Compare"},3);
    h->addWidget(stage_);
    connect(stage_,&QComboBox::currentIndexChanged,this,[this](int i){
        canvas_->view = Canvas::View(i);
        canvas_->update();
        updateHint();
    });
    return bar;
}

QWidget* Lab::footer() {
    auto* bar = band();
    auto* v = new QVBoxLayout(bar);
    v->setContentsMargins(18,14,18,14);
    v->setSpacing(12);
    hint_ = label("","hint");
    hint_->setWordWrap(true);
    hint_->setMinimumHeight(36);
    v->addWidget(hint_);
    auto* controls = row();
    replay_ = new QPushButton("Replay   R");
    connect(replay_,&QPushButton::clicked,this,[this]{ canvas_->replay(); });
    clear_ = new QPushButton("Clear");
    connect(clear_,&QPushButton::clicked,this,[this]{ canvas_->clear(); });
    auto* reset = new QPushButton("Recenter");
    connect(reset,&QPushButton::clicked,this,[this]{ canvas_->centerChart(); });
    controls->addWidget(replay_);
    controls->addWidget(clear_);
    controls->addWidget(reset);
    controls->addStretch();
    v->addLayout(controls);
    return bar;
}

QWidget* Lab::inspector() {
    auto* side = new QWidget;
    side->setObjectName("panel");
    side->setFixedWidth(326);
    auto* v = new QVBoxLayout(side);
    v->setContentsMargins(21,21,21,17);
    v->setSpacing(9);
    v->addWidget(tag_ = label("","eyebrow"));
    v->addWidget(summary_ = label("","title"));
    v->addWidget(metrics_ = label(""));
    v->addSpacing(7);
    v->addWidget(reason_ = label("","explain"));
    reason_->setWordWrap(true);
    reason_->setMinimumHeight(76);
    v->addSpacing(10);
    v->addWidget(label("OUTLINE FIT    /    100","eyebrow"));
    for (int i=0; i<4; ++i) {
        auto* b = new MatchButton;
        matches_[i] = b;
        v->addWidget(b);
        connect(b,&QPushButton::clicked,this,[this,i]{
            canvas_->choose(interpret(canvas_->analysis().ranked[i].shape,canvas_->item().stroke));
        });
    }
    loss_ = label("");
    loss_->setWordWrap(true);
    loss_->setMinimumHeight(51);
    loss_->setToolTip("Each outline starts at 100. We deduct points for distance from the model, "
                      "path length mismatch and, for closed shapes, an end gap. These are fit scores, not probabilities.");
    v->addWidget(loss_);
    v->addStretch();
    auto* rule = new QFrame;
    rule->setObjectName("rule");
    v->addWidget(rule);
    v->addSpacing(5);
    v->addWidget(label("WHAT DID YOU DRAW?","eyebrow"));

    expected_ = combo({});
    expected_->setObjectName("intended");
    for (int i=0; i<=int(Tool::Ink); ++i) expected_->addItem(name(Tool(i)));
    v->addWidget(expected_);
    connect(expected_,&QComboBox::activated,this,[this](int i){ canvas_->choose(Tool(i)); });
    v->addWidget(save_ = new QPushButton("Save gesture    " + QKeySequence(QKeySequence::Save).toString(QKeySequence::NativeText)));
    save_->setObjectName("save");
    connect(save_,&QPushButton::clicked,this,&Lab::saveCurrent);
    v->addWidget(feedback_ = label(""));
    feedback_->setWordWrap(true);
    feedback_->setMinimumHeight(36);
    return side;
}

void Lab::cycle() { stage_->setCurrentIndex((stage_->currentIndex()+1)%4); }

void Lab::updateHint() {
    updateBoard();
    const QStringList steps{"Blue dots are recorded pointer positions. White marks the start.",
                            "81 evenly spaced samples give fast and slow sections equal weight per pixel.",
                            "The selected geometry replaces the ink. A bracket becomes Fibonacci levels.",
                            "Blue is your stroke. Gold is the fitted geometry."};
    hint_->setText(canvas_->hasStroke() ? steps[stage_->currentIndex()] : QString{});
}

void Lab::updateResult() {
    const auto& a = canvas_->analysis();
    const bool valid = canvas_->hasStroke();
    const auto selected = canvas_->selected();
    const bool loaded = canvas_->saved();
    tag_->setText(canvas_->demo() ? "EXAMPLE" : loaded ? "SAVED GESTURE" : "YOUR STROKE");
    summary_->setText(valid ? name(selected) : "Ready to draw");
    const auto& s = canvas_->item().stroke;
    metrics_->setText(valid ? QString("%1 points   /   %2 ms   /   %3 px gap").arg(s.size()).arg(s.back().ms).arg(qRound(a.gap)) : "One stroke at a time");
    reason_->setText(valid ? explain(selected) : QString{});
    for (int i=0; i<4; ++i) {
        auto* b = static_cast<MatchButton*>(matches_[i]);
        b->setVisible(valid);
        if (!valid) continue;
        const auto& fit = a.ranked[i];
        b->score = qRound(fit.score);
        b->selected = shapeForTool(selected) == fit.shape;
        b->setToolTip(fit.eligible ? "Preview this outline" : "This outline has too little span or no distinct endpoints");
        b->setText(fit.shape == Shape::Bracket ? "Open bracket" : name(interpret(fit.shape,s)));
        b->update();
    }
    QString losses = "Select an outline to see which errors reduced its score.";
    if (!valid) losses.clear();
    if (valid && selected != Tool::Ink) {
        const auto& fit = a.fit(shapeForTool(selected));
        losses = fit.eligible ? QString("Deductions from 100\nPath error  %1    Length  %2    Gap  %3")
            .arg(fit.outlineLoss,0,'f',1).arg(fit.lengthLoss,0,'f',1).arg(fit.gapLoss,0,'f',1) :
            "This stroke lacks the width, height or distinct endpoints needed by this outline.";
    }
    loss_->setText(losses);
    expected_->setEnabled(valid);
    expected_->setToolTip("Choose the shape you meant before saving. The original prediction is kept too.");
    expected_->setCurrentIndex(valid ? int(selected) : -1);
    save_->setEnabled(valid && !canvas_->demo() && !loaded);
    clear_->setEnabled(valid);
    replay_->setEnabled(valid);
    feedback_->setText(canvas_->demo() ? "Sketch your own to save a sample." : loaded ?
        "Saved as " + name(canvas_->item().intended) + "   /   originally " + name(canvas_->item().predicted) :
        "Saved locally only when you choose Save gesture.");
    updateHint();
}
} // namespace sketch
