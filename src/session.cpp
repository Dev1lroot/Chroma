// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - sessions (see session.h).
#include "session.h"

#include "api.h"
#include "icons.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDir>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <optional>

namespace {
constexpr qint64 kMaxLine = 512ll << 20;   // a line (a whole image, base64) longer than this ends the connection
constexpr int kProtocol = 1;
constexpr quint32 kMagic = 0x43485253;     // "CHRS"
constexpr int kMaxSide = 16384;
constexpr int kMaxLayers = 1000;
}

struct Session::Conn {
    QIODevice *dev = nullptr;
    bool tcp = false;
    bool authed = false;
    bool subscribed = false;
    int peer = 0;
    QString name, role;
    QByteArray nonce, buf;
    QJsonObject presence;
};

Session::Session(Api &api, QObject *parent) : QObject(parent), m_api(api)
{
    m_flush = new QTimer(this);
    m_flush->setSingleShot(true);
    m_flush->setInterval(0);
    connect(m_flush, &QTimer::timeout, this, &Session::flushNow);
    m_retry = new QTimer(this);
    m_retry->setInterval(50);
    connect(m_retry, &QTimer::timeout, this, &Session::retryAll);
}

Session::~Session()
{
    leave();
    stopLocalApi();
}

QByteArray Session::authCode(const QString &password, const QByteArray &nonce)
{
    return QMessageAuthenticationCode::hash(nonce, password.toUtf8(), QCryptographicHash::Sha256).toHex();
}

// ---- the state on the wire ----------------------------------------------------------------------------------------

QByteArray Session::packState(const DocState &s, QHash<qint64, QByteArray> *cache)
{
    QByteArray out;
    QDataStream ds(&out, QIODevice::WriteOnly);
    ds.setVersion(QDataStream::Qt_6_0);
    ds << kMagic << quint16(1) << qint32(s.size.width()) << qint32(s.size.height()) << qint32(s.active);
    // the selection, element by element (a path read back from a peer is checked as it is rebuilt)
    const QPainterPath sel = s.hasSelection ? s.selection : QPainterPath();
    ds << qint32(sel.fillRule()) << qint32(sel.elementCount());
    for (int i = 0; i < sel.elementCount(); ++i) {
        const QPainterPath::Element e = sel.elementAt(i);
        ds << qint8(e.type) << e.x << e.y;
    }
    ds << qint32(s.layers.size());
    QHash<qint64, QByteArray> used;
    for (const Layer &l : s.layers) {
        ds << l.name << l.visible << qint32(l.opacity) << qint32(l.blend) << l.alphaMask;
        const qint64 key = l.image.cacheKey();
        QByteArray png = cache ? cache->value(key) : QByteArray();
        if (png.isEmpty()) {
            QBuffer buf(&png);
            buf.open(QIODevice::WriteOnly);
            QImageWriter w(&buf, "png");
            w.setCompression(1);   // (fast: it goes out after every change)
            w.write(l.image);
        }
        used.insert(key, png);
        ds << png;
    }
    if (cache)
        *cache = used;   // (only the layers of this state: the others are gone)
    return out;
}

bool Session::unpackState(const QByteArray &bytes, DocState &out, QString *error, QHash<QByteArray, QImage> *cache)
{
    QString dummy;
    if (!error)
        error = &dummy;
    QDataStream ds(bytes);
    ds.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0;
    quint16 version = 0;
    qint32 w = 0, h = 0, active = 0, rule = 0, elements = 0;
    ds >> magic >> version >> w >> h >> active >> rule >> elements;
    if (ds.status() != QDataStream::Ok || magic != kMagic || version != 1)
        return *error = "not a Chroma session image", false;
    if (w < 1 || h < 1 || w > kMaxSide || h > kMaxSide)
        return *error = "image size out of range", false;
    // each element takes 17 bytes: a count larger than what is left is a lie
    if (elements < 0 || qint64(elements) * 17 > bytes.size())
        return *error = "bad selection", false;
    QPainterPath sel;
    sel.setFillRule(rule == Qt::WindingFill ? Qt::WindingFill : Qt::OddEvenFill);
    for (int i = 0; i < elements; ++i) {
        qint8 type = 0;
        double x = 0, y = 0;
        ds >> type >> x >> y;
        if (ds.status() != QDataStream::Ok || !std::isfinite(x) || !std::isfinite(y))
            return *error = "bad selection", false;
        if (type == QPainterPath::MoveToElement) {
            sel.moveTo(x, y);
        } else if (type == QPainterPath::LineToElement) {
            sel.lineTo(x, y);
        } else if (type == QPainterPath::CurveToElement && i + 2 < elements) {
            qint8 t1 = 0, t2 = 0;
            double x1, y1, x2, y2;
            ds >> t1 >> x1 >> y1 >> t2 >> x2 >> y2;
            i += 2;
            if (ds.status() != QDataStream::Ok || t1 != QPainterPath::CurveToDataElement || t2 != QPainterPath::CurveToDataElement)
                return *error = "bad selection", false;
            sel.cubicTo(x, y, x1, y1, x2, y2);
        } else {
            return *error = "bad selection", false;
        }
    }
    qint32 count = 0;
    ds >> count;
    if (ds.status() != QDataStream::Ok || count < 1 || count > kMaxLayers)
        return *error = "bad layer count", false;
    DocState s;
    s.size = QSize(w, h);
    s.active = std::clamp(int(active), 0, int(count) - 1);
    s.selection = sel;
    s.hasSelection = !sel.isEmpty();
    QHash<QByteArray, QImage> used;
    for (int i = 0; i < count; ++i) {
        Layer l;
        qint32 opacity = 255, blend = 0;
        QByteArray png;
        ds >> l.name >> l.visible >> opacity >> blend >> l.alphaMask >> png;
        if (ds.status() != QDataStream::Ok)
            return *error = "truncated image", false;
        l.name = l.name.left(200);
        l.opacity = std::clamp(int(opacity), 0, 255);
        l.blend = blend >= 0 && blend < int(BlendMode::Count) ? BlendMode(blend) : BlendMode::Normal;
        const QByteArray key = QCryptographicHash::hash(png, QCryptographicHash::Sha1);
        if (cache && cache->contains(key)) {
            l.image = cache->value(key);
        } else {
            QBuffer buf(&png);
            buf.open(QIODevice::ReadOnly);
            QImageReader r(&buf, "png");
            if (r.size() != s.size)
                return *error = "a layer of the wrong size", false;
            l.image = r.read().convertToFormat(QImage::Format_ARGB32_Premultiplied);
            if (l.image.size() != s.size)
                return *error = "a layer that would not read", false;
        }
        used.insert(key, l.image);
        s.layers.append(l);
    }
    if (cache)
        *cache = used;
    out = s;
    return true;
}

QByteArray Session::pack() { return m_doc ? packState(m_doc->captureState(), &m_packCache).toBase64() : QByteArray(); }

// ---- local API ----------------------------------------------------------------------------------------------------

bool Session::startLocalApi(QString *error, const QString &pathIn)
{
    if (m_local)
        return true;
    QString path = pathIn;
    if (path.isEmpty()) {
        QString dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
        if (dir.isEmpty())
            dir = QDir::tempPath();
        path = QDir(dir).filePath("chroma-api.sock");
        QLocalSocket probe;
        probe.connectToServer(path);
        if (probe.waitForConnected(200)) {   // another Chroma answers there
            probe.disconnectFromServer();
            path = QDir(dir).filePath(QStringLiteral("chroma-api-%1.sock").arg(QCoreApplication::applicationPid()));
        }
    }
    QLocalServer::removeServer(path);   // (a socket file left by a Chroma that crashed)
    auto srv = std::make_unique<QLocalServer>();
    srv->setSocketOptions(QLocalServer::UserAccessOption);
    if (!srv->listen(path)) {
        if (error)
            *error = srv->errorString();
        return false;
    }
    connect(srv.get(), &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *s = m_local->nextPendingConnection())
            attach(s, false);
    });
    m_local = std::move(srv);
    m_localPath = path;
    return true;
}

void Session::stopLocalApi()
{
    if (!m_local)
        return;
    std::vector<Conn *> drops;
    for (auto &[dev, c] : m_conns)
        if (!c->tcp)
            drops.push_back(c.get());
    for (Conn *c : drops)
        drop(c);
    m_local->close();
    m_local.reset();
    m_localPath.clear();
}

bool Session::localApiRunning() const { return m_local && m_local->isListening(); }

void Session::watch(Document *doc)
{
    if (m_watched == doc)
        return;
    if (m_watched)
        disconnect(m_watched, &Document::edited, this, &Session::notifySubscribers);
    m_watched = doc;
    if (doc)
        connect(doc, &Document::edited, this, &Session::notifySubscribers);
}

// ---- connections ----------------------------------------------------------------------------------------------------

void Session::attach(QIODevice *dev, bool tcp)
{
    auto c = std::make_unique<Conn>();
    c->dev = dev;
    c->tcp = tcp;
    c->authed = !tcp;   // (the local socket: only this user can open it)
    Conn *cp = c.get();
    m_conns[dev] = std::move(c);
    connect(dev, &QIODevice::readyRead, this, [this, dev] {
        auto it = m_conns.find(dev);
        if (it == m_conns.end())
            return;
        it->second->buf += dev->readAll();
        process(dev);
    });
    auto gone = [this, dev] {
        auto it = m_conns.find(dev);
        if (it != m_conns.end())
            drop(it->second.get());
    };
    if (auto *s = qobject_cast<QTcpSocket *>(dev))
        connect(s, &QTcpSocket::disconnected, this, gone);
    if (auto *s = qobject_cast<QLocalSocket *>(dev))
        connect(s, &QLocalSocket::disconnected, this, gone);
    if (tcp && dev != m_upstream) {   // a peer joining our session: say hello, ask for the password
        cp->nonce.resize(24);
        QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(cp->nonce.data()), 6);
        send(dev, {{"hello", "chroma"},
                   {"protocol", kProtocol},
                   {"nonce", QString::fromLatin1(cp->nonce.toBase64())},
                   {"session", m_myName},
                   {"image", m_doc ? m_doc->displayName() : QString()}});
    }
}

// Handles the whole lines that came in, unless a tool is busy (then they wait: retryAll comes back to them).
void Session::process(QIODevice *dev)
{
    for (;;) {
        auto it = m_conns.find(dev);
        if (it == m_conns.end())
            return;   // (dropped while handling a line)
        Conn &c = *it->second;
        const qsizetype nl = c.buf.indexOf('\n');
        if (nl < 0) {
            if (c.buf.size() > kMaxLine)
                drop(&c);
            return;
        }
        if (busy && busy()) {
            m_retry->start();
            return;
        }
        const QByteArray line = c.buf.left(nl);
        c.buf.remove(0, nl + 1);
        onLine(c, line);
    }
}

void Session::retryAll()
{
    if (busy && busy())
        return;
    m_retry->stop();
    std::vector<QIODevice *> devs;
    for (auto &[d, c] : m_conns)
        devs.push_back(d);
    for (QIODevice *d : devs)
        process(d);
    tryPending();
}

void Session::drop(Conn *c)
{
    QIODevice *dev = c->dev;
    const bool wasPeer = c->tcp && c->authed && dev != m_upstream;
    const QString name = c->name;
    auto it = m_conns.find(dev);
    if (it == m_conns.end())
        return;
    auto keep = std::move(it->second);
    m_conns.erase(it);
    dev->disconnect(this);
    if (auto *s = qobject_cast<QTcpSocket *>(dev))
        s->abort();
    if (auto *s = qobject_cast<QLocalSocket *>(dev))
        s->abort();
    dev->deleteLater();
    if (dev == m_upstream) {   // lost the host
        m_upstream = nullptr;
        m_remotePeers.clear();
        m_sharedHistory.clear();
        m_sharedIndex = 0;
        const bool was = m_mode != Off;
        m_mode = Off;
        m_pendingCommits = 0;
        m_queuedState = {};
        if (m_doc && m_doc->author == m_myName)
            m_doc->author.clear();
        setDocument(nullptr);
        if (was) {
            emit message(tr("Left the session"));
            emit modeChanged();
            emit peersChanged();
            emit historyChanged();
        }
        return;
    }
    if (wasPeer) {
        emit message(tr("%1 left the session").arg(name));
        const QJsonObject ev{{"event", "peers"}, {"peers", peerList(0)}};
        for (auto &[d, o] : m_conns)
            if (o->tcp && o->authed)
                send(d, ev);
        emit peersChanged();
    }
}

void Session::send(QIODevice *dev, const QJsonObject &o)
{
    if (!dev || !dev->isOpen())
        return;
    QByteArray b = QJsonDocument(o).toJson(QJsonDocument::Compact);
    b.append('\n');
    dev->write(b);
}

void Session::onLine(Conn &c, const QByteArray &line)
{
    if (line.trimmed().isEmpty())
        return;
    QJsonParseError pe;
    const QJsonDocument jd = QJsonDocument::fromJson(line, &pe);
    if (!jd.isObject()) {
        send(c.dev, {{"error", "not a JSON object: " + pe.errorString()}});
        return;
    }
    if (c.dev == m_upstream)
        guestLine(jd.object());
    else
        hostLine(c, jd.object());
}

// The shared image: its edits go out (hosting) or up to the host (joined).
void Session::setDocument(Document *doc)
{
    if (m_doc == doc)
        return;
    if (m_doc)
        disconnect(m_doc, nullptr, this, nullptr);
    m_doc = doc;
    if (doc) {
        connect(doc, &Document::edited, this, &Session::afterEdit);
        connect(doc, &QObject::destroyed, this, [this] {
            if (m_mode != Off)
                leave();
        });
    }
}

// ---- hosting ------------------------------------------------------------------------------------------------------

bool Session::host(Document *doc, quint16 port, const QString &password, const QString &name, QString *error)
{
    if (m_mode != Off)
        leave();
    if (!doc) {
        if (error)
            *error = tr("no image to share");
        return false;
    }
    if (password.isEmpty()) {
        if (error)
            *error = tr("a session needs a password");
        return false;
    }
    auto srv = std::make_unique<QTcpServer>();
    if (!srv->listen(QHostAddress::Any, port)) {
        if (error)
            *error = srv->errorString();
        return false;
    }
    connect(srv.get(), &QTcpServer::newConnection, this, [this] {
        while (QTcpSocket *s = m_tcp->nextPendingConnection()) {
            s->setParent(nullptr);
            attach(s, true);
        }
    });
    m_tcp = std::move(srv);
    m_password = password;
    m_myName = name.isEmpty() ? tr("Host") : name;
    m_rev = 0;
    setDocument(doc);
    doc->author = m_myName;   // (the host's own steps carry its name)
    m_mode = Hosting;
    emit message(tr("Hosting \"%1\" on port %2").arg(doc->displayName()).arg(m_tcp->serverPort()));
    emit modeChanged();
    emit historyChanged();
    return true;
}

quint16 Session::port() const { return m_tcp ? m_tcp->serverPort() : 0; }

QJsonArray Session::peerList(int except) const
{
    QJsonArray a;
    if (m_mode == Hosting)
        a.append(QJsonObject{{"id", 0}, {"name", m_myName}, {"role", "host"}});
    for (const auto &[d, c] : m_conns)
        if (c->tcp && c->authed && c->peer != except && d != m_upstream)
            a.append(QJsonObject{{"id", c->peer}, {"name", c->name}, {"role", c->role}});
    return a;
}

std::vector<Session::Peer> Session::peers() const
{
    std::vector<Peer> out;
    if (m_mode == Hosting) {
        for (const auto &[d, c] : m_conns)
            if (c->tcp && c->authed)
                out.push_back({c->peer, c->name, c->role, c->presence});
    } else {
        for (const auto &[id, p] : m_remotePeers)
            out.push_back(p);
    }
    return out;
}

QJsonObject Session::stateEvent(const QString &what, int by)
{
    return {{"event", "state"}, {"rev", qint64(m_rev)}, {"by", by}, {"what", what}, {"data", QString::fromLatin1(pack())},
            {"history", historyJson()}};
}

void Session::hostLine(Conn &c, const QJsonObject &o)
{
    if (c.tcp && !c.authed) {
        const QByteArray want = authCode(m_password, c.nonce), got = o["auth"].toString().toLatin1();
        // (constant time: how much of a guess was right must not show in how long the answer takes)
        bool ok = m_mode == Hosting && !c.nonce.isEmpty() && got.size() == want.size();
        unsigned diff = 0;
        for (qsizetype i = 0; ok && i < want.size(); ++i)
            diff |= unsigned(want[i] ^ got[i]);
        ok = ok && diff == 0;
        if (!ok) {
            send(c.dev, {{"error", "wrong password"}});
            QIODevice *dev = c.dev;
            QTimer::singleShot(1000, this, [this, dev] {   // (slows down guessing)
                auto it = m_conns.find(dev);
                if (it != m_conns.end())
                    drop(it->second.get());
            });
            c.nonce.clear();   // (no second try on this connection)
            return;
        }
        c.authed = true;
        c.peer = m_nextPeer++;
        c.name = o["name"].toString().left(64);
        if (c.name.isEmpty())
            c.name = tr("Guest %1").arg(c.peer);
        c.role = o["role"].toString() == "api" ? "api" : "editor";
        send(c.dev, {{"welcome", true}, {"you", c.peer}, {"rev", qint64(m_rev)}, {"peers", peerList(c.peer)}});
        if (c.role == "editor")
            send(c.dev, stateEvent("join", 0));
        const QJsonObject ev{{"event", "peers"}, {"peers", peerList(0)}};
        for (auto &[d, other] : m_conns)
            if (other.get() != &c && other->tcp && other->authed)
                send(d, ev);
        emit message(tr("%1 joined the session (%2)").arg(c.name, c.role));
        emit peersChanged();
        return;
    }
    if (!c.tcp && o.contains("name") && !o.contains("method")) {   // (a local client says who it is)
        c.name = o["name"].toString().left(64);
        if (o.contains("id"))
            send(c.dev, {{"id", o["id"]}, {"result", true}});
        return;
    }
    if (o.contains("subscribe")) {
        c.subscribed = o["subscribe"].toBool(true);
        if (o.contains("id"))
            send(c.dev, {{"id", o["id"]}, {"result", true}});
        return;
    }
    if (o.contains("method")) {
        std::optional<Api::RemoteScope> remote;
        std::optional<Api::DocScope> shared;
        if (c.tcp) {   // (a peer: on the shared image, and nothing of the host's files)
            remote.emplace(m_api);
            shared.emplace(m_api, m_doc);
        }
        Document *target = m_api.doc();
        const QString was = target ? target->author : QString();
        if (target)   // (the steps this request makes are theirs)
            target->author = c.name.isEmpty() ? QStringLiteral("API") : c.name;
        if (c.tcp)
            m_flushBy = c.peer;
        const QJsonObject answer = m_api.handle(o);
        if (target)
            target->author = was;
        send(c.dev, answer);
        if (!m_flush->isActive())
            m_flushBy = 0;   // (it changed nothing: what comes next is not theirs)
        return;
    }
    if (o.contains("commit") && c.tcp && c.role == "editor") {
        m_queuedCommits.emplace_back(c.peer, o["commit"].toObject());
        tryPending();
        return;
    }
    if (o.contains("presence") && c.tcp) {
        c.presence = o["presence"].toObject();
        const QJsonObject ev{{"event", "presence"}, {"peer", c.peer}, {"name", c.name}, {"data", c.presence}};
        for (auto &[d, other] : m_conns)
            if (other.get() != &c && other->tcp && other->authed && other->role == "editor")
                send(d, ev);
        emit presenceChanged(c.peer);
        return;
    }
    if (o.contains("chat") && c.tcp) {
        const QString text = o["chat"].toString().left(2000);
        const QJsonObject ev{{"event", "chat"}, {"from", c.name}, {"text", text}};
        for (auto &[d, other] : m_conns)
            if (other.get() != &c && other->tcp && other->authed)
                send(d, ev);
        emit chat(c.name, text);
        return;
    }
    send(c.dev, {{"error", "expected a request {id, method, params}"}});
}

// What comes in while the tool in hand is in the middle of something waits; then the tool finishes (or drops) its
// work, and if that made a step, the step goes out first (an editor's change built on the old image is turned down).
void Session::tryPending()
{
    if (m_queuedState.isEmpty() && m_queuedCommits.empty())
        return;
    if (busy && busy()) {
        m_retry->start();
        return;
    }
    if (m_mode == Joined && !m_queuedState.isEmpty()) {
        if (m_doc && beforeReplace)
            beforeReplace(m_doc);
        if (m_flush->isActive()) {
            m_flush->stop();
            flushNow();
        }
        if (m_pendingCommits > 0)
            return;   // (the host's answer to ours comes first: a turned-down change brings the latest image)
        const QJsonObject o = m_queuedState;
        m_queuedState = {};
        applyState(o);
    }
    if (m_mode != Hosting) {
        m_queuedCommits.clear();
        return;
    }
    auto commits = std::move(m_queuedCommits);
    m_queuedCommits.clear();
    for (auto &[peer, cm] : commits) {
        Conn *c = nullptr;
        for (auto &[d, o] : m_conns)
            if (o->peer == peer && o->tcp && o->authed)
                c = o.get();
        if (!c || !m_doc)
            continue;
        if (beforeReplace)
            beforeReplace(m_doc);
        if (m_flush->isActive()) {
            m_flush->stop();
            flushNow();
        }
        const QString what = cm["what"].toString(tr("Edit")).left(120);
        if (quint64(cm["base"].toInteger(-1)) != m_rev) {
            send(c->dev, {{"event", "rejected"}, {"what", what}, {"rev", qint64(m_rev)}});
            send(c->dev, stateEvent("resync", 0));
            continue;
        }
        DocState st;
        QString err;
        if (!unpackState(QByteArray::fromBase64(cm["data"].toString().toLatin1()), st, &err, &m_unpackCache)) {
            send(c->dev, {{"event", "rejected"}, {"what", what}, {"error", err}});
            send(c->dev, stateEvent("resync", 0));
            continue;
        }
        if (st.layers.size() == m_doc->layerCount())   // (the host keeps working on the layer it has in hand)
            st.active = m_doc->activeIndex();
        m_flushBy = peer;
        const QString was = m_doc->author;
        m_doc->author = c->name;
        m_doc->restore(st);
        const QString icon = cm["icon"].toString().left(40);
        m_doc->pushHistory(what, Icons::get(icon.isEmpty() ? QStringLiteral("collab") : icon));   // (-> afterEdit)
        m_doc->author = was;
        m_flush->stop();
        flushNow();   // (now: the next commit is checked against this revision)
    }
}

void Session::afterEdit(const QString &what)
{
    if (m_applying || m_mode == Off || m_mode == Joining)
        return;
    m_flushWhat = what;
    m_flush->start();   // (after: whatever made the step finishes first)
}

void Session::flushNow()
{
    if (m_mode == Joined) {
        sendOwnCommit(m_flushWhat);
    } else if (m_mode == Hosting) {
        broadcastState(m_flushWhat, m_flushBy);
    }
    m_flushBy = 0;
}

void Session::notifySubscribers(const QString &what)
{
    for (auto &[d, c] : m_conns)
        if (!c->tcp && c->subscribed)
            send(d, {{"event", "changed"}, {"rev", qint64(m_rev)}, {"what", what}});
}

void Session::broadcastState(const QString &what, int by)
{
    ++m_rev;
    QJsonObject ev;
    for (auto &[d, c] : m_conns) {
        if (d == m_upstream)
            continue;
        if (c->tcp && c->authed && c->role == "editor") {
            if (ev.isEmpty())
                ev = stateEvent(what, by);
            send(d, ev);
        }
    }
    emit historyChanged();
}

// ---- joining ------------------------------------------------------------------------------------------------------

void Session::join(const QString &address, quint16 port, const QString &password, const QString &name)
{
    if (m_mode != Off)
        leave();
    auto *s = new QTcpSocket;
    m_upstream = s;
    m_password = password;
    m_myName = name.isEmpty() ? tr("Guest") : name;
    m_mode = Joining;
    emit modeChanged();
    attach(s, true);
    connect(s, &QTcpSocket::errorOccurred, this, [this, s] {
        emit message(tr("Session: %1").arg(s->errorString()));
        auto it = m_conns.find(s);
        if (it != m_conns.end())
            drop(it->second.get());
    });
    s->connectToHost(address, port);
    emit message(tr("Joining %1:%2 ...").arg(address).arg(port));
}

void Session::guestLine(const QJsonObject &o)
{
    if (o.contains("hello")) {
        if (o["hello"].toString() != "chroma" || o["protocol"].toInt() != kProtocol) {
            emit message(tr("The host is not a Chroma that speaks this session protocol"));
            leave();
            return;
        }
        const QByteArray nonce = QByteArray::fromBase64(o["nonce"].toString().toLatin1());
        m_hostImage = o["image"].toString().left(200);
        m_hostName = o["session"].toString().left(64);
        send(m_upstream, {{"auth", QString::fromLatin1(authCode(m_password, nonce))}, {"name", m_myName}, {"role", "editor"}});
        return;
    }
    if (o.contains("welcome")) {
        m_mode = Joined;
        m_myId = o["you"].toInt();
        m_rev = quint64(o["rev"].toInteger());
        m_remotePeers.clear();
        for (const auto &p : o["peers"].toArray()) {
            const QJsonObject po = p.toObject();
            m_remotePeers[po["id"].toInt()] = {po["id"].toInt(), po["name"].toString(), po["role"].toString(), {}};
        }
        emit message(tr("Joined the session"));
        emit modeChanged();
        emit peersChanged();
        return;
    }
    if (o.contains("error") && !o.contains("id")) {
        emit message(tr("Session: %1").arg(o["error"].toString()));
        if (m_mode == Joining)
            leave();
        return;
    }
    const QString ev = o["event"].toString();
    if (ev == "state") {
        takeHistory(o);
        if (o["by"].toInt() == m_myId && m_myId != 0 && m_pendingCommits > 0 && o["what"].toString() != "resync") {
            --m_pendingCommits;   // the host took one of ours: we have that image already
            m_rev = quint64(o["rev"].toInteger());
            return;
        }
        m_queuedState = o;   // (the newest one counts)
        tryPending();
        return;
    }
    if (ev == "rejected") {
        m_pendingCommits = std::max(0, m_pendingCommits - 1);
        emit message(tr("\"%1\" was not taken: the image changed first. Your view now shows the shared image.")
                         .arg(o["what"].toString()));
        tryPending();
        return;
    }
    if (ev == "peers") {
        std::map<int, Peer> keep = std::move(m_remotePeers);
        m_remotePeers.clear();
        for (const auto &p : o["peers"].toArray()) {
            const QJsonObject po = p.toObject();
            const int id = po["id"].toInt();
            if (id == m_myId)
                continue;
            Peer peer{id, po["name"].toString(), po["role"].toString(), {}};
            if (keep.count(id))
                peer.presence = keep[id].presence;
            m_remotePeers[id] = peer;
        }
        emit peersChanged();
        return;
    }
    if (ev == "presence") {
        const int id = o["peer"].toInt();
        if (id == m_myId)
            return;
        auto &p = m_remotePeers[id];
        p.id = id;
        p.name = o["name"].toString().left(64);
        if (p.role.isEmpty())
            p.role = id == 0 ? "host" : "editor";
        p.presence = o["data"].toObject();
        emit presenceChanged(id);
        return;
    }
    if (ev == "chat") {
        emit chat(o["from"].toString().left(64), o["text"].toString().left(2000));
        return;
    }
    if (o.contains("id") && o.contains("error"))
        emit message(tr("Session: %1").arg(o["error"].toString()));
}

void Session::applyState(const QJsonObject &o)
{
    DocState st;
    QString err;
    if (!unpackState(QByteArray::fromBase64(o["data"].toString().toLatin1()), st, &err, &m_unpackCache)) {
        emit message(tr("Session: an image that would not read (%1)").arg(err));
        return;
    }
    const int i = std::clamp(m_sharedIndex, 0, int(m_sharedHistory.size()) - 1);
    const Step step = i >= 0 ? m_sharedHistory[i] : Step{tr("Shared Image"), m_hostName, "collab"};
    m_applying = true;
    bool fresh = false;
    if (!m_doc) {   // the first image: the guest's copy of it
        auto *doc = new Document(st.layers, st.size, this);
        doc->author = m_myName;
        doc->title = tr("%1 (shared by %2)").arg(m_hostImage.isEmpty() ? tr("Image") : m_hostImage,
                                                  m_hostName.isEmpty() ? tr("the host") : m_hostName);
        setDocument(doc);
        fresh = true;
    } else if (st.layers.size() == m_doc->layerCount()) {
        st.active = m_doc->activeIndex();   // (keep working on the layer in hand)
    }
    m_doc->restore(st);
    // what could be undone here cannot anymore (the shared image moved on): Undo goes to the host
    const QString was = m_doc->author;
    m_doc->author = step.author;
    m_doc->resetHistory(step.name, Icons::get(step.icon));
    m_doc->author = was;
    m_applying = false;
    m_rev = quint64(o["rev"].toInteger());
    const int byId = o["by"].toInt();
    const QString by = m_remotePeers.count(byId) ? m_remotePeers[byId].name : QString();
    const QString what = o["what"].toString();
    if (what != "join" && what != "resync" && !what.isEmpty() && byId != m_myId)
        emit message(by.isEmpty() ? tr("Session: %1").arg(what) : QStringLiteral("%1: %2").arg(by, what));
    if (m_doc == m_watched)   // (no edit of ours: the subscribers hear of it here)
        notifySubscribers(what);
    if (fresh)
        emit joinedDocument(m_doc);
    emit stateReplaced();
}

void Session::sendOwnCommit(const QString &what)
{
    if (m_mode != Joined || !m_upstream || !m_doc)
        return;
    const quint64 base = m_rev + quint64(m_pendingCommits);
    ++m_pendingCommits;
    const auto &h = m_doc->history();
    const QString icon = m_doc->historyIndex() >= 0 ? h[m_doc->historyIndex()].icon.name() : QString();
    send(m_upstream, {{"commit", QJsonObject{{"base", qint64(base)}, {"what", what}, {"icon", icon},
                                            {"data", QString::fromLatin1(pack())}}}});
}

void Session::sendPresence(const QJsonObject &data)
{
    if (m_mode == Joined) {
        send(m_upstream, {{"presence", data}});
    } else if (m_mode == Hosting) {
        const QJsonObject ev{{"event", "presence"}, {"peer", 0}, {"name", m_myName}, {"data", data}};
        for (auto &[d, c] : m_conns)
            if (c->tcp && c->authed && c->role == "editor")
                send(d, ev);
    }
}

void Session::sendChat(const QString &text)
{
    if (m_mode == Joined) {
        send(m_upstream, {{"chat", text}});
    } else if (m_mode == Hosting) {
        const QJsonObject ev{{"event", "chat"}, {"from", m_myName}, {"text", text}};
        for (auto &[d, c] : m_conns)
            if (c->tcp && c->authed)
                send(d, ev);
    }
}

QJsonObject Session::historyJson() const
{
    QJsonArray steps;
    if (m_doc)
        for (const HistoryItem &h : m_doc->history())
            steps.append(QJsonObject{{"name", h.name}, {"author", h.author}, {"icon", h.icon.name()}});
    return {{"steps", steps}, {"index", m_doc ? m_doc->historyIndex() : 0}};
}

void Session::takeHistory(const QJsonObject &o)
{
    if (!o.contains("history"))
        return;
    const QJsonObject h = o["history"].toObject();
    m_sharedHistory.clear();
    for (const auto &v : h["steps"].toArray()) {
        const QJsonObject s = v.toObject();
        m_sharedHistory.push_back({s["name"].toString().left(200), s["author"].toString().left(64), s["icon"].toString().left(40)});
    }
    m_sharedIndex = std::clamp(h["index"].toInt(), 0, std::max(0, int(m_sharedHistory.size()) - 1));
    emit historyChanged();
}

std::vector<Session::Step> Session::history() const
{
    if (m_mode == Joined)
        return m_sharedHistory;
    std::vector<Step> out;
    if (m_doc)
        for (const HistoryItem &h : m_doc->history())
            out.push_back({h.name, h.author, h.icon.name()});
    return out;
}

int Session::historyIndex() const
{
    if (m_mode == Joined)
        return m_sharedIndex;
    return m_doc ? m_doc->historyIndex() : 0;
}

void Session::requestHistoryJump(int index)
{
    if (m_mode == Joined && m_upstream) {
        send(m_upstream, {{"id", "history"}, {"method", "history.jump"}, {"params", QJsonObject{{"index", index}}}});
        return;
    }
    if (m_doc)
        m_doc->jumpTo(index);
}

void Session::requestHistory(bool redo)
{
    if (m_mode == Joined && m_upstream) {
        send(m_upstream, {{"id", "history"}, {"method", redo ? "history.redo" : "history.undo"}, {"params", QJsonObject()}});
        return;
    }
    if (!m_doc)
        return;
    if (redo)
        m_doc->redo();
    else
        m_doc->undo();
}

void Session::leave()
{
    const Mode was = m_mode;
    std::vector<Conn *> drops;
    for (auto &[dev, c] : m_conns)
        if (c->tcp)
            drops.push_back(c.get());
    m_mode = Off;   // (drop() of the upstream does not announce it again)
    for (Conn *c : drops)
        drop(c);
    if (m_tcp) {
        m_tcp->close();
        m_tcp.reset();
    }
    m_upstream = nullptr;
    m_remotePeers.clear();
    m_sharedHistory.clear();
    m_sharedIndex = 0;
    m_queuedCommits.clear();
    m_queuedState = {};
    m_pendingCommits = 0;
    m_password.clear();
    m_flush->stop();
    if (m_doc && m_doc->author == m_myName)
        m_doc->author.clear();   // (back to the name in the settings)
    setDocument(nullptr);   // (a guest's copy stays, as an image of its own)
    if (was != Off) {
        emit message(was == Hosting ? tr("Stopped hosting") : tr("Left the session"));
        emit modeChanged();
        emit peersChanged();
        emit historyChanged();
    }
}
