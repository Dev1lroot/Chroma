// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - the command API: everything a script, an agent or a collaborator can ask of an image.
//
// A call is a method name and a JSON object of parameters; the answer is a JSON value, or an error.
// The same calls are reachable from:
//   * a running Chroma (session.h): its local socket, and the LAN session when one is hosted;
//   * JavaScript (script.eval): chroma.call("draw.rect", {...}), or chroma.draw.rect({...});
//   * tools/chroma-api, a command-line client (and Python module).
// API.md lists every method with its parameters (api.help gives the same list at run time).
//
// Every method that changes the image is one step in the History ("API: <method>"). Calls made between op.begin
// and op.commit, and everything one script.eval does, are a single step. A call that fails changes nothing.
// Coordinates are image pixels, (0,0) top left; layer 0 is the bottom one.
#pragma once

#include <QColor>
#include <QJsonObject>
#include <QJsonValue>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <functional>
#include <map>

class Document;

class Api
{
public:
    // `current`: the image calls work on (the window's current one); a session points it elsewhere (DocScope).
    explicit Api(std::function<Document *()> current);
    ~Api();

    // What a method does: answers a value, or fails with *error set (then what it changed is put back).
    using Fn = std::function<QJsonValue(const QJsonObject &params, QString *error)>;
    struct Method {
        QString params;          // short description of the parameters, e.g. "{rect:[x,y,w,h], color?}"
        QString doc;             // one line
        bool edits = false;      // changes the image: its own History step
        Fn fn;
        bool localOnly = false;  // reads or writes files, opens windows...: refused to remote callers (LAN peers)
        bool needsImage = true;  // fails with "no image open" when there is none
    };

    // Calls a method. On failure returns a null value and sets *error.
    QJsonValue call(const QString &method, const QJsonObject &params, QString *error);
    // A whole request {"id", "method", "params"}: answers {"id", "result"} or {"id", "error"}.
    QJsonObject handle(const QJsonObject &request);

    // More methods (the window adds those that need it: view.*, doc.open, session.*).
    void add(const QString &name, Method m);
    bool has(const QString &name) const { return m_methods.count(name) > 0; }
    QStringList names() const;
    const std::map<QString, Method> &methods() const { return m_methods; }

    // The image calls work on now.
    Document *doc() const;

    // Before an edit (the window finishes what the tool in hand is doing), and after one (it redraws).
    std::function<void(Document *)> beforeEdit;
    std::function<void(const QString &method)> onEdited;
    // The colours the window paints with (the effects' "primary" and "secondary"; the draw methods' default).
    std::function<QColor(bool primary)> paletteColor;

    // While a remote caller (a LAN peer) is answered: local-only methods are refused, also from scripts.
    bool remote() const { return m_remote; }
    struct RemoteScope {
        Api &a;
        bool was;
        explicit RemoteScope(Api &api) : a(api), was(api.m_remote) { a.m_remote = true; }
        ~RemoteScope() { a.m_remote = was; }
    };
    // Calls made meanwhile work on `doc` (a session's shared image), whatever the window shows.
    struct DocScope {
        Api &a;
        QPointer<Document> was;
        bool had;
        DocScope(Api &api, Document *doc) : a(api), was(api.m_override), had(api.m_hasOverride)
        {
            a.m_override = doc;
            a.m_hasOverride = true;
        }
        ~DocScope()
        {
            a.m_override = was;
            a.m_hasOverride = had;
        }
    };

    // Colours: "#rrggbb", "#rrggbbaa", a name ("red"), or [r, g, b, a?] (0-255).
    static bool toColor(const QJsonValue &v, QColor &out);

private:
    void addBuiltins();
    QJsonValue evalScript(const QString &code, QString *error);
    std::function<Document *()> m_current;
    QPointer<Document> m_override;
    bool m_hasOverride = false;
    std::map<QString, Method> m_methods;
    int m_depth = 0;              // edits running (a script's calls run inside it)
    int m_explicitOps = 0;        // op.begin without its op.commit yet
    QPointer<Document> m_opDoc;
    QString m_opName;
    bool m_remote = false;
};
