// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - the Collaborate menu, the command API in the window, and the Script Console.
//
// At start a running Chroma listens on its local API socket (session.h), so scripts and agents on this computer can
// work on the open image while you watch (tools/chroma-api). Collaborate > Host Session shares the current image on
// the LAN with a password; Join Session opens someone else's in a tab of its own and works on it with them.
#include "mainwindow.h"

#include "api.h"
#include "canvas.h"
#include "document.h"
#include "icons.h"
#include "ora.h"
#include "panels.h"
#include "session.h"

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QImageReader>
#include <QImageWriter>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QNetworkInterface>
#include <QPainter>
#include <QPainterPath>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QTimer>
#include <QVBoxLayout>

namespace {

constexpr quint16 kDefaultPort = 47801;   // (Forma's sessions use 47800: both can be hosted at once)

QSettings appSettings() { return QSettings(QStringLiteral("Dev1lroot Software"), QStringLiteral("Chroma")); }

QColor peerColor(int id)
{
    static const QColor c[] = {QColor(230, 60, 60), QColor(40, 150, 230), QColor(240, 160, 20), QColor(150, 80, 220),
                               QColor(30, 170, 110), QColor(230, 80, 170)};
    return c[(id >= 0 ? id : -id) % 6];
}

QString defaultName()
{
    QString n = qEnvironmentVariable("USER");
    if (n.isEmpty())
        n = qEnvironmentVariable("USERNAME");
    return n.isEmpty() ? QObject::tr("Me") : n;
}

QString myName() { return appSettings().value("collab/name", defaultName()).toString(); }

QStringList lanAddresses()
{
    QStringList out;
    for (const QHostAddress &a : QNetworkInterface::allAddresses())
        if (a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback())
            out << a.toString();
    return out;
}

bool toRect(const QJsonValue &v, QRectF &out)
{
    const QJsonArray a = v.toArray();
    if (a.size() != 4)
        return false;
    out = QRectF(a[0].toDouble(), a[1].toDouble(), a[2].toDouble(), a[3].toDouble());
    return out.isValid();
}

QString pngBase64(const QImage &img)
{
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return QString::fromLatin1(png.toBase64());
}

} // namespace

bool MainWindow::isSharedGuest(const Document *doc) const
{
    return doc && m_session && m_session->mode() == Session::Joined && m_session->document() == doc;
}

CanvasView *MainWindow::viewOf(const Document *doc) const
{
    const int i = m_docs.indexOf(const_cast<Document *>(doc));
    return i >= 0 ? m_views[i] : nullptr;
}

void MainWindow::historyJump(int index)
{
    Document *d = document();
    if (!d)
        return;
    prepareHistoryNavigation();
    if (isSharedGuest(d)) {
        const int n = int(m_session->history().size());
        m_session->requestHistoryJump(std::clamp(index, 0, std::max(0, n - 1)));
        return;
    }
    d->jumpTo(std::clamp(index, 0, int(d->history().size()) - 1));
}

void MainWindow::buildCollab()
{
    m_api = std::make_unique<Api>([this] { return document(); });
    m_api->beforeEdit = [this](Document *d) {   // (the tool in hand finishes first, as before an Undo)
        if (d == document())
            prepareHistoryNavigation();
    };
    m_api->paletteColor = [this](bool primary) { return primary ? m_colors.primary : m_colors.secondary; };
    addWindowMethods();
    m_session = new Session(*m_api, this);
    m_session->busy = [this] {   // (a stroke in progress, or a dialog previewing on the image)
        if (QApplication::activeModalWidget())
            return true;
        for (CanvasView *v : m_views)
            if (v->toolDragging())
                return true;
        return false;
    };
    m_session->beforeReplace = [this](Document *d) {
        if (d == document())
            prepareHistoryNavigation();
    };
    Document::setDefaultAuthor(myName());   // (whose steps these are, in the History)
    m_historyPanel->setSession(m_session);

    connect(m_session, &Session::message, this, [this](const QString &m) {
        qInfo("%s", qPrintable(m));
        statusBar()->showMessage(m, 6000);
    });
    connect(m_session, &Session::chat, this, [this](const QString &from, const QString &text) {
        qInfo("chat %s: %s", qPrintable(from), qPrintable(text));
        statusBar()->showMessage(QStringLiteral("%1: %2").arg(from, text), 12000);
    });
    connect(m_session, &Session::modeChanged, this, [this] {
        m_lastPresence = {};
        updateCollabUi();
        updateActions();
        m_tabs->refresh();
    });
    connect(m_session, &Session::peersChanged, this, [this] { updateCollabUi(); });
    connect(m_session, &Session::presenceChanged, this, [this](int) { updateCollabUi(); });
    connect(m_session, &Session::historyChanged, this, [this] {
        if (isSharedGuest(document()))
            updateActions();
    });
    connect(m_session, &Session::stateReplaced, this, [this] { updateActions(); });
    connect(m_session, &Session::joinedDocument, this, [this](Document *doc) { addDocument(doc); });

    m_collabLabel = new QLabel(this);
    m_collabLabel->setContentsMargins(6, 0, 6, 0);
    statusBar()->addPermanentWidget(m_collabLabel);

    // Where we look and point goes to the others, a few times a second at most, and only when it moved.
    m_presenceTimer = new QTimer(this);
    m_presenceTimer->setInterval(120);
    connect(m_presenceTimer, &QTimer::timeout, this, [this] {
        if (m_session->mode() != Session::Hosting && m_session->mode() != Session::Joined)
            return;
        Document *shared = m_session->document();
        CanvasView *v = viewOf(shared);
        QJsonObject p{{"active", shared && shared == document()}};
        if (v && shared == document()) {
            const QRectF r = v->visibleImageRect();
            p["view"] = QJsonArray{r.x(), r.y(), r.width(), r.height()};
            if (v->mouseInside())
                p["cursor"] = QJsonArray{v->mouseImagePos().x(), v->mouseImagePos().y()};
            if (Tool *t = currentTool())
                p["tool"] = t->name();
        }
        if (p == m_lastPresence)
            return;
        m_lastPresence = p;
        m_session->sendPresence(p);
    });
    m_presenceTimer->start();

    // The local API: on unless switched off (Collaborate > Local API). $CHROMA_API_SOCKET picks its path.
    if (appSettings().value("api/local", true).toBool()) {
        QString err;
        if (m_session->startLocalApi(&err, qEnvironmentVariable("CHROMA_API_SOCKET")))
            qInfo("API: listening on %s", qPrintable(m_session->localApiPath()));
        else
            qWarning("API: cannot listen: %s", qPrintable(err));
    }

    addFloatingPanel("winscript", tr("&Script Console"), createScriptConsole(), QKeySequence("Ctrl+Alt+J"),
                     Icons::get("collab"), false, QSize(440, 340));

    QMenu *m = m_collabMenu;
    m->addAction(Icons::get("collab"), tr("&Host Session..."), this, [this] { hostSession(); })->setObjectName("collab_host");
    m->addAction(tr("&Join Session..."), this, [this] { joinSession(); })->setObjectName("collab_join");
    m->addAction(tr("&Leave Session"), this, [this] { m_session->leave(); })->setObjectName("collab_leave");
    m->addAction(Icons::get("chat"), tr("Send &Message..."), this, [this] {
         bool ok = false;
         const QString t = QInputDialog::getText(this, tr("Message"), tr("To everyone in the session:"), QLineEdit::Normal, {}, &ok);
         if (ok && !t.trimmed().isEmpty())
             m_session->sendChat(t.trimmed());
     })->setObjectName("collab_chat");
    m->addMenu(tr("&People"))->setObjectName("collab_people");
    m->addAction(tr("Your &Name..."), this, [this] {
        bool ok = false;
        const QString n = QInputDialog::getText(this, tr("Your Name"), tr("Your steps in the History, and you in a session, go by:"),
                                                QLineEdit::Normal, myName(), &ok).trimmed();
        if (!ok || n.isEmpty())
            return;
        appSettings().setValue("collab/name", n);
        Document::setDefaultAuthor(n);
    });
    m->addSeparator();
    QAction *local = m->addAction(tr("&Local API"));
    local->setCheckable(true);
    local->setObjectName("collab_local");
    local->setToolTip(tr("Scripts and agents on this computer can work on the open image (tools/chroma-api)"));
    connect(local, &QAction::toggled, this, [this](bool on) {
        appSettings().setValue("api/local", on);
        if (on == m_session->localApiRunning())
            return;
        if (!on) {
            m_session->stopLocalApi();
        } else {
            QString err;
            if (!m_session->startLocalApi(&err, qEnvironmentVariable("CHROMA_API_SOCKET")))
                QMessageBox::warning(this, tr("Local API"), err);
        }
        updateCollabUi();
    });
    m->addAction(tr("&Copy API Socket Path"), this, [this] {
        QApplication::clipboard()->setText(m_session->localApiPath());
        statusBar()->showMessage(tr("Copied: %1").arg(m_session->localApiPath()), 4000);
    })->setObjectName("collab_copypath");
    m->addAction(m_actions["winscript"]);
    connect(m, &QMenu::aboutToShow, this, [this] { updateCollabUi(); });
    updateCollabUi();
}

void MainWindow::updateCollabUi()
{
    if (!m_session || !m_collabMenu)
        return;
    const auto mode = m_session->mode();
    const auto peers = m_session->peers();
    QString label;
    if (mode == Session::Hosting)
        label = tr("Hosting :%1, %2 joined").arg(m_session->port()).arg(peers.size());
    else if (mode == Session::Joining)
        label = tr("Joining...");
    else if (mode == Session::Joined)
        label = tr("In a session with %1").arg(peers.size());
    m_collabLabel->setText(label);
    m_collabLabel->setVisible(!label.isEmpty());
    if (auto *a = m_collabMenu->findChild<QAction *>("collab_leave")) {
        a->setEnabled(mode != Session::Off);
        a->setText(mode == Session::Hosting ? tr("&Stop Hosting") : tr("&Leave Session"));
    }
    if (auto *a = m_collabMenu->findChild<QAction *>("collab_host"))
        a->setEnabled(document() != nullptr);
    if (auto *a = m_collabMenu->findChild<QAction *>("collab_chat"))
        a->setEnabled(mode == Session::Hosting || mode == Session::Joined);
    if (auto *a = m_collabMenu->findChild<QAction *>("collab_copypath"))
        a->setEnabled(m_session->localApiRunning());
    if (auto *a = m_collabMenu->findChild<QAction *>("collab_local")) {
        QSignalBlocker b(a);
        a->setChecked(m_session->localApiRunning());
    }
    if (auto *pm = m_collabMenu->findChild<QMenu *>("collab_people")) {
        pm->clear();
        if (peers.empty())
            pm->addAction(tr("(nobody)"))->setEnabled(false);
        for (const auto &p : peers) {
            QAction *a = pm->addAction(QStringLiteral("%1 (%2)").arg(p.name, p.role));
            QRectF r;
            if (p.presence["active"].toBool() && toRect(p.presence["view"], r))   // look where they look
                connect(a, &QAction::triggered, this, [this, r] {
                    const int i = m_docs.indexOf(m_session->document());
                    if (i < 0)
                        return;
                    setCurrentDocument(i);
                    view()->zoomToRect(r);
                });
            else
                a->setEnabled(false);
        }
    }
    if (CanvasView *v = viewOf(m_session->document()))
        v->updateOverlay();
}

void MainWindow::paintPeers(QPainter &p, CanvasView *view)
{
    if (!m_session || m_session->mode() == Session::Off || view->document() != m_session->document())
        return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    QFont f = p.font();
    f.setPointSizeF(f.pointSizeF() * 0.9);
    p.setFont(f);
    const QFontMetrics fm(f);
    auto tag = [&](const QPointF &at, const QString &text, const QColor &c) {
        const QRectF r(at, QSizeF(fm.horizontalAdvance(text) + 10, fm.height() + 4));
        p.setPen(Qt::NoPen);
        p.setBrush(c);
        p.drawRoundedRect(r, 3, 3);
        p.setPen(Qt::white);
        p.drawText(r, Qt::AlignCenter, text);
    };
    for (const auto &peer : m_session->peers()) {
        const QJsonObject &pr = peer.presence;
        if (!pr["active"].toBool())
            continue;
        const QColor c = peerColor(peer.id);
        QRectF r;
        if (toRect(pr["view"], r)) {   // what they see
            const QRectF vr = view->imageToView(r);
            QColor line = c;
            line.setAlpha(170);
            p.setPen(QPen(line, 1.5, Qt::DashLine));
            p.setBrush(Qt::NoBrush);
            p.drawRect(vr.adjusted(0.75, 0.75, -0.75, -0.75));
            tag(vr.topLeft() + QPointF(2, 2), peer.name, line);
        }
        const QJsonArray cur = pr["cursor"].toArray();
        if (cur.size() == 2) {   // where they point: an arrow with their name (and tool)
            const QPointF at = view->imageToView(QPointF(cur[0].toDouble(), cur[1].toDouble()));
            QPainterPath arrow;
            arrow.moveTo(at);
            arrow.lineTo(at + QPointF(0, 15));
            arrow.lineTo(at + QPointF(4, 11.5));
            arrow.lineTo(at + QPointF(7.5, 18));
            arrow.lineTo(at + QPointF(10, 17));
            arrow.lineTo(at + QPointF(6.5, 10.5));
            arrow.lineTo(at + QPointF(11, 10.5));
            arrow.closeSubpath();
            p.setPen(QPen(Qt::white, 1.2));
            p.setBrush(c);
            p.drawPath(arrow);
            const QString tool = pr["tool"].toString();
            tag(at + QPointF(12, 14), tool.isEmpty() ? peer.name : QStringLiteral("%1 · %2").arg(peer.name, tool), c);
        }
    }
    p.restore();
}

void MainWindow::hostSession()
{
    Document *d = document();
    if (!d)
        return;
    QDialog dlg(this);
    dlg.setWindowTitle(tr("Host Session"));
    auto *form = new QFormLayout(&dlg);
    QSettings s = appSettings();
    auto *name = new QLineEdit(myName());
    auto *port = new QSpinBox;
    port->setRange(1024, 65535);
    port->setValue(s.value("collab/port", kDefaultPort).toInt());
    auto *pass = new QLineEdit;
    pass->setEchoMode(QLineEdit::Password);
    form->addRow(tr("Image:"), new QLabel(d->displayName()));
    form->addRow(tr("Your name:"), name);
    form->addRow(tr("Port:"), port);
    form->addRow(tr("Password:"), pass);
    auto *note = new QLabel(tr("Others join with this computer's address: %1\n"
                               "The connection is not encrypted: use it on a network you trust.")
                                .arg(lanAddresses().join(QStringLiteral(", "))));
    note->setWordWrap(true);
    note->setTextInteractionFlags(Qt::TextSelectableByMouse);
    form->addRow(note);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    bb->button(QDialogButtonBox::Ok)->setText(tr("Host"));
    form->addRow(bb);
    connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (dlg.exec() != QDialog::Accepted)
        return;
    if (pass->text().isEmpty()) {
        QMessageBox::warning(this, tr("Host Session"), tr("Choose a password: anyone on the network could join otherwise."));
        return;
    }
    if (!name->text().trimmed().isEmpty()) {
        s.setValue("collab/name", name->text().trimmed());
        Document::setDefaultAuthor(name->text().trimmed());
    }
    s.setValue("collab/port", port->value());
    commitTool();
    QString err;
    if (!m_session->host(d, quint16(port->value()), pass->text(), myName(), &err))
        QMessageBox::warning(this, tr("Host Session"), tr("Cannot host on port %1: %2").arg(port->value()).arg(err));
}

void MainWindow::joinSession()
{
    QDialog dlg(this);
    dlg.setWindowTitle(tr("Join Session"));
    auto *form = new QFormLayout(&dlg);
    QSettings s = appSettings();
    auto *name = new QLineEdit(myName());
    auto *addr = new QLineEdit(s.value("collab/address").toString());
    addr->setPlaceholderText(QStringLiteral("192.168.1.20"));
    auto *port = new QSpinBox;
    port->setRange(1, 65535);
    port->setValue(s.value("collab/joinPort", kDefaultPort).toInt());
    auto *pass = new QLineEdit;
    pass->setEchoMode(QLineEdit::Password);
    form->addRow(tr("Your name:"), name);
    form->addRow(tr("Host address:"), addr);
    form->addRow(tr("Port:"), port);
    form->addRow(tr("Password:"), pass);
    auto *note = new QLabel(tr("The shared image opens in a tab of its own. When the session ends, it stays as your copy."));
    note->setWordWrap(true);
    form->addRow(note);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    bb->button(QDialogButtonBox::Ok)->setText(tr("Join"));
    form->addRow(bb);
    connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (dlg.exec() != QDialog::Accepted || addr->text().trimmed().isEmpty())
        return;
    if (!name->text().trimmed().isEmpty()) {
        s.setValue("collab/name", name->text().trimmed());
        Document::setDefaultAuthor(name->text().trimmed());
    }
    s.setValue("collab/address", addr->text().trimmed());
    s.setValue("collab/joinPort", port->value());
    m_session->join(addr->text().trimmed(), quint16(port->value()), pass->text(), myName());
}

// ---- methods that need the window ---------------------------------------------------------------------------------

void MainWindow::addWindowMethods()
{
    Api &api = *m_api;
    auto local = [&api](const QString &n, const QString &params, const QString &doc, Api::Fn fn, bool needsImage = false) {
        api.add(n, {params, doc, false, std::move(fn), true, needsImage});
    };

    api.add("view.screenshot",
            {"{path?, width?, height?, window?: false}",
             "The canvas as you see it (or the whole window) as a PNG: written to path, or answered as base64 in \"png\" "
             "(remote callers: always base64, the shared image only, while the host shows it).",
             false,
             [this, &api](const QJsonObject &p, QString *err) -> QJsonValue {
                 // (a peer sees only the shared image, never whatever else the host has open)
                 if (api.remote() && (p["window"].toBool() || document() != api.doc()))
                     return *err = "the host is not showing the shared image right now", QJsonValue();
                 CanvasView *v = viewOf(api.doc());
                 if (!v)
                     return *err = "no view of that image", QJsonValue();
                 QImage img = (p["window"].toBool() ? grab() : v->viewport()->grab()).toImage();
                 if (img.isNull())
                     return *err = "the view could not be read", QJsonValue();
                 const int w = p["width"].toInt(0), h = p["height"].toInt(0);
                 if (w > 0 || h > 0)
                     img = img.scaled(w > 0 ? w : img.width() * h / img.height(), h > 0 ? h : img.height() * w / img.width(),
                                      Qt::KeepAspectRatio, Qt::SmoothTransformation);
                 const QString path = p["path"].toString();
                 if (!path.isEmpty() && !api.remote()) {
                     if (!img.save(path))
                         return *err = "cannot write " + path, QJsonValue();
                     return QJsonObject{{"path", path}, {"width", img.width()}, {"height", img.height()}};
                 }
                 return QJsonObject{{"png", pngBase64(img)}, {"width", img.width()}, {"height", img.height()}};
             }});
    local("view.zoom", "{zoom? (1 = 100%), fit?: true, rect?:[x,y,w,h]}",
          "Zooms the view (to a factor, to fit the window, or onto a rectangle); answers {zoom, visible}.",
          [this](const QJsonObject &p, QString *err) -> QJsonValue {
              CanvasView *v = view();
              QRectF r;
              if (p.contains("rect")) {
                  if (!toRect(p["rect"], r))
                      return *err = "rect: [x, y, width, height]", QJsonValue();
                  v->zoomToRect(r);
              } else if (p["fit"].toBool()) {
                  v->zoomToWindow();
              } else if (p.contains("zoom")) {
                  v->setZoom(std::clamp(p["zoom"].toDouble(1), 0.01, 64.0));
              }
              const QRectF vis = v->visibleImageRect();
              return QJsonObject{{"zoom", v->zoom()}, {"visible", QJsonArray{vis.x(), vis.y(), vis.width(), vis.height()}}};
          },
          true);

    // -- the open images (the window's tabs)
    local("doc.list", "{}", "The open images: [{index, name, file, current, modified, shared}].", [this](const QJsonObject &, QString *) -> QJsonValue {
        QJsonArray a;
        for (int i = 0; i < m_docs.size(); ++i)
            a.append(QJsonObject{{"index", i},
                                 {"name", m_docs[i]->displayName()},
                                 {"file", m_docs[i]->filePath},
                                 {"current", i == m_current},
                                 {"modified", m_docs[i]->isDirty()},
                                 {"shared", m_session && m_session->mode() != Session::Off && m_session->document() == m_docs[i]}});
        return a;
    });
    local("doc.select", "{index}", "Shows that image (the one the calls work on from now).", [this](const QJsonObject &p, QString *err) -> QJsonValue {
        const int i = p["index"].toInt(-1);
        if (i < 0 || i >= m_docs.size())
            return *err = QStringLiteral("index: 0 to %1").arg(m_docs.size() - 1), QJsonValue();
        setCurrentDocument(i);
        return i;
    });
    local("doc.new", "{width, height, background?: colour or \"transparent\" (default white)}", "Opens a new image; answers its index.",
          [this](const QJsonObject &p, QString *err) -> QJsonValue {
              const QSize s(p["width"].toInt(800), p["height"].toInt(600));
              if (s.width() < 1 || s.height() < 1 || s.width() > 16384 || s.height() > 16384)
                  return *err = "width, height: 1 to 16384", QJsonValue();
              QColor bg(Qt::white);
              if (p.contains("background") && !Api::toColor(p["background"], bg))
                  return *err = "background: a colour, or \"transparent\"", QJsonValue();
              commitTool();
              auto *doc = new Document(s, bg);
              doc->resetHistory(tr("New Image"), Icons::get("new"));
              addDocument(doc);
              return int(m_docs.size()) - 1;
          });
    local("doc.open", "{path}", "Opens an image file (or shows it, when it is open already); answers its index.",
          [this](const QJsonObject &p, QString *err) -> QJsonValue {
              const QString path = p["path"].toString();
              QFileInfo fi(path);
              if (!fi.isFile())
                  return *err = "no file " + path, QJsonValue();
              if (fi.suffix().compare("ora", Qt::CaseInsensitive) != 0 && !QImageReader(path).canRead())
                  return *err = "not an image Chroma reads: " + path, QJsonValue();
              openFile(fi.absoluteFilePath());
              for (int i = 0; i < m_docs.size(); ++i)
                  if (QFileInfo(m_docs[i]->filePath) == fi)
                      return i;
              return *err = "cannot open " + path, QJsonValue();
          });
    // writes the image: .ora keeps the layers, other formats get it flattened (the image itself is left as it is)
    auto write = [](Document *d, const QString &path, QString *err) {
        const QString ext = QFileInfo(path).suffix().toLower();
        if (ext == "ora")
            return Ora::save(path, d->layers(), d->size(), d->dpi, d->flattened(), err);
        QImageWriter w(path);
        if (!w.canWrite())
            return *err = "cannot write " + path + " (" + w.errorString() + ")", false;
        QImage img = d->flattened();
        if (ext == "jpg" || ext == "jpeg" || ext == "bmp") {   // (no transparency: on white, as the menus do)
            QImage flat(img.size(), QImage::Format_RGB32);
            flat.fill(Qt::white);
            QPainter q(&flat);
            q.drawImage(0, 0, img);
            q.end();
            img = flat;
        }
        img.setDotsPerMeterX(qRound(d->dpi / 0.0254));
        img.setDotsPerMeterY(qRound(d->dpi / 0.0254));
        if (!w.write(img))
            return *err = w.errorString(), false;
        return true;
    };
    local("doc.save", "{path?}",
          "Saves the image (to its own file when no path is given). .ora keeps the layers; other formats save it flattened.",
          [this, write](const QJsonObject &p, QString *err) -> QJsonValue {
              Document *d = document();
              const QString path = p["path"].toString(d->filePath);
              if (path.isEmpty())
                  return *err = "no path, and the image has no file yet", QJsonValue();
              commitTool();
              if (!write(d, path, err))
                  return QJsonValue();
              if (QFileInfo(path).suffix().compare("ora", Qt::CaseInsensitive) == 0 || d->layerCount() == 1) {
                  d->filePath = QFileInfo(path).absoluteFilePath();
                  d->markSaved();
                  updateTitle();
                  m_tabs->refresh();
              }
              return QFileInfo(path).absoluteFilePath();
          },
          true);
    local("doc.export", "{path}", "Writes the image to a file (by extension; .ora keeps the layers) and leaves the image's own file as it is.",
          [this, write](const QJsonObject &p, QString *err) -> QJsonValue {
              const QString path = p["path"].toString();
              if (path.isEmpty())
                  return *err = "path", QJsonValue();
              commitTool();
              if (!write(document(), path, err))
                  return QJsonValue();
              return QFileInfo(path).absoluteFilePath();
          },
          true);

    // -- colours (the window's palette; the draw methods use it when no colour is given)
    auto hex = [](const QColor &c) { return c.alpha() == 255 ? c.name(QColor::HexRgb) : c.name(QColor::HexRgb) + QString::asprintf("%02x", c.alpha()); };
    local("color.get", "{}", "The primary and secondary colours.", [this, hex](const QJsonObject &, QString *) -> QJsonValue {
        return QJsonObject{{"primary", hex(m_colors.primary)}, {"secondary", hex(m_colors.secondary)}};
    });
    local("color.set", "{primary?, secondary?}", "Sets the primary and/or secondary colour.", [this, hex](const QJsonObject &p, QString *err) -> QJsonValue {
        QColor a, b;
        if (p.contains("primary") && !Api::toColor(p["primary"], a))
            return *err = "primary: a colour", QJsonValue();
        if (p.contains("secondary") && !Api::toColor(p["secondary"], b))
            return *err = "secondary: a colour", QJsonValue();
        if (a.isValid())
            m_colors.setPrimary(a);
        if (b.isValid())
            m_colors.setSecondary(b);
        return QJsonObject{{"primary", hex(m_colors.primary)}, {"secondary", hex(m_colors.secondary)}};
    });

    // -- the LAN session
    api.add("session.info", {"{}", "The LAN session: mode, port, revision, people, and the local API's socket.", false,
                             [this](const QJsonObject &, QString *) -> QJsonValue {
                                 static const char *modes[] = {"off", "hosting", "joining", "joined"};
                                 QJsonArray people;
                                 for (const auto &p : m_session->peers())
                                     people.append(QJsonObject{{"id", p.id}, {"name", p.name}, {"role", p.role}, {"presence", p.presence}});
                                 return QJsonObject{{"mode", modes[m_session->mode()]},
                                                    {"port", m_session->port()},
                                                    {"revision", qint64(m_session->revision())},
                                                    {"image", m_session->document() ? m_session->document()->displayName() : QString()},
                                                    {"people", people},
                                                    {"name", myName()},
                                                    {"localApi", m_session->localApiPath()}};
                             },
                             false, false});
    // (local callers only: a peer cannot start or end the host's session)
    local("session.host", "{port?=47801, password, name?}", "Shares the current image on the LAN (as Collaborate > Host Session).",
          [this](const QJsonObject &p, QString *err) -> QJsonValue {
              commitTool();
              if (!m_session->host(document(), quint16(p["port"].toInt(kDefaultPort)), p["password"].toString(),
                                   p["name"].toString(myName()), err))
                  return QJsonValue();
              return QJsonObject{{"port", m_session->port()}, {"addresses", QJsonArray::fromStringList(lanAddresses())}};
          },
          true);
    local("session.join", "{address, port?=47801, password, name?}",
          "Joins a LAN session (answers at once; session.info tells when joined, and the image opens in a tab).",
          [this](const QJsonObject &p, QString *err) -> QJsonValue {
              if (p["address"].toString().isEmpty())
                  return *err = "address", QJsonValue();
              m_session->join(p["address"].toString(), quint16(p["port"].toInt(kDefaultPort)), p["password"].toString(),
                              p["name"].toString(myName()));
              return true;
          });
    local("session.leave", "{}", "Stops hosting, or leaves the session.", [this](const QJsonObject &, QString *) -> QJsonValue {
        m_session->leave();
        return true;
    });
    api.add("session.chat", {"{text}", "Says something to everyone in the session (it shows in their status bar).", false,
                             [this](const QJsonObject &p, QString *err) -> QJsonValue {
                                 if (m_session->mode() != Session::Hosting && m_session->mode() != Session::Joined)
                                     return *err = "not in a session", QJsonValue();
                                 m_session->sendChat(p["text"].toString().left(2000));
                                 return true;
                             },
                             false, false});
}

// ---- Script Console ------------------------------------------------------------------------------------------------

QWidget *MainWindow::createScriptConsole()
{
    auto *w = new QWidget;
    auto *lay = new QVBoxLayout(w);
    lay->setContentsMargins(4, 4, 4, 4);
    auto *split = new QSplitter(Qt::Vertical);
    auto *code = new QPlainTextEdit;
    code->setObjectName("scriptCode");
    code->setPlaceholderText(tr("// JavaScript. chroma.<group>.<method>({...}); log(...) prints below.\n"
                                "// Everything a run changes is one step in the History.\n"
                                "chroma.layer.add({name: \"Dots\"});\n"
                                "for (var i = 0; i < 10; i++)\n"
                                "    chroma.draw.ellipse({rect: [20 + i * 30, 20, 20, 20], color: \"#e03030\"});\n"
                                "log(chroma.doc.info());"));
    QFont mono(QStringLiteral("monospace"));
    mono.setStyleHint(QFont::Monospace);
    code->setFont(mono);
    code->setPlainText(appSettings().value("scriptConsole/code").toString());
    auto *out = new QPlainTextEdit;
    out->setObjectName("scriptOutput");
    out->setReadOnly(true);
    out->setFont(mono);
    split->addWidget(code);
    split->addWidget(out);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 1);
    lay->addWidget(split);
    auto *row = new QHBoxLayout;
    auto *run = new QPushButton(tr("Run (Ctrl+Enter)"));
    run->setObjectName("scriptRun");
    auto *help = new QPushButton(tr("Methods"));
    auto *clear = new QPushButton(tr("Clear"));
    row->addWidget(run);
    row->addWidget(help);
    row->addStretch();
    row->addWidget(clear);
    lay->addLayout(row);
    auto doRun = [this, code, out] {
        appSettings().setValue("scriptConsole/code", code->toPlainText());
        QString err;
        const QJsonObject r = m_api->call("script.eval", {{"code", code->toPlainText()}}, &err).toObject();
        for (const auto &l : r["log"].toArray())
            out->appendPlainText(l.toString());
        if (!err.isEmpty())
            out->appendPlainText(tr("Error: %1").arg(err));
        else if (!r["value"].isNull())
            out->appendPlainText(QStringLiteral("=> %1").arg(
                r["value"].isObject() || r["value"].isArray()
                    ? QString::fromUtf8(QJsonDocument::fromVariant(r["value"].toVariant()).toJson(QJsonDocument::Compact))
                    : r["value"].toVariant().toString()));
    };
    connect(run, &QPushButton::clicked, this, doRun);
    connect(clear, &QPushButton::clicked, out, &QPlainTextEdit::clear);
    auto *sc = new QAction(code);
    sc->setShortcut(QKeySequence(QStringLiteral("Ctrl+Return")));
    sc->setShortcutContext(Qt::WidgetShortcut);
    code->addAction(sc);
    connect(sc, &QAction::triggered, this, doRun);
    connect(help, &QPushButton::clicked, this, [this, out] {
        for (const auto &[n, m] : m_api->methods())
            out->appendPlainText(QStringLiteral("%1 %2\n    %3").arg(n, m.params, m.doc));
    });
    return w;
}
