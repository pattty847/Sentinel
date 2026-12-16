#include "Board.hpp"
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonDocument>
#include <QFile>
#include <QSaveFile>
#include <algorithm>
#include <cmath>

namespace sketch {
namespace {
QJsonArray pair(QPointF p) { return {p.x(),p.y()}; }
QJsonObject encode(const Mark& m) {
    QJsonArray forms,ink;
    const auto& s=*m.source;
    for (auto f : s.options) forms.append(int(f));
    for (auto p : s.ink) ink.append(pair(p));
    return {{"form",int(m.form)},{"options",forms},{"ink",ink},{"color",m.color},
            {"box",QJsonArray{pair(s.box.a),pair(s.box.z)}},{"fib",QJsonArray{pair(s.fib.a),pair(s.fib.z)}},
            {"anchors",QJsonArray{pair(m.a),pair(m.z),pair(m.c)}},{"link",int(m.link)},
            {"minutes",m.interval},{"text",m.text},{"locked",m.locked},{"hidden",m.hidden},
            {"heavy",m.heavy},{"dash",m.dashed},{"grid",m.snapped}};
}

bool point(const QJsonValue& v,QPointF& p) {
    const auto a=v.toArray();
    if (a.size()!=2 || !a[0].isDouble() || !a[1].isDouble()) return false;
    p={a[0].toDouble(),a[1].toDouble()};
    return std::abs(p.x()-market::origin)<365.*86400000 && std::abs(p.y())<1e7;
}

bool decode(const QJsonObject& o,Mark& m) {
    const auto color=o["color"].toInt(-1), link=o["link"].toInt(-1), form=o["form"].toInt(-1);
    const auto interval=o["minutes"].toInt(-1);
    if (color<0 || color>=6 || link<0 || link>int(Link::Val) || interval<1 || interval>60) return false;
    auto s=std::make_shared<Source>();
    for (const auto v : o["options"].toArray()) {
        const auto n=v.toInt(-1);
        if (n<0 || n>int(Form::Note)) return false;
        s->options.push_back(Form(n));
    }
    if (s->options.size()>6 || std::find(s->options.begin(),s->options.end(),Form(form))==s->options.end()) return false;
    for (const auto v : o["ink"].toArray()) {
        QPointF p;
        if (!point(v,p)) return false;
        s->ink << p;
    }
    if (s->ink.isEmpty()) return false;
    s->line={s->ink.front(),s->ink.back()};
    const auto box=o["box"].toArray(), fib=o["fib"].toArray(), anchors=o["anchors"].toArray();
    if (!point(box.at(0),s->box.a) || !point(box.at(1),s->box.z) || !point(fib.at(0),s->fib.a) ||
        !point(fib.at(1),s->fib.z) || !point(anchors.at(0),m.a) || !point(anchors.at(1),m.z) ||
        !point(anchors.at(2),m.c)) return false;
    m.source=s; m.form=Form(form); m.color=color; m.link=Link(link); m.interval=interval;
    m.text=o["text"].toString(); m.locked=o["locked"].toBool(); m.hidden=o["hidden"].toBool();
    m.heavy=o["heavy"].toBool(); m.dashed=o["dash"].toBool(); m.snapped=o["grid"].toBool();
    return true;
}
} // namespace

void Board::openArchive(QString file) {
    file_=std::move(file);
    saveTimer_.setSingleShot(true);
    connect(&saveTimer_,&QTimer::timeout,this,&Board::flush);
    QFile input(file_);
    if (!input.exists()) return;
    Sheet::Marks restored;
    auto invalid=[&]{
        file_.clear();
        status="Unable to read drawings · saving disabled";
        update();
    };
    if (!input.open(QIODevice::ReadOnly)) return invalid();
    const auto root=QJsonDocument::fromJson(input.readAll()).object();
    if (root["version"].toInt()!=1 || !root["drawings"].isArray()) return invalid();
    for (auto data : root["drawings"].toArray()) {
        Mark m{};
        if (!decode(data.toObject(),m)) return invalid();
        restored.push_back(std::move(m));
    }
    sheet_.restore(std::move(restored));
    saved_=sheet_.revision();
    sync();
}

void Board::flush() {
    if (file_.isEmpty() || saved_==sheet_.revision()) return;
    QJsonArray drawings;
    for (auto& m : sheet_.marks()) drawings.append(encode(m));
    const auto bytes=QJsonDocument(QJsonObject{{"version",1},{"drawings",drawings}}).toJson(QJsonDocument::Compact);
    QSaveFile file(file_);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes)!=bytes.size() || !file.commit()) {
        status="Drawings could not be saved";
    } else {
        status.clear();
        saved_=sheet_.revision();
    }
    update();
}
} // namespace sketch
