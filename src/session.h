// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - sessions: the local API socket, and collaboration over the LAN.
//
// Wire format (both): one JSON object per line, UTF-8, "\n"-terminated.
//   request   {"id": any, "method": "draw.rect", "params": {...}}
//   answer    {"id": same, "result": ...}  or  {"id": same, "error": "text"}
//   event     {"event": "...", ...}        sent by Chroma, unasked
//
// Local API: a socket only this user can open ($XDG_RUNTIME_DIR/chroma-api.sock, or chroma-api-<pid>.sock when
// another Chroma has that one). No password. Calls work on the image the window shows. {"subscribe": true} asks for
// {"event":"changed","rev","what"} after every change; {"name": "..."} says who the steps a client makes are
// credited to (else "API").
//
// LAN session: one Chroma hosts one of its images (a TCP port and a password); others join, as editors (other
// Chromas) or as API clients (scripts, agents on another machine). Joining:
//   host  -> {"hello":"chroma", "protocol":1, "nonce": base64, "session": host's name, "image": its name}
//   peer  -> {"auth": hex HMAC-SHA256(key = password, message = nonce), "name": "...", "role": "editor"|"api"}
//   host  -> {"welcome": true, "you": peer id, "rev": n, "peers": [{id, name, role}]}   or {"error"} and it closes
// The host's image is the one that counts. Every change to it (its own, or a peer's) makes a new revision, sent to
// every editor whole: {"event":"state", "rev", "by", "what", "data": base64 packState(), "history": {"steps":
// [{name, author, icon}], "index"}}, each step credited to who made it. An editor sends its own changes the same
// way: {"commit": {"base": rev it started from, "what", "icon", "data"}}; the host takes it when nothing came in
// between (base = its revision), otherwise answers {"event":"rejected"} and the editor gets the latest state.
// Peers can also send requests (any API method that is not local-only; they work on the shared image),
// {"presence": {...}} (relayed as {"event":"presence","peer","name","data"}) and {"chat": text} (relayed alike).
// The traffic is not encrypted: use it on a network you trust.
#pragma once

#include "document.h"

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>
#include <map>
#include <memory>
#include <vector>

class Api;
class QIODevice;
class QLocalServer;
class QTcpServer;
class QTcpSocket;
class QTimer;

class Session : public QObject
{
    Q_OBJECT
public:
    explicit Session(Api &api, QObject *parent = nullptr);
    ~Session() override;

    // -- local API
    bool startLocalApi(QString *error = nullptr, const QString &path = {});
    void stopLocalApi();
    bool localApiRunning() const;
    QString localApiPath() const { return m_localPath; }
    // The image the window shows: local clients that subscribed hear of its every change.
    void watch(Document *doc);

    // -- LAN
    enum Mode { Off, Hosting, Joining, Joined };
    Mode mode() const { return m_mode; }
    bool host(Document *doc, quint16 port, const QString &password, const QString &name, QString *error = nullptr);
    void join(const QString &address, quint16 port, const QString &password, const QString &name);
    void leave();   // stops hosting, or leaves the session
    // The shared image: the one hosted, or a guest's copy (made when it joins: see joinedDocument).
    Document *document() const { return m_doc; }
    quint16 port() const;
    quint64 revision() const { return m_rev; }
    struct Peer {
        int id = 0;
        QString name, role;
        QJsonObject presence;
    };
    // The others in the session (for a host: who joined; for an editor: the host and the other editors).
    std::vector<Peer> peers() const;
    QString myName() const { return m_myName; }
    void sendPresence(const QJsonObject &data);
    void sendChat(const QString &text);
    // An editor's Undo/Redo, and the History panel's jumps: done by the host, on the shared image.
    void requestHistory(bool redo);
    void requestHistoryJump(int index);
    // The shared image's history, each step with who made it (joined: the host's; it starts at index 0).
    struct Step {
        QString name, author, icon;
    };
    std::vector<Step> history() const;
    int historyIndex() const;

    // A tool is in the middle of an edit (a mouse drag): what comes in waits until it is done.
    std::function<bool()> busy;
    // The image is about to be replaced by one from the session: the tool in hand finishes (or drops) its work.
    std::function<void(Document *)> beforeReplace;

    // A key for authenticating: HMAC-SHA256(password, nonce) as hex.
    static QByteArray authCode(const QString &password, const QByteArray &nonce);
    // A state as the session carries it (layers as PNG, the selection's path), and back. `cache` (optional) keeps
    // the PNG of layers that did not change since, so that only what changed is compressed again.
    static QByteArray packState(const DocState &s, QHash<qint64, QByteArray> *cache = nullptr);
    static bool unpackState(const QByteArray &bytes, DocState &out, QString *error,
                            QHash<QByteArray, QImage> *cache = nullptr);

signals:
    void modeChanged();
    void peersChanged();
    void message(const QString &text);   // for the log and the status bar
    void joinedDocument(Document *doc);  // a guest's copy of the shared image, to show (the receiver may adopt it)
    void stateReplaced();                // an editor got the shared image
    void presenceChanged(int peer);
    void historyChanged();               // (joined: the host's history changed)
    void chat(const QString &from, const QString &text);

private:
    struct Conn;
    void attach(QIODevice *dev, bool tcp);
    void process(QIODevice *dev);
    void onLine(Conn &c, const QByteArray &line);
    void hostLine(Conn &c, const QJsonObject &o);
    void guestLine(const QJsonObject &o);
    void send(QIODevice *dev, const QJsonObject &o);
    void setDocument(Document *doc);
    void afterEdit(const QString &what);
    void flushNow();
    void broadcastState(const QString &what, int by);
    void notifySubscribers(const QString &what);
    void sendOwnCommit(const QString &what);
    void applyState(const QJsonObject &o);
    void drop(Conn *c);
    void retryAll();
    QJsonArray peerList(int except) const;
    QJsonObject stateEvent(const QString &what, int by);
    QJsonObject historyJson() const;
    void takeHistory(const QJsonObject &o);
    QByteArray pack();
    void tryPending();

    Api &m_api;
    QPointer<Document> m_doc;
    QPointer<Document> m_watched;
    std::unique_ptr<QLocalServer> m_local;
    QString m_localPath;
    std::unique_ptr<QTcpServer> m_tcp;
    std::map<QIODevice *, std::unique_ptr<Conn>> m_conns;
    QPointer<QTcpSocket> m_upstream;   // an editor's line to the host
    Mode m_mode = Off;
    QString m_password, m_myName;
    QString m_hostName, m_hostImage;     // (a guest: who hosts, and what, for the copy's title)
    quint64 m_rev = 0;
    int m_nextPeer = 1;
    int m_myId = 0;
    std::map<int, Peer> m_remotePeers;   // an editor's view of the others
    std::vector<Step> m_sharedHistory;   // an editor's copy of the host's history
    int m_sharedIndex = 0;
    bool m_applying = false;             // putting an image from the session in place (not an edit of ours)
    int m_pendingCommits = 0;            // an editor's changes the host has not answered yet
    QJsonObject m_queuedState;           // came in while a tool was busy, or while ours were unanswered
    std::vector<std::pair<int, QJsonObject>> m_queuedCommits;   // the host's, likewise
    QString m_flushWhat;
    int m_flushBy = 0;
    QTimer *m_flush = nullptr;
    QTimer *m_retry = nullptr;
    QHash<qint64, QByteArray> m_packCache;
    QHash<QByteArray, QImage> m_unpackCache;
};
