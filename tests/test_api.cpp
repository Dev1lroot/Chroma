// SPDX-License-Identifier: AGPL-3.0-or-later
// Headless tests for the command API (api.h) and sessions (session.h): the local socket, and a host and an editor
// talking over the loopback network in one process.
// Run with QT_QPA_PLATFORM=offscreen ./chroma_api_tests
#include "api.h"
#include "document.h"
#include "icons.h"
#include "session.h"

#include <QApplication>
#include <QBuffer>
#include <QPainter>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QThread>

#include <cmath>
#include <cstdio>
#include <functional>

static int g_failed = 0, g_passed = 0;
#define CHECK(cond)                                                                          \
    do {                                                                                     \
        if (cond)                                                                            \
            ++g_passed;                                                                      \
        else {                                                                               \
            ++g_failed;                                                                      \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
        }                                                                                    \
    } while (0)

static bool waitFor(const std::function<bool()> &cond, int ms = 5000)
{
    QElapsedTimer t;
    t.start();
    while (!cond()) {
        if (t.elapsed() > ms)
            return false;
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return true;
}

static QJsonValue call(Api &api, const char *method, const QJsonObject &p = {}, QString *err = nullptr)
{
    QString e;
    QJsonValue r = api.call(method, p, &e);
    if (err)
        *err = e;
    else if (!e.isEmpty())
        std::printf("  (%s: %s)\n", method, qPrintable(e));
    return r;
}

static Document *newDoc(int w = 64, int h = 48)
{
    auto *d = new Document(QSize(w, h), Qt::white);
    d->resetHistory("New Image", Icons::get("new"));
    return d;
}

static QColor at(Document *d, int x, int y, int layer = -1)
{
    return QColor::fromRgba(d->layers()[layer < 0 ? d->activeIndex() : layer].image.pixel(x, y));
}
static QColor seen(Document *d, int x, int y) { return QColor::fromRgba(d->composite().pixel(x, y)); }
static QJsonArray r4(int x, int y, int w, int h) { return {x, y, w, h}; }

int main(int argc, char **argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QTemporaryDir dir;
    Document::setDefaultAuthor("Me");

    {   // drawing, history, grouping, failures
        std::unique_ptr<Document> d(newDoc());
        Api api([&] { return d.get(); });
        int edits = 0;
        api.onEdited = [&](const QString &) { ++edits; };
        call(api, "draw.rect", {{"rect", r4(10, 10, 20, 10)}, {"color", "#ff0000"}});
        CHECK(at(d.get(), 15, 15) == QColor(255, 0, 0));
        CHECK(at(d.get(), 5, 5) == QColor(Qt::white));
        CHECK(edits == 1);
        CHECK(d->history().size() == 2 && d->history().last().name == "API: draw.rect");
        CHECK(call(api, "doc.info").toObject()["undo"].toString() == "API: draw.rect");
        CHECK(call(api, "history.undo").toBool());
        CHECK(at(d.get(), 15, 15) == QColor(Qt::white));
        CHECK(call(api, "history.redo").toBool());
        CHECK(at(d.get(), 15, 15) == QColor(255, 0, 0));

        // text along a path
        {
            std::unique_ptr<Document> t(newDoc(200, 200));
            Api tapi([&] { return t.get(); });
            auto dark = [&](auto inside) {
                int n = 0, out = 0;
                const QImage &img = t->layers()[0].image;
                for (int y = 0; y < 200; ++y)
                    for (int x = 0; x < 200; ++x)
                        if (qGray(img.pixel(x, y)) < 100)
                            (inside(x, y) ? n : out)++;
                return std::pair{n, out};
            };
            // round a circle: every inked pixel lies in a ring just outside the radius
            call(tapi, "draw.text", {{"text", "CHROMA CIRCLE TEXT"}, {"warp", "circle"}, {"center", QJsonArray{100, 100}},
                                     {"radius", 60}, {"size", 18}, {"color", "black"}, {"align", "center"}});
            auto ring = dark([](int x, int y) { const double r = std::hypot(x - 100.0, y - 100.0); return r > 52 && r < 84; });
            CHECK(ring.first > 300 && ring.second == 0);
            CHECK(dark([](int x, int y) { return y < 50 && x > 80 && x < 120; }).first > 20);   // centred at the top
            if (qEnvironmentVariableIsSet("CHROMA_DUMP")) t->layers()[0].image.save(qEnvironmentVariable("CHROMA_DUMP") + "/circle.png");
            // flipped: under the circle, still outside it
            call(tapi, "draw.fill", {{"color", "white"}});
            call(tapi, "draw.text", {{"text", "BOTTOM"}, {"warp", "circle"}, {"center", QJsonArray{100, 100}}, {"flip", true},
                                     {"radius", 60}, {"angle", 90}, {"size", 18}, {"color", "black"}, {"align", "center"}});
            auto under = dark([](int x, int y) { const double r = std::hypot(x - 100.0, y - 100.0); return r > 56 && r < 84 && y > 120; });
            CHECK(under.first > 100 && under.second == 0);
            if (qEnvironmentVariableIsSet("CHROMA_DUMP")) t->layers()[0].image.save(qEnvironmentVariable("CHROMA_DUMP") + "/flip.png");
            // an arc and a curve draw something; a curve needs its four points
            call(tapi, "draw.fill", {{"color", "white"}});
            call(tapi, "draw.text", {{"text", "Arched text"}, {"warp", "arc"}, {"bend", 80}, {"x", 100}, {"y", 20}, {"align", "center"},
                                     {"size", 24}, {"color", "black"}, {"underline", true}});
            call(tapi, "draw.text", {{"text", "Wavy line\nsecond"}, {"warp", "wave"}, {"bend", 60}, {"x", 10}, {"y", 80},
                                     {"size", 20}, {"color", "black"}});
            call(tapi, "draw.text", {{"text", "On a curve"}, {"warp", "curve"}, {"size", 20}, {"color", "black"},
                                     {"curve", QJsonArray{QJsonArray{10, 190}, QJsonArray{60, 120}, QJsonArray{140, 200}, QJsonArray{190, 150}}}});
            CHECK(dark([](int, int y) { return y < 75; }).first > 100);
            if (qEnvironmentVariableIsSet("CHROMA_DUMP")) t->layers()[0].image.save(qEnvironmentVariable("CHROMA_DUMP") + "/arc.png");
            QString terr;
            call(tapi, "draw.text", {{"text", "x"}, {"warp", "curve"}}, &terr);
            CHECK(terr.contains("curve"));
            call(tapi, "draw.text", {{"text", "x"}, {"warp", "spiral"}}, &terr);
            CHECK(terr.contains("warp"));
        }

        // one step for many calls
        const int steps = d->history().size();
        call(api, "op.begin", {{"name", "Two layers"}});
        CHECK(call(api, "layer.add", {{"name", "A"}}).toInt() == 1);
        call(api, "layer.add", {{"name", "B"}});
        call(api, "op.commit");
        CHECK(d->history().size() == steps + 1 && d->history().last().name == "Two layers");
        const QJsonArray layers = call(api, "layer.list").toArray();
        CHECK(layers.size() == 3 && layers[2].toObject()["name"].toString() == "B" && layers[2].toObject()["active"].toBool());
        // ... and op.cancel throws it all away
        call(api, "op.begin", {{"name", "Nothing"}});
        call(api, "layer.delete");
        call(api, "draw.fill", {{"color", "blue"}});
        call(api, "op.cancel");
        CHECK(d->layerCount() == 3 && d->history().size() == steps + 1);

        // a failed call changes nothing and leaves no step
        QString err;
        const int before = d->history().size();
        call(api, "draw.rect", {{"rect", "nonsense"}}, &err);
        CHECK(!err.isEmpty());
        call(api, "layer.set", {{"layer", 0}, {"name", "Renamed"}, {"blend", "no such mode"}}, &err);
        CHECK(err.contains("blend") && d->layers()[0].name == "Background");
        CHECK(d->history().size() == before);
        call(api, "no.such", {}, &err);
        CHECK(err.contains("unknown method"));

        // layer properties
        const QJsonObject l = call(api, "layer.set", {{"layer", 1}, {"opacity", 128}, {"blend", "multiply"}, {"visible", false}}).toObject();
        CHECK(l["blend"].toString() == "Multiply" && d->layers()[1].opacity == 128 && !d->layers()[1].visible);

        // selections clip drawing
        call(api, "layer.select", {{"layer", 0}});
        call(api, "selection.set", {{"rect", r4(40, 0, 10, 10)}});
        call(api, "draw.fill", {{"color", QJsonArray{0, 255, 0}}});
        CHECK(at(d.get(), 45, 5) == QColor(0, 255, 0) && at(d.get(), 35, 5) == QColor(Qt::white));
        call(api, "selection.set", {{"rect", r4(45, 0, 10, 10)}, {"mode", "subtract"}});
        CHECK(call(api, "selection.get").toObject()["bounds"].toArray() == r4(40, 0, 5, 10));
        call(api, "selection.clear");
        CHECK(!d->hasSelection());

        // the effects of the menus
        call(api, "effect.apply", {{"name", "Invert Colors"}});
        CHECK(at(d.get(), 45, 5) == QColor(255, 0, 255) && at(d.get(), 2, 2) == QColor(Qt::black));
        call(api, "effect.apply", {{"name", "Gaussian Blur"}, {"params", QJsonObject{{"nope", 1}}}}, &err);
        CHECK(err.contains("nope"));
        CHECK(call(api, "effect.list").toArray().size() > 20);

        // the image as a whole
        call(api, "image.resize", {{"width", 32}, {"height", 24}});
        CHECK(d->size() == QSize(32, 24) && d->layers()[2].image.size() == QSize(32, 24));
        call(api, "image.rotate", {{"angle", 90}});
        CHECK(d->size() == QSize(24, 32));
        const QJsonObject img = call(api, "image.get").toObject();
        CHECK(img["width"].toInt() == 24 && QImage::fromData(QByteArray::fromBase64(img["png"].toString().toLatin1())).size() == QSize(24, 32));

        // the history, with who made each step
        d->author = "Ann";
        call(api, "draw.line", {{"points", QJsonArray{QJsonArray{0, 0}, QJsonArray{10, 10}}}});
        d->author.clear();
        const QJsonObject hl = call(api, "history.list").toObject();
        const QJsonArray hs = hl["steps"].toArray();
        CHECK(hl["index"].toInt() == hs.size() - 1);
        CHECK(hs.last().toObject()["author"].toString() == "Ann" && hs[0].toObject()["author"].toString() == "Me");
        CHECK(call(api, "history.jump", {{"index", 1}}).toBool());
        CHECK(d->historyIndex() == 1 && d->size() == QSize(64, 48) && d->history().size() == hs.size());
        call(api, "history.jump", {{"index", 999}}, &err);
        CHECK(!err.isEmpty());

        // an image a caller sends
        QImage red(4, 4, QImage::Format_ARGB32);
        red.fill(Qt::red);
        QByteArray png;
        {
            QBuffer b(&png);
            b.open(QIODevice::WriteOnly);
            red.save(&b, "PNG");
        }
        call(api, "history.jump", {{"index", 0}});
        call(api, "layer.put", {{"image", QString::fromLatin1(png.toBase64())}, {"x", 2}, {"y", 3}});
        CHECK(at(d.get(), 2, 3) == QColor(Qt::red) && at(d.get(), 6, 3) == QColor(Qt::white));
    }

    {   // scripts: one step, exceptions undo, local-only methods refused to remote callers
        std::unique_ptr<Document> d(newDoc());
        Api api([&] { return d.get(); });
        bool touched = false;
        api.add("test.local", {"{}", "", false, [&](const QJsonObject &, QString *) { touched = true; return QJsonValue(true); }, true});
        const QJsonObject r = call(api, "script.eval", {{"code", R"(
            chroma.layer.add({name: "Dots"});
            for (var i = 0; i < 3; i++) chroma.draw.ellipse({rect: [i * 20, 0, 10, 10], color: "#0000ff"});
            log("layers", chroma.doc.info().layers);
            chroma.layer.list().length * 10;
        )"}}).toObject();
        CHECK(r["value"].toInt() == 20);
        CHECK(r["log"].toArray().size() == 1 && r["log"].toArray()[0].toString() == "layers 2");
        CHECK(d->history().size() == 2 && seen(d.get(), 45, 5) == QColor(0, 0, 255));
        QString err;
        call(api, "script.eval", {{"code", "chroma.image.flatten(); throw new Error('stop');"}}, &err);
        CHECK(err.contains("stop"));
        CHECK(d->layerCount() == 2 && d->history().size() == 2);   // (the flatten went with the exception)
        {
            Api::RemoteScope remote(api);
            call(api, "test.local", {}, &err);
            CHECK(err.contains("remote"));
            call(api, "script.eval", {{"code", "chroma.test.local()"}}, &err);
            CHECK(err.contains("remote"));
        }
        CHECK(!touched);
        call(api, "test.local", {}, &err);
        CHECK(err.isEmpty() && touched);
    }

    {   // the image on the wire, and what is turned away
        std::unique_ptr<Document> d(newDoc(40, 30));
        Api api([&] { return d.get(); });
        call(api, "layer.add", {{"name", "Top"}});
        call(api, "layer.set", {{"opacity", 77}, {"blend", "Screen"}, {"alphaMask", true}});
        call(api, "draw.ellipse", {{"rect", r4(5, 5, 20, 10)}, {"color", "#336699"}});
        call(api, "selection.set", {{"ellipse", r4(2, 2, 30, 20)}});
        QHash<qint64, QByteArray> packCache;
        const QByteArray bytes = Session::packState(d->captureState(), &packCache);
        DocState s;
        QString err;
        CHECK(Session::unpackState(bytes, s, &err));
        CHECK(s.size == QSize(40, 30) && s.layers.size() == 2 && s.active == 1);
        CHECK(s.layers[1].name == "Top" && s.layers[1].opacity == 77 && s.layers[1].blend == BlendMode::Screen && s.layers[1].alphaMask);
        CHECK(s.layers[1].image == d->layers()[1].image);
        CHECK(s.hasSelection && s.selection.boundingRect() == d->selection().boundingRect());
        CHECK(Session::packState(d->captureState(), &packCache) == bytes);   // (unchanged layers: from the cache)
        QByteArray bad = bytes;
        bad[22] = char(0x7f);   // (the selection's element count, now far too large)
        CHECK(!Session::unpackState(bad, s, &err));
        CHECK(!Session::unpackState(bytes.left(bytes.size() / 2), s, &err));
        CHECK(!Session::unpackState("not an image", s, &err));
    }

    {   // the local socket
        std::unique_ptr<Document> d(newDoc());
        Api api([&] { return d.get(); });
        Session s(api);
        s.watch(d.get());
        QString err;
        CHECK(s.startLocalApi(&err, dir.filePath("api.sock")));
        QLocalSocket c;
        c.connectToServer(s.localApiPath());
        CHECK(c.waitForConnected(2000));
        c.write("{\"name\":\"Claude\"}\n{\"id\":1,\"subscribe\":true}\n"
                "{\"id\":7,\"method\":\"draw.rect\",\"params\":{\"rect\":[0,0,5,5],\"color\":\"red\"}}\n");
        QByteArray got;
        const bool three = waitFor([&] { got += c.readAll(); return got.count('\n') >= 3; });   // subscribe ack, answer, event
        if (!three)
            std::printf("  got: %s\n", got.constData());
        CHECK(three);
        bool answered = false;
        for (const QByteArray &l : got.trimmed().split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(l).object();
            if (o["id"].toInt() == 7)
                answered = o["result"].toBool();
        }
        CHECK(answered);
        CHECK(at(d.get(), 2, 2) == QColor(Qt::red));
        CHECK(d->history().last().author == "Claude");   // (a local client says who it is)
        // while a tool is busy (a stroke in progress), calls wait
        bool busy = true;
        s.busy = [&] { return busy; };
        c.write("{\"id\":8,\"method\":\"draw.fill\",\"params\":{\"color\":\"blue\"}}\n");
        got.clear();
        waitFor([&] { got += c.readAll(); return !got.isEmpty(); }, 300);
        CHECK(got.isEmpty() && at(d.get(), 20, 20) == QColor(Qt::white));
        busy = false;
        CHECK(waitFor([&] { got += c.readAll(); return got.contains("\"id\":8"); }));
        CHECK(at(d.get(), 20, 20) == QColor(Qt::blue));
    }

    {   // a LAN session: host and editor, both ways; a wrong password
        std::unique_ptr<Document> hd(newDoc());
        Document *gd = nullptr;
        Api ha([&] { return hd.get(); }), ga([&] { return gd; });
        Session host(ha), guest(ga);
        QObject::connect(&guest, &Session::joinedDocument, [&](Document *d) { gd = d; });
        QString err;
        CHECK(host.host(hd.get(), 0, "secret", "Host", &err));
        const quint16 port = host.port();
        CHECK(port != 0);
        call(ha, "draw.rect", {{"rect", r4(0, 0, 10, 10)}, {"color", "red"}});   // (there before the guest)

        guest.join("127.0.0.1", port, "secret", "Ann");
        CHECK(waitFor([&] { return guest.mode() == Session::Joined && gd; }));
        CHECK(gd && at(gd, 5, 5) == QColor(Qt::red) && gd->displayName().contains("Host"));
        CHECK(host.peers().size() == 1 && host.peers()[0].name == "Ann");
        if (!gd) {
            std::printf("%d passed, %d failed\n", g_passed, g_failed);
            return 1;
        }

        // host -> guest
        call(ha, "layer.add", {{"name", "Host's"}});
        CHECK(waitFor([&] { return gd->layerCount() == 2; }));
        // guest -> host (an edit of the guest's copy, as its tools make)
        {
            QPainter p(&gd->layer(0).image);
            p.fillRect(QRect(30, 30, 10, 10), Qt::green);
        }
        gd->pushHistory("Rectangle", Icons::get("rectangle"));
        CHECK(waitFor([&] { return at(hd.get(), 35, 35, 0) == QColor(Qt::green); }));
        CHECK(hd->history().last().name == "Rectangle" && hd->history().last().author == "Ann");
        CHECK(hd->history().last().icon.name() == "rectangle");
        CHECK(hd->activeIndex() == 1);   // (the host keeps working on its own layer)
        // the guest sees the host's history, each step with who made it
        CHECK(waitFor([&] { return !guest.history().empty() && guest.history().back().author == "Ann"; }));
        CHECK(int(guest.history().size()) == hd->history().size() && guest.historyIndex() == hd->historyIndex());
        CHECK(guest.history()[1].author == "Host" && guest.history()[1].name == "API: draw.rect");
        CHECK(waitFor([&] { return guest.revision() == host.revision(); }));
        CHECK(at(gd, 35, 35, 0) == QColor(Qt::green));
        // the guest's Undo is done by the host
        guest.requestHistory(false);
        CHECK(waitFor([&] { return at(hd.get(), 35, 35, 0) == QColor(Qt::white) && at(gd, 35, 35, 0) == QColor(Qt::white); }));
        // the guest jumps the shared history, and back
        const int all = hd->history().size();
        guest.requestHistoryJump(0);
        CHECK(waitFor([&] { return hd->historyIndex() == 0 && at(gd, 5, 5) == QColor(Qt::white) && guest.historyIndex() == 0; }));
        CHECK(int(guest.history().size()) == all);   // (undone steps stay listed)
        guest.requestHistoryJump(all - 2);
        CHECK(waitFor([&] { return hd->historyIndex() == all - 2 && gd->layerCount() == 2 && guest.historyIndex() == all - 2; }));

        // a guest's change made on a stale image is turned down, and it gets the shared one
        int rejected = 0;
        QObject::connect(&guest, &Session::message, [&](const QString &m) { rejected += m.contains("not taken"); });
        call(ha, "draw.rect", {{"rect", r4(50, 0, 5, 5)}, {"color", "blue"}});   // the host moves first ...
        {
            QPainter p(&gd->layer(0).image);   // ... while the guest, not knowing yet, paints
            p.fillRect(QRect(0, 40, 5, 5), Qt::magenta);
        }
        gd->pushHistory("Stale", Icons::get("brush"));
        CHECK(waitFor([&] { return rejected == 1; }));
        CHECK(waitFor([&] { return at(gd, 52, 2) == QColor(Qt::blue) && at(gd, 2, 42, 0) == QColor(Qt::white); }));
        CHECK(at(hd.get(), 2, 42, 0) == QColor(Qt::white) && hd->history().last().name == "API: draw.rect");

        // presence and chat
        QString heard;
        QObject::connect(&host, &Session::chat, [&](const QString &from, const QString &text) { heard = from + ": " + text; });
        guest.sendChat("hi");
        CHECK(waitFor([&] { return heard == "Ann: hi"; }));
        guest.sendPresence({{"active", true}, {"cursor", QJsonArray{1, 2}}});
        CHECK(waitFor([&] { return !host.peers().empty() && host.peers()[0].presence.contains("cursor"); }));
        host.sendPresence({{"active", true}, {"view", r4(0, 0, 10, 10)}});
        CHECK(waitFor([&] {
            for (const auto &p : guest.peers())
                if (p.id == 0 && p.presence.contains("view"))
                    return true;
            return false;
        }));

        // wrong password
        Document *xd = nullptr;
        Api xa([&] { return xd; });
        Session intruder(xa);
        QObject::connect(&intruder, &Session::joinedDocument, [&](Document *d) { xd = d; });
        QString said;
        QObject::connect(&intruder, &Session::message, [&](const QString &m) { said += m; });
        intruder.join("127.0.0.1", port, "guess", "Mallory");
        CHECK(waitFor([&] { return said.contains("wrong password"); }));
        CHECK(intruder.mode() != Session::Joined && !xd);
        CHECK(host.peers().size() == 1);

        // an API client over the network: methods yes (on the shared image), local-only ones no
        bool touched = false;
        ha.add("test.local", {"{}", "", false, [&](const QJsonObject &, QString *) { touched = true; return QJsonValue(true); }, true});
        QTcpSocket client;
        client.connectToHost("127.0.0.1", port);
        CHECK(client.waitForConnected(2000));
        QByteArray buf;
        CHECK(waitFor([&] { buf += client.readAll(); return buf.contains('\n'); }));
        const QJsonObject hello = QJsonDocument::fromJson(buf.left(buf.indexOf('\n'))).object();
        CHECK(hello["hello"].toString() == "chroma");
        buf.clear();
        const QByteArray code = Session::authCode("secret", QByteArray::fromBase64(hello["nonce"].toString().toLatin1()));
        client.write(QJsonDocument(QJsonObject{{"auth", QString::fromLatin1(code)}, {"name", "bot"}, {"role", "api"}}).toJson(QJsonDocument::Compact) + "\n");
        client.write("{\"id\":1,\"method\":\"doc.info\"}\n{\"id\":2,\"method\":\"test.local\"}\n"
                     "{\"id\":3,\"method\":\"draw.rect\",\"params\":{\"rect\":[60,40,4,4],\"color\":\"black\"}}\n");
        CHECK(waitFor([&] { buf += client.readAll(); return buf.count('\n') >= 4; }));
        bool info = false, refused = false, drew = false;
        for (const QByteArray &l : buf.trimmed().split('\n')) {
            const QJsonObject o = QJsonDocument::fromJson(l).object();
            if (o["id"].toInt() == 1)
                info = o["result"].toObject()["width"].toInt() == 64;
            if (o["id"].toInt() == 2)
                refused = o["error"].toString().contains("remote");
            if (o["id"].toInt() == 3)
                drew = o["result"].toBool();
        }
        CHECK(info && refused && drew && !touched);
        CHECK(hd->history().last().author == "bot");
        CHECK(waitFor([&] { return at(gd, 61, 41) == QColor(Qt::black); }));   // (and the editor gets it)

        host.leave();
        CHECK(waitFor([&] { return guest.mode() == Session::Off; }));
        CHECK(!guest.document() && gd->layerCount() == 2);   // (the copy stays the guest's)
    }

    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
