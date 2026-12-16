#include "lab/sketch/Lab.hpp"
#include "lab/sketch/Market.hpp"
#include <QApplication>
#include <QMenu>
#include <QLabel>
#include <QListWidget>
#include <QLineEdit>
#include <QDialog>
#include <QComboBox>
#include <QFile>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <limits>

namespace {
using namespace sketch;

Stroke trace(Path points) {
    Stroke result;
    for (auto p : points) result.push_back({p, int(result.size())*12});
    return result;
}

TEST(SketchAnalysis, TimingAndDensityDoNotChangeStraightFit) {
    auto sparse = trace({{2,5},{122,65}});
    auto dense = trace({{2,5},{2,5},{4,6},{10,9},{60,34},{122,65}});
    dense.back().ms = 5000;
    auto a = analyze(sparse), b = analyze(dense);
    ASSERT_EQ(a.even.size(), 81u);
    ASSERT_EQ(b.even.size(), a.even.size());
    EXPECT_EQ(b.choice(60), Shape::Line);
    for (size_t i=0; i<a.even.size(); ++i) {
        EXPECT_NEAR(a.even[i].x,b.even[i].x,1e-8);
        EXPECT_NEAR(a.even[i].y,b.even[i].y,1e-8);
    }
}

TEST(SketchAnalysis, ClosedShapesCanStartOnAnEdgeAndGoEitherWay) {
    auto rect = trace({{75,8},{130,10},{130,92},{10,91},{9,10},{76,6}});
    Stroke oval;
    for (int i=0; i<=80; ++i) {
        const auto a = i * .07854;
        oval.push_back({{110+95*std::sin(a),55+45*std::cos(a)},i});
    }
    for (int i=0; i<2; ++i) {
        EXPECT_EQ(analyze(rect).choice(60), Shape::Box);
        EXPECT_EQ(analyze(oval).choice(60), Shape::Ellipse);
        std::reverse(rect.begin(),rect.end());
        std::reverse(oval.begin(),oval.end());
    }
}

TEST(SketchAnalysis, AShortReturnArmStillFitsAndMirroringDoesNotReverseDirection) {
    for (double sign : {1.,-1.}) {
        auto path = trace({{0,2},{80*sign,4},{202*sign,7},{198*sign,154},{125*sign,150}});
        EXPECT_EQ(interpret(analyze(path).choice(60),path),Tool::Retracement);
        std::reverse(path.begin(),path.end());
        EXPECT_EQ(interpret(analyze(path).choice(60),path),Tool::Extension);
    }
}

TEST(SketchAnalysis, EachDeductionIsVisibleAndRaisingTheThresholdKeepsInk) {
    auto a = analyze(trace({{10,20},{100,20},{100,110},{12,110},{10,30}}));
    const auto& box = a.fit(Shape::Box);
    EXPECT_TRUE(box.eligible);
    EXPECT_GT(box.gapLoss,0);
    EXPECT_NEAR(box.score,100 - box.outlineLoss - box.lengthLoss - box.gapLoss,1e-8);
    EXPECT_EQ(a.choice(60),Shape::Box);
    EXPECT_EQ(a.choice(100),Shape::Ink);
}

TEST(SketchAnalysis, RejectsTinyInvalidAndErraticStrokes) {
    EXPECT_EQ(analyze({}).choice(60),Shape::Ink);
    EXPECT_EQ(analyze(trace({{3,4},{3,4}})).choice(60),Shape::Ink);
    EXPECT_EQ(analyze(trace({{0,0},{7,0}})).choice(60),Shape::Ink);
    EXPECT_EQ(analyze(trace({{0,0},{1,std::numeric_limits<double>::infinity()}})).choice(60),Shape::Ink);
    EXPECT_EQ(analyze(trace({{0,0},{80,90},{15,12},{80,10},{5,100},{80,90},{40,12}})).choice(60),Shape::Ink);
}

TEST(SketchInput, MovementAndHoldAreMutuallyExclusive) {
    Intent intent;
    intent.begin({10,10},300,5);
    EXPECT_EQ(intent.update({13,14},299),Intent::Pending);
    EXPECT_EQ(intent.update({13,14},300),Intent::Draw);
    EXPECT_EQ(intent.update({60,60},310),Intent::Draw);
    intent.cancel();
    EXPECT_EQ(intent.update({13,14},300),Intent::Idle);
    intent.begin({10,10},300,5);
    EXPECT_EQ(intent.update({16,10},30),Intent::Pan);
    EXPECT_EQ(intent.update({16,10},600),Intent::Pan);
    intent.begin({10,10},0,5);
    EXPECT_EQ(intent.state(),Intent::Draw);
}

TEST(SketchLibrary, ExactTimingLabelsAndPredictionSurviveReload) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto path = dir.filePath("gesture.json");
    Recording input{trace({{0,0},{80.125,21.5},{95,22}}),100,100,-41,Tool::Box,Tool::Line};
    ASSERT_TRUE(save(path,input));
    Recording output;
    ASSERT_TRUE(load(path,output));
    EXPECT_EQ(output.intended,Tool::Box);
    EXPECT_EQ(output.predicted,Tool::Line);
    EXPECT_EQ(output.pan,-41);
    ASSERT_EQ(output.stroke.size(),3u);
    EXPECT_EQ(output.stroke[1].pos.x,80.125);
    EXPECT_EQ(output.stroke[2].ms,24);
    input.stroke.back().ms = 3;
    ASSERT_TRUE(save(path,input));
    EXPECT_FALSE(load(path,output));
    EXPECT_EQ(output.stroke.back().ms,24);
    input.stroke.back().ms = 25;
    input.width = 0;
    ASSERT_TRUE(save(path,input));
    EXPECT_FALSE(load(path,output));
}

TEST(SketchCanvas, ExamplePathsClassifyAndRender) {
    Canvas canvas(nullptr);
    canvas.resize(850,600);
    for (auto tool : {Tool::Line, Tool::Ellipse, Tool::Box, Tool::Retracement, Tool::Extension}) {
        canvas.example(tool);
        EXPECT_EQ(canvas.selected(),tool);
        for (auto view : {Canvas::Raw,Canvas::Even,Canvas::Fit,Canvas::Compare}) {
            canvas.view = view;
            EXPECT_FALSE(canvas.grab().isNull());
        }
    }
}

TEST(SketchCanvas, PressDragCancelAndReplay) {
    Canvas canvas(nullptr);
    canvas.resize(800,600);
    canvas.show();
    canvas.holdMs = 5000;
    QTest::mousePress(&canvas, Qt::LeftButton, {}, {90,100});
    QTest::mouseMove(&canvas,{220,150});
    QTest::mouseRelease(&canvas, Qt::LeftButton, {}, {250,170});
    EXPECT_FALSE(canvas.hasStroke());
    canvas.holdMs = 0;
    QTest::mousePress(&canvas,Qt::LeftButton,{}, {60,80});
    QTest::mouseRelease(&canvas,Qt::LeftButton,{}, {61,80});
    EXPECT_FALSE(canvas.hasStroke());
    QTest::mousePress(&canvas,Qt::LeftButton,{}, {60,80});
    QTest::mouseRelease(&canvas,Qt::LeftButton,{}, {240,200});
    ASSERT_TRUE(canvas.hasStroke());
    EXPECT_EQ(canvas.selected(),Tool::Line);
    QTest::mousePress(&canvas,Qt::LeftButton,{}, {60,80});
    QEvent lost(QEvent::UngrabMouse);
    QApplication::sendEvent(&canvas,&lost);
    QTest::mouseRelease(&canvas,Qt::LeftButton,{}, {170,180});
    EXPECT_EQ(canvas.item().stroke.back().pos.x,240);
    canvas.replay();
    EXPECT_TRUE(canvas.busy());
    canvas.cancel();
    EXPECT_FALSE(canvas.busy());
    canvas.clear();
    EXPECT_FALSE(canvas.hasStroke());
}

TEST(SketchTiming, PausesResumeTheRemainingTimeAndFireExactlyOnce) {
    Countdown timer;
    timer.begin(3000);
    EXPECT_FALSE(timer.advance(1100));
    timer.pause(true);
    EXPECT_FALSE(timer.advance(40000));
    EXPECT_NEAR(timer.fraction(),1900./3000,1e-9);
    timer.pause(false);
    EXPECT_FALSE(timer.advance(1899));
    EXPECT_TRUE(timer.advance(1));
    EXPECT_FALSE(timer.advance(1));
}

TEST(SketchSheet, CommittedChangesKeepTheOriginalStrokeAndUndoInOneStep) {
    Recording rec{trace({{0,0},{70,50},{150,100}}),200,200};
    Sheet sheet;
    sheet.start(rec,analyze(rec.stroke));
    ASSERT_EQ(sheet.preview()->form,Form::Line);
    sheet.cycle(-1);
    EXPECT_EQ(sheet.preview()->form,Form::Ink);
    sheet.choose(Form::Ray);
    sheet.tint(2);
    EXPECT_TRUE(sheet.marks().empty());
    sheet.accept();
    sheet.accept();
    ASSERT_EQ(sheet.marks().size(),1u);
    auto first = sheet.marks().front();
    EXPECT_EQ(first.form,Form::Ray);
    EXPECT_EQ(first.color,2);
    sheet.undo();
    EXPECT_TRUE(sheet.marks().empty());
    sheet.redo();
    sheet.edit(0);
    sheet.choose(Form::Horizontal);
    sheet.discard();
    EXPECT_EQ(sheet.marks().front(),first);
    sheet.edit(0);
    sheet.choose(Form::Extended);
    sheet.accept();
    EXPECT_EQ(sheet.marks().front().source,first.source);
    sheet.undo();
    EXPECT_EQ(sheet.marks().front(),first);
    sheet.edit(0);
    sheet.remove();
    EXPECT_FALSE(sheet.canRedo());
    EXPECT_TRUE(sheet.marks().empty());
    sheet.undo();
    EXPECT_EQ(sheet.marks().front(),first);
}

TEST(SketchSheet, FreehandIsStillFirstOnMissAndFibCanBeReversed) {
    Recording rec{trace({{10,10},{180,15},{181,165},{50,168}}),200,200};
    Sheet sheet;
    sheet.start(rec,analyze(rec.stroke));
    EXPECT_EQ(sheet.preview()->form,Form::Retracement);
    sheet.choose(Form::Extension);
    sheet.accept();
    EXPECT_EQ(sheet.marks().front().form,Form::Extension);
    rec.threshold = 100;
    sheet.start(rec,analyze(rec.stroke));
    EXPECT_EQ(sheet.preview()->form,Form::Ink);
    sheet.accept();
    sheet.clear();
    sheet.undo();
    EXPECT_EQ(sheet.marks().size(),2u);
}

TEST(SketchSheet, FirstPreviewPreservesRecordedPredictions) {
    // Locally collected, labelled gestures can be replayed read-only. CI
    // exercises the same route with fixtures and has no user data dependency.
    const auto folder = qEnvironmentVariable("SENTINEL_SKETCH_FIXTURES");
    const std::array<Form,6> forms{Form::Line,Form::Ellipse,Form::Box,Form::Retracement,Form::Extension,Form::Ink};
    auto check = [&](const Recording& rec) {
        Sheet sheet;
        sheet.start(rec,analyze(rec.stroke));
        ASSERT_TRUE(sheet.preview());
        EXPECT_EQ(sheet.preview()->form,forms.at(int(rec.predicted)));
    };
    check({trace({{10,20},{120,22},{123,100},{60,100}}),160,120,0,Tool::Retracement,Tool::Retracement});
    check({trace({{10,20},{120,22},{123,100},{60,100}}),160,120,0,Tool::Retracement,Tool::Ink,300,100});
    if (folder.isEmpty()) return;
    QDir fixtures(folder);
    const auto files = fixtures.entryList({"*.json"},QDir::Files);
    ASSERT_FALSE(files.isEmpty());
    int fallback = 0;
    for (const auto& f : files) {
        Recording rec;
        ASSERT_TRUE(load(fixtures.filePath(f),rec));
        check(rec);
        if (rec.predicted==Tool::Ink && rec.intended!=Tool::Ink) ++fallback;
    }
    qInfo("Compared %d saved predictions including %d freehand fallbacks",int(files.size()),fallback);
}

TEST(SketchSheet, ClearRespectsTheVisibleLockAndUndoesInOneStep) {
    Recording rec{trace({{50,50},{150,150}}),200,200};
    Sheet sheet;
    sheet.start(rec,analyze(rec.stroke));
    sheet.accept();
    sheet.start(rec,analyze(rec.stroke));
    sheet.toggle(Adjustment::Lock);
    sheet.clear();
    ASSERT_EQ(sheet.marks().size(),1u);
    EXPECT_TRUE(sheet.marks().front().locked);
    sheet.undo();
    EXPECT_EQ(sheet.marks().size(),1u);
    sheet.redo();
    sheet.edit(0);
    sheet.toggle(Adjustment::Lock);
    sheet.clear();
    EXPECT_TRUE(sheet.marks().empty());
    sheet.undo();
    ASSERT_EQ(sheet.marks().size(),1u);
    EXPECT_TRUE(sheet.marks().front().locked);
}

TEST(SketchSheet, MeasurementsTrackPanGridAndEmptyFuture) {
    Sheet sheet;
    Recording rec{trace({{24,201},{124,101}}),840,600,23.};
    sheet.start(rec,analyze(rec.stroke));
    auto stats = market::measure(*sheet.preview());
    EXPECT_NEAR(stats.percent,100.*500/46795,1e-8);
    EXPECT_EQ(stats.minutes,50);
    EXPECT_EQ(stats.up+stats.down,10);
    sheet.toggle(Adjustment::Snap);
    const auto [a,z] = market::anchors(*sheet.preview());
    EXPECT_EQ(a.x(),market::origin);
    EXPECT_EQ(z.x(),market::time(50));
    EXPECT_EQ(std::fmod(a.y(),10.),0.);
    EXPECT_EQ(market::measure(*sheet.preview()).minutes,50);
    sheet.choose(Form::Horizontal);
    EXPECT_EQ(market::measure(*sheet.preview()).percent,0.);
    sheet.choose(Form::Ink);
    EXPECT_NEAR(market::anchors(*sheet.preview()).a.x(),market::origin+30000,1);
    rec.pan = -760;
    sheet.start(rec,analyze(rec.stroke));
    stats = market::measure(*sheet.preview());
    EXPECT_EQ(stats.up+stats.down,0);
}

TEST(SketchSheet, ExplicitPositionUsesEntryAndTargetInDrawingOrder) {
    Sheet sheet;
    const auto map=market::defaultView(960,600,0);
    for (auto tool : {Form::Long,Form::Short}) {
        const double y=tool==Form::Long ? 400 : 130;
        Recording rec{trace({{145,y},{500,530-y}}),960,600};
        sheet.start(rec,analyze(rec.stroke),map,tool);
        const auto& mark=*sheet.preview();
        EXPECT_EQ(mark.a,market::world(map,{145,y}));
        EXPECT_EQ(mark.z,market::world(map,{500,530-y}));
        EXPECT_NEAR((mark.z.y()-mark.a.y())/(mark.a.y()-mark.c.y()),2.,1e-6);
    }
}

TEST(SketchBoard, LargeCollectionSurvivesPanAndCacheInvalidation) {
    Board board(nullptr);
    board.resize(1270,740);
    board.show();
    QApplication::processEvents();
    for (int i=0;i<200;++i) {
        const double x=15+(i*109)%850, y=25+(i*47)%440;
        Recording rec{trace({{x,y},{x+215,y+145}}),1192,706};
        board.received(rec,analyze(rec.stroke));
        board.acceptPreview();
    }
    ASSERT_EQ(board.sheet().marks().size(),200u);
    const auto original=board.grab().toImage();
    const auto first=board.sheet().marks().front();
    board.navigate({market::time(-800),market::time(-380),44800,47800});
    EXPECT_FALSE(board.grab().toImage()==original);
    board.navigate({});
    EXPECT_TRUE(board.grab().toImage()==original);
    EXPECT_EQ(board.sheet().marks().front(),first);
    if (qEnvironmentVariableIsSet("SENTINEL_SKETCH_TIMINGS")) {
        for (bool pan : {false,true}) {
            std::vector<double> costs;
            for (int i=0;i<60;++i) {
                QElapsedTimer timer;
                timer.start();
                if (pan) board.navigate({market::time(-i),market::time(420-i),44800,47800});
                const auto frame=board.grab();
                costs.push_back(timer.nsecsElapsed()/1e6);
                ASSERT_FALSE(frame.isNull());
            }
            std::sort(costs.begin(),costs.end());
            qInfo("Lab offscreen 200 trendlines, 1270x740, DPR %.1f, %s: p50 %.2f ms, p95 %.2f ms",
                  board.devicePixelRatioF(),pan ? "pan" : "cached",costs[30],costs[56]);
        }
    }
}

TEST(SketchBoard, HidingPreservesDraftAndMagnetSurvivesFormChange) {
    Board board(nullptr);
    board.resize(1078,634);
    board.show();
    QApplication::processEvents();
    board.magnet=Magnet::Strong;
    Recording rec{trace({{120,320},{370,112}}),1000,600};
    board.received(rec,analyze(rec.stroke));
    const auto p=board.sheet().preview()->a;
    board.cycle(1);
    EXPECT_EQ(board.sheet().preview()->a,p);
    board.hide();
    EXPECT_TRUE(board.sheet().preview());
    board.show();
    board.escape();
    board.arm(Form::TrendFib);
    board.received(rec,analyze(rec.stroke));
    ASSERT_TRUE(board.placing());
    board.hide();
    EXPECT_TRUE(board.placing());
    EXPECT_TRUE(board.sheet().preview());
}

TEST(SketchBoard, DraggingLinkedFirstHandleDoesNotMoveLast) {
    Board board(nullptr);
    board.resize(930,640);
    board.show();
    QApplication::processEvents();
    board.holdMs=0;
    QTest::mousePress(&board,Qt::LeftButton,{}, {120,350});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {520,210});
    board.acceptPreview();
    QTest::mouseClick(&board,Qt::RightButton,{}, {120,350});
    auto* menu=board.findChild<QMenu*>("drawingContext");
    ASSERT_TRUE(menu && menu->isVisible());
    for (auto* a : menu->actions()) if (a->text()==linkTitle(Link::CandleLow)) {
        QTest::mouseClick(menu,Qt::LeftButton,{},menu->actionGeometry(a).center());
        break;
    }
    QApplication::processEvents();
    const auto mark=board.sheet().marks().front();
    ASSERT_EQ(mark.link,Link::CandleLow);
    board.select(0);
    const auto start=market::project(board.mapping(),mark.a).toPoint();
    QTest::mousePress(&board,Qt::LeftButton,{},start);
    QTest::mouseMove(&board,start-QPoint(0,40));
    QTest::mouseRelease(&board,Qt::LeftButton,{},start-QPoint(0,40));
    ASSERT_TRUE(board.sheet().preview());
    EXPECT_EQ(board.sheet().preview()->z,mark.z);
    EXPECT_EQ(board.sheet().preview()->a.y(),mark.a.y());
}

TEST(SketchBoard, DismissingContextDuringAnotherPreviewDoesNotLoseCachedGeometry) {
    Board board(nullptr);
    board.resize(900,620);
    board.show();
    QApplication::processEvents();
    Recording first{trace({{110,420},{510,220}}),822,586};
    Recording next{trace({{45,80},{245,80}}),822,586};
    board.received(first,analyze(first.stroke));
    board.acceptPreview();
    board.received(next,analyze(next.stroke));
    QTest::mouseClick(&board,Qt::RightButton,{}, {310,320});
    auto* menu=board.findChild<QMenu*>("drawingContext");
    ASSERT_TRUE(menu && menu->isVisible());
    ASSERT_EQ(board.sheet().editing(),0);
    ASSERT_FALSE(board.grab().isNull());
    QTest::keyClick(menu,Qt::Key_Escape);
    QApplication::processEvents();
    ASSERT_FALSE(board.sheet().preview());
    ASSERT_EQ(board.sheet().marks().size(),2u);
    const auto after=board.grab().toImage();
    board.navigate({});
    EXPECT_TRUE(after==board.grab().toImage());
}

TEST(SketchMarket, ProjectionRoundTripsThroughRasterAtEachScale) {
    const QPointF point(market::time(143)+751,46123.25);
    for (double dpr : {1.,1.5,2.}) for (int tf : {1,5,15,30,60}) {
        market::Window window{market::time(-200),market::time(460),43000,46500};
        const auto map=window.map({913,575},dpr,tf);
        ASSERT_TRUE(map.valid);
        const auto back=market::world(map,market::project(map,point));
        EXPECT_NEAR(point.x(),back.x(),.01);
        EXPECT_NEAR(point.y(),back.y(),1e-7);
    }
}

TEST(SketchMarket, StableVolumeAndMagnets) {
    market::Rows rows;
    const auto whole=market::bar(0,60,&rows);
    double volume=0, value=0, rowsTotal=0;
    for (const auto& [k,row] : rows) rowsTotal+=row.volume();
    for (int i=0;i<60;i+=5) {
        auto b=market::bar(i,5);
        volume+=b.volume; value+=b.value;
    }
    EXPECT_NEAR(rowsTotal,volume,.000001);
    EXPECT_NEAR(value,whole.value,.00001);
    auto levels=market::levels(rows);
    EXPECT_GE(levels.vah,levels.poc);
    EXPECT_LE(levels.val,levels.poc);
    const auto view=market::defaultView(1000,600,0);
    QPointF p(market::time(3),47500);
    EXPECT_EQ(market::snap(view,p,Magnet::Weak),p);
    EXPECT_EQ(market::snap(view,p,Magnet::Strong).y(),market::bar(0,5).high);
    p.setY(market::bar(0,5).high+1);
    EXPECT_EQ(market::snap(view,p,Magnet::Weak).y(),market::bar(0,5).high);
}

TEST(SketchBoard, AttachFreezeMoveAndResize) {
    Board board(nullptr);
    board.resize(930,640);
    board.show();
    QApplication::processEvents();
    board.holdMs=0;
    QTest::mousePress(&board,Qt::LeftButton,{}, {120,350});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {520,210});
    board.acceptPreview();
    auto click=[&](Link link){
        const auto pos=market::project(board.mapping(),board.sheet().marks().front().a).toPoint();
        QTest::mouseClick(&board,Qt::RightButton,{},pos);
        auto* menu=board.findChild<QMenu*>("drawingContext");
        ASSERT_TRUE(menu && menu->isVisible());
        QAction* target=nullptr;
        for (auto* a : menu->actions()) if (a->text()==linkTitle(link)) target=a;
        ASSERT_TRUE(target && target->isEnabled());
        QTest::mouseClick(menu,Qt::LeftButton,{},menu->actionGeometry(target).center());
        QApplication::processEvents();
        QApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
    };
    click(Link::Poc);
    ASSERT_EQ(board.sheet().marks().size(),1u);
    auto before=board.sheet().marks().front();
    ASSERT_EQ(before.link,Link::Poc);
    market::Rows rows;
    market::bar(0,240,&rows);
    EXPECT_EQ(before.a.y(),market::levels(rows).poc);
    click(Link::Fixed);
    EXPECT_EQ(board.sheet().marks()[0].link,Link::Fixed);
    EXPECT_EQ(board.sheet().marks()[0].a,before.a);
    board.select(0);
    const auto end=market::project(board.mapping(),before.z).toPoint();
    QTest::mousePress(&board,Qt::LeftButton,{},end);
    QTest::mouseMove(&board,end+QPoint(40,40));
    QTest::mouseRelease(&board,Qt::LeftButton,{},end+QPoint(40,40));
    ASSERT_TRUE(board.sheet().preview());
    EXPECT_FALSE(board.timed());
    EXPECT_EQ(board.sheet().preview()->a,before.a);
    EXPECT_NE(board.sheet().preview()->z,before.z);
    board.acceptPreview();
    board.undo();
    EXPECT_EQ(board.sheet().marks()[0].z,before.z);
}

TEST(SketchBoard, ToolCatalogThirdPointAndCameraStability) {
    QTemporaryDir dir;
    Lab lab(QDir(dir.path()));
    lab.show();
    QApplication::processEvents();
    auto* board=static_cast<Board*>(lab.findChild<QWidget*>("board"));
    ASSERT_TRUE(board);
    const auto screen=qEnvironmentVariable("SENTINEL_SKETCH_PREVIEW");
    const auto draw=[&](Form f){
        board->arm(f);
        QTest::mousePress(board,Qt::LeftButton,{}, {210,418});
        QTest::mouseMove(board,{368,295});
        QTest::mouseRelease(board,Qt::LeftButton,{}, {565,187});
    };
    draw(Form::TrendFib);
    ASSERT_TRUE(board->placing());
    board->escape();
    EXPECT_TRUE(board->sheet().marks().empty());
    for (int i=0;i<int(Form::Note);++i) {
        Form f=Form(i);
        draw(f);
        ASSERT_TRUE(board->sheet().preview()) << i;
        EXPECT_EQ(board->sheet().preview()->form,f);
        if (f==Form::TrendFib || f==Form::Pattern || f==Form::Channel) {
            ASSERT_TRUE(board->placing());
            EXPECT_FALSE(board->timed());
            QTest::mouseMove(board,{605,360});
            QTest::mouseClick(board,Qt::LeftButton,{}, {605,360});
            EXPECT_FALSE(board->placing());
        }
        EXPECT_TRUE(board->timed());
        EXPECT_FALSE(board->grab().isNull());
        board->acceptPreview();
        board->clearBoard();
    }
    draw(Form::Profile);
    board->acceptPreview();
    auto before=board->sheet().marks()[0];
    const auto anchor=market::project(board->mapping(),before.a);
    board->zoom(anchor,.85,.8);
    EXPECT_LT(QLineF(anchor,market::project(board->mapping(),before.a)).length(),.01);
    auto* layer=lab.findChild<QComboBox*>("chartLayer");
    ASSERT_TRUE(layer);
    for (int i : {1,2,3,0}) {
        layer->setCurrentIndex(i);
        if (!screen.isEmpty()) ASSERT_TRUE(lab.grab().save(screen+QString(".layer%1.png").arg(i)));
        EXPECT_EQ(board->sheet().marks()[0],before);
    }
    for (int tf : {1,15,60,5}) {
        board->setInterval(tf);
        EXPECT_EQ(board->sheet().marks()[0],before);
        EXPECT_LT(QLineF(anchor,market::project(board->mapping(),before.a)).length(),.01);
    }
    board->clearBoard();
    layer->setCurrentIndex(2);
    board->navigate({market::time(154),market::time(194),45800,47000});
    if (!screen.isEmpty()) ASSERT_TRUE(lab.grab().save(screen+".flow.png"));
    if (!screen.isEmpty()) {
        board->navigate({});
        layer->setCurrentIndex(1);
        auto preview=[&](Form form,QPoint start,QPoint end,int swatch) {
            board->arm(form);
            QTest::mousePress(board,Qt::LeftButton,{},start);
            QTest::mouseRelease(board,Qt::LeftButton,{},end);
            board->findChildren<QPushButton*>("swatch").at(swatch)->click();
        };
        preview(Form::Vwap,{135,295},{322,165},4);
        board->acceptPreview();
        preview(Form::Long,{849,482},{1093,345},5);
        board->acceptPreview();
        preview(Form::Profile,{110,410},{425,135},0);
        ASSERT_TRUE(lab.grab().save(screen+".studies.png"));
    }
}

TEST(SketchWindow, FavoritesAndThirdPointFromCompact) {
    QTemporaryDir dir;
    Lab lab(QDir(dir.path()));
    lab.show();
    QApplication::processEvents();
    auto* board=static_cast<Board*>(lab.findChild<QWidget*>("board"));
    auto* tools=lab.findChild<QPushButton*>("drawingTools");
    ASSERT_TRUE(board && tools);
    QTimer::singleShot(0,&lab,[&]{
        auto* dialog=lab.findChild<QDialog*>("drawingLibrary");
        ASSERT_TRUE(dialog);
        auto* list=dialog->findChild<QListWidget*>();
        EXPECT_EQ(list->count(),20);
        dialog->findChild<QLineEdit*>()->setText("VWAP");
        EXPECT_EQ(list->count(),1);
        dialog->accept();
    });
    QTimer::singleShot(2000,&lab,[&]{
        if (auto* modal=QApplication::activeModalWidget()) { modal->close(); FAIL() << "Unexpected modal"; }
    });
    tools->click();
    ASSERT_EQ(board->armed(),Form::Vwap);
    board->escape();
    Recording rec{trace({{60,120},{465,120},{465,360},{110,360}}),board->width()-78,board->height()-34};
    board->received(rec,analyze(rec.stroke));
    ASSERT_EQ(board->sheet().preview()->form,Form::Retracement);
    for (auto* b : board->findChildren<QPushButton*>("option"))
        if (b->text()==title(Form::TrendFib)) b->click();
    ASSERT_TRUE(board->placing());
    EXPECT_FALSE(board->timed());
    QTest::mouseClick(board,Qt::LeftButton,{}, {560,270});
    EXPECT_TRUE(board->timed());
    board->acceptPreview();
    EXPECT_EQ(board->sheet().marks().front().form,Form::TrendFib);
}

TEST(SketchBoard, ArchiveRestoresOverThirtyAndPreservesBadFile) {
    QTemporaryDir dir;
    auto file=dir.filePath("sample.drawings");
    Board board(nullptr);
    board.openArchive(file);
    board.resize(920,660);
    Recording rec{trace({{120,320},{370,112}}),842,626};
    for (int i=0;i<45;++i) {
        board.received(rec,analyze(rec.stroke));
        board.acceptPreview();
    }
    board.action(4,false);
    board.flush();
    Board restored(nullptr);
    restored.openArchive(file);
    ASSERT_EQ(restored.sheet().marks().size(),45u);
    EXPECT_TRUE(restored.sheet().marks()[4].hidden);
    EXPECT_EQ(restored.sheet().marks()[3].a,board.sheet().marks()[3].a);
    QFile bad(file);
    ASSERT_TRUE(bad.open(QIODevice::WriteOnly));
    bad.write("unreadable");
    bad.close();
    Board other(nullptr);
    other.openArchive(file);
    EXPECT_FALSE(other.status.isEmpty());
    other.received(rec,analyze(rec.stroke));
    other.acceptPreview();
    other.flush();
    ASSERT_TRUE(bad.open(QIODevice::ReadOnly));
    EXPECT_EQ(bad.readAll(),"unreadable");
}

TEST(SketchBoard, WheelAndAxisDragChangeTheMarketUnderThePointer) {
    Board board(nullptr);
    board.resize(910,600);
    board.show();
    QApplication::processEvents();
    const auto before = board.grab().toImage();
    const QPoint pos(370,250);
    QWheelEvent zoom(pos,board.mapToGlobal(pos),{},QPoint(0,120),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
    QApplication::sendEvent(&board,&zoom);
    const auto after = board.grab().toImage();
    EXPECT_FALSE(before==after);
    QTest::mousePress(&board,Qt::LeftButton,{}, {870,240});
    QTest::mouseMove(&board,{870,330});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {870,330});
    EXPECT_FALSE(board.grab().toImage()==after);
}

TEST(SketchBoard, ClickToEditKeyboardAndPan) {
    Board board(nullptr);
    board.resize(810,610);
    board.show();
    QApplication::processEvents();
    board.holdMs = 0;
    QTest::mousePress(&board,Qt::LeftButton,{}, {40,70});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {300,200});
    ASSERT_TRUE(board.sheet().preview());
    QTest::keyClick(&board,Qt::Key_Tab);
    EXPECT_EQ(board.sheet().preview()->form,Form::Ray);
    QTest::keyClick(&board,Qt::Key_Return);
    ASSERT_EQ(board.sheet().marks().size(),1u);
    board.holdMs = 5000;
    QTest::mouseClick(&board,Qt::LeftButton,{}, {180,140});
    ASSERT_EQ(board.sheet().editing(),0);
    QTest::keyClick(&board,Qt::Key_Backspace);
    EXPECT_TRUE(board.sheet().marks().empty());
    board.undo();
    QTest::mousePress(&board,Qt::LeftButton,{}, {220,170});
    QTest::mouseMove(&board,{270,170});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {270,170});
    QTest::mouseClick(&board,Qt::LeftButton,{}, {230,140});
    EXPECT_EQ(board.sheet().editing(),0);
    board.escape();
    EXPECT_EQ(board.sheet().marks().size(),1u);
    board.resize(1000,720);
    QApplication::processEvents();
    QTest::mouseClick(&board,Qt::LeftButton,{}, {293,167});
    EXPECT_EQ(board.sheet().editing(),0);
}

TEST(SketchBoard, TimeoutCommitsAndTheNextStrokeAcceptsImmediately) {
    Board board(nullptr);
    board.resize(800,550);
    board.show();
    QApplication::processEvents();
    board.durationMs = 30;
    board.holdMs = 0;
    for (int i=0; i<2; ++i) {
        QTest::mousePress(&board,Qt::LeftButton,{}, {30,60+i*50});
        QTest::mouseRelease(&board,Qt::LeftButton,{}, {250,80+i*50});
    }
    ASSERT_EQ(board.sheet().marks().size(),1u);
    auto* picker = board.findChild<QFrame*>("picker");
    ASSERT_TRUE(picker && picker->isVisible());
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(picker,&leave);
    EXPECT_TRUE(QTest::qWaitFor([&]{ return board.sheet().marks().size()==2; },2000));
    EXPECT_FALSE(picker->isVisible());
}

TEST(SketchBoard, ReopenedDrawingHasNoDeadlineAfterLeavingCyclingOrResizing) {
    Board board(nullptr);
    board.resize(810,610);
    board.show();
    QApplication::processEvents();
    Recording rec{trace({{40,70},{300,200}}),732,576};
    board.received(rec,analyze(rec.stroke));
    board.acceptPreview();
    board.durationMs = 25;
    QTest::mouseClick(&board,Qt::LeftButton,{}, {180,140});
    ASSERT_EQ(board.sheet().editing(),0);
    auto* picker = board.findChild<QFrame*>("picker");
    ASSERT_NE(picker,nullptr);
    QEnterEvent enter({5,5},{5,5},{5,5});
    QApplication::sendEvent(picker,&enter);
    board.cycle(1);
    board.resize(820,630);
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(picker,&leave);
    QEvent deactivate(QEvent::WindowDeactivate), activate(QEvent::WindowActivate);
    QApplication::sendEvent(&board,&deactivate);
    QApplication::sendEvent(&board,&activate);
    EXPECT_FALSE(QTest::qWaitFor([&]{return !board.sheet().preview();},150));
    EXPECT_EQ(board.sheet().editing(),0);
    board.setDuration(12000);
    EXPECT_FALSE(board.timed());
    board.escape();
    EXPECT_EQ(board.sheet().marks().front().form,Form::Line);
}

TEST(SketchWindow, DurationMenuSelectsLongDelaysWithTheMouse) {
    QTemporaryDir dir;
    Lab lab(QDir(dir.path()));
    lab.show();
    QApplication::processEvents();
    auto* board = static_cast<Board*>(lab.findChild<QWidget*>("board"));
    auto* button = lab.findChild<QPushButton*>("duration");
    ASSERT_TRUE(board && button);
    EXPECT_GT(board->durationMs,3000);
    Recording rec{trace({{40,70},{300,200}}),732,576};
    board->received(rec,analyze(rec.stroke));
    for (int ms : {4000,10000,30000,0,6000}) {
        QTest::mouseClick(button,Qt::LeftButton);
        auto* menu = button->findChild<QMenu*>();
        ASSERT_TRUE(menu && menu->isVisible());
        QAction* choice = nullptr;
        for (auto* action : menu->actions())
            if (action->data().isValid() && action->data().toInt()==ms) choice = action;
        ASSERT_NE(choice,nullptr);
        QTest::mouseClick(menu,Qt::LeftButton,{},menu->actionGeometry(choice).center());
        EXPECT_EQ(board->durationMs,ms);
        EXPECT_EQ(board->timed(),ms>0);
        EXPECT_TRUE(board->sheet().preview());
        EXPECT_TRUE(button->text().contains(choice->text()));
    }
    for (auto* info : lab.findChildren<QLabel*>()) {
        if (info->isVisible()) EXPECT_FALSE(info->text().contains("to draw"));
    }
}

TEST(SketchBoard, CompactClearsLongPositionAndItsLabels) {
    Board board(nullptr);
    board.resize(950,600);
    board.show();
    QApplication::processEvents();
    board.arm(Form::Long);
    QTest::mousePress(&board,Qt::LeftButton,{}, {212,207});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {87,89});
    auto* picker=board.findChild<QFrame*>("picker");
    ASSERT_TRUE(picker && picker->isVisible());
    ASSERT_TRUE(board.sheet().preview());
    const auto& mark=*board.sheet().preview();
    ASSERT_EQ(mark.form,Form::Long);
    const auto frame=picker->geometry();
    EXPECT_TRUE(board.rect().adjusted(0,0,-78,-34).contains(frame));
    for (auto pt : {mark.a,mark.z,mark.c}) {
        const auto center=market::project(board.mapping(),pt).toPoint();
        EXPECT_FALSE(frame.intersects(QRect(center-QPoint(9,9),QSize(19,19))));
    }
    EXPECT_FALSE(frame.intersects(QRect(87,89,126,118)));
    EXPECT_FALSE(frame.intersects(QRect(212,198,155,18)));
}

TEST(SketchBoard, CompactKeepsClearOffsetAndProtectsHandlesOnCrowdedPlot) {
    Board board(nullptr);
    board.resize(950,600);
    board.show();
    QApplication::processEvents();
    auto* picker=board.findChild<QFrame*>("picker");
    ASSERT_TRUE(picker);
    board.arm(Form::Line);
    QTest::mousePress(&board,Qt::LeftButton,{}, {100,203});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {350,200});
    const auto clear=picker->geometry();
    EXPECT_EQ(clear.x(),362);
    board.cycle(1);
    ASSERT_EQ(board.sheet().preview()->form,Form::Ray);
    EXPECT_EQ(picker->geometry(),clear);
    board.positionPicker();
    EXPECT_EQ(picker->geometry(),clear);
    board.escape();
    board.arm(Form::Box);
    QTest::mousePress(&board,Qt::LeftButton,{}, {15,15});
    QTest::mouseRelease(&board,Qt::LeftButton,{}, {850,540});
    ASSERT_TRUE(picker->isVisible());
    for (int x : {15,850})
        for (int y : {15,540})
            EXPECT_FALSE(picker->geometry().intersects(QRect(x-9,y-9,19,19)));
}

TEST(SketchWindow, CompactOpensFullyAndEditsWithoutATimer) {
    QTemporaryDir dir;
    Lab lab(QDir(dir.path()));
    lab.show();
    lab.initialize();
    QApplication::processEvents();
    auto* board = static_cast<Board*>(lab.findChild<QWidget*>("board"));
    auto* placement = lab.findChild<QComboBox*>("placement");
    auto* picker = lab.findChild<QFrame*>("picker");
    ASSERT_TRUE(board && placement && picker);
    ASSERT_EQ(placement->currentText(),"Compact");
    EXPECT_EQ(board->durationMs,6000);
    Recording rec{trace({{150,450},{605,210}}),board->width()-78,board->height()-34};
    board->received(rec,analyze(rec.stroke));
    ASSERT_TRUE(picker->isVisible() && board->timed());
    const auto frame = picker->geometry();
    EXPECT_LE(frame.width(),320);
    EXPECT_LE(frame.height(),144);
    EXPECT_FALSE(frame.contains({605,210}));
    for (auto* b : picker->findChildren<QPushButton*>()) {
        if (!b->isVisible()) continue;
        EXPECT_EQ(picker->childAt(b->mapTo(picker,b->rect().center())),b);
        EXPECT_FALSE(b->accessibleName().isEmpty());
    }
    const auto screen = qEnvironmentVariable("SENTINEL_SKETCH_PREVIEW");
    if (!screen.isEmpty()) {
        ASSERT_TRUE(lab.grab().save(screen+".compact.png"));
        ASSERT_TRUE(picker->grab().save(screen+".detail.png"));
    }
    QEnterEvent enter({5,5},{5,5},{5,5});
    QApplication::sendEvent(picker,&enter);
    EXPECT_TRUE(board->paused());
    EXPECT_EQ(picker->geometry(),frame);
    auto* blue = picker->findChildren<QPushButton*>("swatch").at(1);
    ASSERT_TRUE(blue->isVisible());
    QTest::mouseClick(blue,Qt::LeftButton);
    EXPECT_EQ(board->sheet().preview()->color,1);
    for (auto id : {"weight","snap","dash","lock"}) {
        auto* button = picker->findChild<QPushButton*>(id);
        ASSERT_TRUE(button && button->isVisible() && button->isEnabled());
        QTest::mouseClick(button,Qt::LeftButton);
        EXPECT_TRUE(button->isChecked());
    }
    picker->findChild<QPushButton*>("apply")->click();
    ASSERT_EQ(board->sheet().marks().size(),1u);
    QTest::mouseClick(board,Qt::LeftButton,{}, {378,330});
    ASSERT_EQ(board->sheet().editing(),0);
    EXPECT_FALSE(board->timed());
    EXPECT_FALSE(blue->isEnabled());
    for (auto layout : {"Inline","Docked","Compact"}) {
        placement->setCurrentText(layout);
        auto* lock = picker->findChild<QPushButton*>("lock");
        ASSERT_TRUE(lock && lock->isVisible() && lock->isChecked());
        EXPECT_EQ(picker->childAt(lock->mapTo(picker,lock->rect().center())),lock);
        EXPECT_FALSE(board->timed());
    }
    board->cycle(1);
    board->remove();
    ASSERT_TRUE(board->sheet().preview());
    EXPECT_EQ(board->sheet().preview()->form,Form::Line);
    picker->findChild<QPushButton*>("lock")->click();
    EXPECT_TRUE(blue->isEnabled());
    if (!screen.isEmpty()) {
        ASSERT_TRUE(picker->grab().save(screen+".compact-edit.png"));
    }
    picker->findChild<QPushButton*>("remove")->click();
    EXPECT_TRUE(board->sheet().marks().empty());
    board->undo();
    board->clearBoard();
    ASSERT_EQ(board->sheet().marks().size(),1u);
    const auto& mark = board->sheet().marks().front();
    EXPECT_TRUE(mark.heavy && mark.dashed && mark.snapped && mark.locked);
}

TEST(SketchWindow, InlineHoverAndDockedChooser) {
    QTemporaryDir dir;
    Lab lab(QDir(dir.path()));
    lab.show();
    lab.initialize();
    QApplication::processEvents();
    auto* board = static_cast<Board*>(lab.findChild<QWidget*>("board"));
    ASSERT_TRUE(board && board->isVisible());
    auto* picker = lab.findChild<QFrame*>("picker");
    ASSERT_TRUE(picker);
    lab.findChild<QComboBox*>("placement")->setCurrentText("Inline");
    auto preview = [&](Path path) {
        Recording rec{trace(path),board->width()-78,board->height()-34};
        board->received(rec,analyze(rec.stroke));
    };
    preview({{110,430},{590,202}});
    board->acceptPreview();
    preview({{500,140},{875,144},{879,425},{495,424},{498,141}});
    board->acceptPreview();
    preview({{675,220},{770,222},{986,224},{981,495},{794,488}});
    ASSERT_TRUE(picker->isVisible());
    const auto screen = qEnvironmentVariable("SENTINEL_SKETCH_PREVIEW");
    if (!screen.isEmpty()) {
        ASSERT_TRUE(lab.grab().save(screen+".inline.png"));
    }
    QEnterEvent enter({5,5},{5,5},{5,5});
    QApplication::sendEvent(picker,&enter);
    EXPECT_TRUE(board->paused());
    auto* mint = picker->findChildren<QPushButton*>("swatch").at(2);
    ASSERT_TRUE(mint->isVisible());
    mint->click();
    EXPECT_EQ(board->sheet().preview()->color,2);
    if (!screen.isEmpty()) {
        ASSERT_TRUE(lab.grab().save(screen+".expanded.png"));
    }
    QEvent leave(QEvent::Leave);
    QApplication::sendEvent(picker,&leave);
    EXPECT_FALSE(mint->isVisible());
    EXPECT_FALSE(board->paused());
    picker->findChild<QPushButton*>("apply")->click();
    EXPECT_EQ(board->sheet().marks().size(),3u);
    lab.findChild<QComboBox*>("placement")->setCurrentIndex(1);
    preview({{100,200},{600,50}});
    ASSERT_TRUE(picker->findChild<QPushButton*>("option")->isVisible());
    EXPECT_NEAR(picker->geometry().center().x(),(board->width()-78)/2,2);
    EXPECT_LT(picker->height(),55);
    if (!screen.isEmpty()) {
        ASSERT_TRUE(lab.grab().save(screen+".docked.png"));
    }
    picker->findChild<QPushButton*>("cancel")->click();
    EXPECT_EQ(board->sheet().marks().size(),3u);
    lab.findChild<QComboBox*>("placement")->setCurrentIndex(0);
    lab.resize(1040,700);
    QApplication::processEvents();
    const auto& fib = board->sheet().marks().back();
    const auto at = market::project(board->mapping(),QPointF((fib.a.x()+fib.z.x())/2,fib.z.y())).toPoint();
    QTest::mouseClick(board,Qt::LeftButton,{},at);
    ASSERT_EQ(board->sheet().editing(),2);
    EXPECT_FALSE(board->timed());
    EXPECT_TRUE(picker->findChild<QPushButton*>("remove")->isVisible());
    if (!screen.isEmpty()) {
        ASSERT_TRUE(lab.grab().save(screen+".edit.png"));
    }
    picker->findChild<QPushButton*>("remove")->click();
    EXPECT_EQ(board->sheet().marks().size(),2u);
}

TEST(SketchWindow, SampleCollection) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    Lab lab(QDir(dir.path()));
    lab.show();
    lab.initialize();
    QApplication::processEvents();
    for (auto* b : lab.findChildren<QPushButton*>("mode"))
        if (b->text()=="Inspect") b->click();
    QApplication::processEvents();
    auto* saveButton = lab.findChild<QPushButton*>("save");
    ASSERT_NE(saveButton,nullptr);
    EXPECT_FALSE(saveButton->isEnabled());
    const QString screen = qEnvironmentVariable("SENTINEL_SKETCH_PREVIEW");
    if (!screen.isEmpty()) {
        ASSERT_TRUE(lab.grab().save(screen));
    }
    auto* plot = lab.findChild<QWidget*>("plot");
    ASSERT_NE(plot,nullptr);
    auto* hold = lab.findChild<QComboBox*>("hold");
    auto* intended = lab.findChild<QComboBox*>("intended");
    ASSERT_TRUE(hold && intended);
    hold->setCurrentIndex(0);
    QTest::mousePress(plot,Qt::LeftButton,{}, {60,80});
    QTest::mouseRelease(plot,Qt::LeftButton,{}, {240,200});
    ASSERT_TRUE(saveButton->isEnabled());
    intended->setCurrentIndex(int(Tool::Ellipse));
    intended->activated(int(Tool::Ellipse));
    saveButton->click();
    EXPECT_FALSE(saveButton->isEnabled());
    auto files = QDir(dir.path()).entryList({"*.json"});
    ASSERT_EQ(files.size(),1);
    Recording item;
    ASSERT_TRUE(load(dir.filePath(files.front()),item));
    EXPECT_EQ(item.predicted,Tool::Line);
    EXPECT_EQ(item.intended,Tool::Ellipse);
    Canvas loaded(nullptr);
    loaded.review(item);
    EXPECT_TRUE(loaded.saved());
    EXPECT_EQ(loaded.selected(),Tool::Line);
    EXPECT_EQ(loaded.item().intended,Tool::Ellipse);
    EXPECT_TRUE(loaded.busy());
    loaded.cancel();
    QTest::mousePress(plot,Qt::LeftButton,{}, {60,80});
    QTest::mouseRelease(plot,Qt::LeftButton,{}, {60,200});
    EXPECT_TRUE(saveButton->isEnabled());
}
} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc,argv);
    QApplication app(argc,argv);
    return RUN_ALL_TESTS();
}
