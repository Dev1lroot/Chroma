// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - the command API (see api.h and API.md).
#include "api.h"

#include "document.h"
#include "effects.h"
#include "icons.h"
#include "settings.h"
#include "tools.h"

#include <QBuffer>
#include <QFont>
#include <QImageReader>
#include <QJSEngine>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QPainterPath>

#include <cmath>

namespace {

constexpr int kMaxSide = 16384;   // an image a caller sends: no larger than this a side

// ---- JSON <-> values -------------------------------------------------------------------------------------------

bool toRect(const QJsonValue &v, QRectF &out)
{
    const QJsonArray a = v.toArray();
    if (a.size() != 4)
        return false;
    for (const auto &x : a)
        if (!x.isDouble() || !std::isfinite(x.toDouble()))
            return false;
    out = QRectF(a[0].toDouble(), a[1].toDouble(), a[2].toDouble(), a[3].toDouble()).normalized();
    return true;
}

QJsonArray fromRect(const QRectF &r) { return {r.x(), r.y(), r.width(), r.height()}; }

bool toPoints(const QJsonValue &v, QVector<QPointF> &out)
{
    if (!v.isArray())
        return false;
    for (const auto &p : v.toArray()) {
        const QJsonArray a = p.toArray();
        if (a.size() != 2 || !a[0].isDouble() || !a[1].isDouble())
            return false;
        const QPointF q(a[0].toDouble(), a[1].toDouble());
        if (!std::isfinite(q.x()) || !std::isfinite(q.y()))
            return false;
        out << q;
    }
    return true;
}

QString png(const QImage &img)
{
    QByteArray b;
    QBuffer buf(&b);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return QString::fromLatin1(b.toBase64());
}

// An image a caller sent as base64 (PNG, JPEG, ... whatever Qt reads), at most kMaxSide a side.
bool fromImageData(const QJsonValue &v, QImage &out, QString *err)
{
    QByteArray bytes = QByteArray::fromBase64(v.toString().toLatin1());
    QBuffer buf(&bytes);
    buf.open(QIODevice::ReadOnly);
    QImageReader r(&buf);
    const QSize s = r.size();
    if (s.isValid() && (s.width() > kMaxSide || s.height() > kMaxSide))
        return *err = QStringLiteral("image: at most %1 pixels a side").arg(kMaxSide), false;
    out = r.read();
    if (out.isNull())
        return *err = QStringLiteral("image: not an image (%1)").arg(r.errorString()), false;
    out = out.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    return true;
}

bool toBlend(const QString &name, BlendMode &out)
{
    auto norm = [](QString s) { return s.toLower().remove(' ').remove('-').remove('_'); };
    const QString n = norm(name);
    for (int i = 0; i < int(BlendMode::Count); ++i) {
        const BlendMode m = BlendMode(i);
        if (norm(blendModeName(m)) == n || blendModeSvgOp(m) == name || norm(blendModeSvgOp(m).section(':', 1)) == n)
            return out = m, true;
    }
    return false;
}

QJsonObject layerJson(const Document *d, int i)
{
    const Layer &l = d->layers()[i];
    return {{"index", i},
            {"name", l.name},
            {"visible", l.visible},
            {"opacity", l.opacity},
            {"blend", blendModeName(l.blend)},
            {"alphaMask", l.alphaMask},
            {"active", i == d->activeIndex()}};
}

// The layer a call means: params "layer" (an index), else the active one.
int layerOf(const Document *d, const QJsonObject &p, QString *err)
{
    if (!p.contains("layer") || p["layer"].isNull())
        return d->activeIndex();
    const int i = p["layer"].toInt(-1);
    if (i < 0 || i >= d->layerCount()) {
        *err = QStringLiteral("layer: 0 to %1").arg(d->layerCount() - 1);
        return -1;
    }
    return i;
}

// A selection shape from {rect} | {ellipse} | {polygon} | {polygons}.
bool toPath(const QJsonObject &p, QPainterPath &out, QString *err)
{
    QRectF r;
    QVector<QPointF> pts;
    if (p.contains("rect")) {
        if (!toRect(p["rect"], r))
            return *err = "rect: [x, y, width, height]", false;
        out.addRect(r);
    } else if (p.contains("ellipse")) {
        if (!toRect(p["ellipse"], r))
            return *err = "ellipse: [x, y, width, height] (its bounding box)", false;
        out.addEllipse(r);
    } else if (p.contains("polygon")) {
        if (!toPoints(p["polygon"], pts) || pts.size() < 3)
            return *err = "polygon: [[x, y], ...], three points at least", false;
        out.addPolygon(QPolygonF(pts));
        out.closeSubpath();
    } else if (p.contains("polygons")) {
        for (const auto &poly : p["polygons"].toArray()) {
            pts.clear();
            if (!toPoints(poly, pts) || pts.size() < 3)
                return *err = "polygons: [[[x, y], ...], ...]", false;
            out.addPolygon(QPolygonF(pts));
            out.closeSubpath();
        }
    } else {
        return *err = "one of rect, ellipse, polygon, polygons", false;
    }
    out.setFillRule(Qt::WindingFill);
    return true;
}

bool toSelectionMode(const QJsonValue &v, int &out, QString *err)
{
    static const std::map<QString, SelectionMode> modes{{"replace", SelectionMode::Replace},
                                                        {"add", SelectionMode::Union},
                                                        {"union", SelectionMode::Union},
                                                        {"subtract", SelectionMode::Exclude},
                                                        {"exclude", SelectionMode::Exclude},
                                                        {"intersect", SelectionMode::Intersect},
                                                        {"xor", SelectionMode::Xor}};
    auto it = modes.find(v.toString("replace").toLower());
    if (it == modes.end())
        return *err = "mode: replace, add, subtract, intersect or xor", false;
    out = int(it->second);
    return true;
}

const EffectDef *findEffect(const QString &name)
{
    auto norm = [](QString s) { return s.toLower().remove(' ').remove('-').remove('_').remove('.'); };
    const QString n = norm(name.section('/', -1));
    for (const EffectDef &d : effectRegistry())
        if (norm(d.name) == n)
            return &d;
    return nullptr;
}

QString paramType(EffectParam::Type t)
{
    switch (t) {
    case EffectParam::Int: return "int";
    case EffectParam::Double: return "number";
    case EffectParam::Bool: return "bool";
    case EffectParam::Choice: return "choice";
    case EffectParam::Angle: return "angle";
    case EffectParam::Seed: return "seed";
    case EffectParam::Curve: return "curve";
    case EffectParam::Points: return "points";
    }
    return "number";
}

QVariant defaultValue(const EffectParam &p)
{
    if (p.type == EffectParam::Curve)
        return QVariantList{QPointF(0, 0), QPointF(255, 255)};
    if (p.type == EffectParam::Points)
        return QVariantMap{{"size", QSize()}, {"points", QVariantList()}};
    if (p.type == EffectParam::Bool)
        return p.def != 0;
    return p.def;
}

bool effectValue(const EffectParam &p, const QJsonValue &v, const QSize &imageSize, QVariant &out, QString *err)
{
    switch (p.type) {
    case EffectParam::Bool:
        if (!v.isBool() && !v.isDouble())
            return *err = p.key + ": true or false", false;
        out = v.isBool() ? v.toBool() : v.toDouble() != 0;
        return true;
    case EffectParam::Choice: {
        if (v.isString()) {
            for (int i = 0; i < p.choices.size(); ++i)
                if (p.choices[i].compare(v.toString(), Qt::CaseInsensitive) == 0)
                    return out = i, true;
            return *err = p.key + ": one of " + p.choices.join(", "), false;
        }
        const int i = v.toInt(-1);
        if (i < 0 || i >= p.choices.size())
            return *err = QStringLiteral("%1: 0 to %2, or its name").arg(p.key).arg(p.choices.size() - 1), false;
        out = i;
        return true;
    }
    case EffectParam::Curve: {
        QVector<QPointF> pts;
        if (!toPoints(v, pts) || pts.size() < 2)
            return *err = p.key + ": [[in, out], ...] (0-255), two points at least", false;
        QVariantList l;
        for (const QPointF &q : pts)
            l << q;
        out = l;
        return true;
    }
    case EffectParam::Points: {
        QVector<QPointF> pts;
        if (!toPoints(v, pts))
            return *err = p.key + ": [[x, y], ...] in image pixels", false;
        QVariantList l;
        for (const QPointF &q : pts)
            l << q;
        out = QVariantMap{{"size", imageSize}, {"points", l}};
        return true;
    }
    default:
        if (!v.isDouble())
            return *err = p.key + ": a number", false;
        out = std::clamp(v.toDouble(), p.min, p.max);
        return true;
    }
}

} // namespace

// ---- the API ---------------------------------------------------------------------------------------------------

Api::Api(std::function<Document *()> current) : m_current(std::move(current)) { addBuiltins(); }
Api::~Api() = default;

void Api::add(const QString &name, Method m) { m_methods[name] = std::move(m); }

QStringList Api::names() const
{
    QStringList out;
    for (const auto &[n, m] : m_methods)
        out << n;
    return out;
}

Document *Api::doc() const
{
    if (m_hasOverride)
        return m_override;
    return m_current ? m_current() : nullptr;
}

bool Api::toColor(const QJsonValue &v, QColor &out)
{
    if (v.isString()) {
        QString s = v.toString().trimmed();
        if (s.startsWith('#') && (s.size() == 7 || s.size() == 9)) {
            bool ok = false;
            const uint x = s.mid(1).toUInt(&ok, 16);
            if (!ok)
                return false;
            out = s.size() == 7 ? QColor((x >> 16) & 255, (x >> 8) & 255, x & 255)
                                : QColor((x >> 24) & 255, (x >> 16) & 255, (x >> 8) & 255, x & 255);   // (CSS order)
            return true;
        }
        out = QColor::fromString(s);
        return out.isValid();
    }
    const QJsonArray a = v.toArray();
    if (a.size() < 3 || a.size() > 4)
        return false;
    auto c = [](const QJsonValue &x) { return std::clamp(x.toInt(), 0, 255); };
    out = QColor(c(a[0]), c(a[1]), c(a[2]), a.size() == 4 ? c(a[3]) : 255);
    return true;
}

QJsonValue Api::call(const QString &method, const QJsonObject &params, QString *error)
{
    QString dummy;
    if (!error)
        error = &dummy;
    error->clear();
    auto it = m_methods.find(method);
    if (it == m_methods.end()) {
        *error = QStringLiteral("unknown method \"%1\" (api.help lists them)").arg(method);
        return {};
    }
    const Method &m = it->second;
    if (m_remote && m.localOnly) {
        *error = QStringLiteral("%1 works on the host's computer (files, windows): not for remote callers").arg(method);
        return {};
    }
    Document *d = doc();
    if (m.needsImage && !d) {
        *error = QStringLiteral("no image open");
        return {};
    }
    if (!m.edits)
        return m.fn(params, error);
    if (m_depth == 0 && m_explicitOps == 0 && beforeEdit)
        beforeEdit(d);
    const DocState before = d->captureState();   // (cheap: the layers' pixels are shared until written)
    ++m_depth;
    QJsonValue r;
    try {
        r = m.fn(params, error);
    } catch (const std::exception &e) {
        *error = QStringLiteral("%1 failed: %2").arg(method, QString::fromUtf8(e.what()));
    }
    --m_depth;
    if (!error->isEmpty()) {
        d->restore(before);
        return {};
    }
    if (m_depth == 0 && m_explicitOps == 0)
        d->pushHistory(QStringLiteral("API: %1").arg(method), Icons::get("collab"));
    if (onEdited)
        onEdited(method);
    return r.isUndefined() ? QJsonValue(true) : r;
}

QJsonObject Api::handle(const QJsonObject &req)
{
    QJsonObject out;
    if (req.contains("id"))
        out["id"] = req["id"];
    QString err;
    const QJsonValue r = call(req["method"].toString(), req["params"].toObject(), &err);
    if (!err.isEmpty())
        out["error"] = err;
    else
        out["result"] = r.isUndefined() ? QJsonValue(QJsonValue::Null) : r;
    return out;
}

// ---- script.eval -----------------------------------------------------------------------------------------------

namespace {
// What scripts see as `chroma`: chroma.call(method, params) and, per group, chroma.draw.rect(params) ...
class ScriptBridge : public QObject
{
    Q_OBJECT
public:
    ScriptBridge(Api &api, QJSEngine &js) : m_api(api), m_js(js) {}
    Q_INVOKABLE QJSValue call(const QString &method, const QJSValue &params)
    {
        const QJsonObject p = QJsonObject::fromVariantMap(params.toVariant().toMap());
        QString err;
        if (method.startsWith("script."))
            err = "scripts cannot run scripts";
        const QJsonValue r = err.isEmpty() ? m_api.call(method, p, &err) : QJsonValue();
        if (!err.isEmpty()) {
            m_js.throwError(method + ": " + err);
            return {};
        }
        return m_js.toScriptValue(r.toVariant());
    }
    Q_INVOKABLE void log(const QString &s) { out << s; }
    QStringList out;

private:
    Api &m_api;
    QJSEngine &m_js;
};
} // namespace

QJsonValue Api::evalScript(const QString &code, QString *error)
{
    QJSEngine js;
    js.installExtensions(QJSEngine::ConsoleExtension);
    ScriptBridge bridge(*this, js);
    js.globalObject().setProperty("__chroma", js.newQObject(&bridge));
    // chroma.<group>.<fn>(params) for every method; log(...) collects output for the answer.
    QStringList groups;
    QString setup = "var chroma = { call: function (m, p) { return __chroma.call(m, p || {}); } };\n"
                    "function log() { __chroma.log(Array.prototype.map.call(arguments, function (a) {"
                    " return typeof a === 'string' ? a : JSON.stringify(a); }).join(' ')); }\n";
    for (const auto &[name, m] : m_methods) {
        const int dot = name.indexOf('.');
        if (dot < 0 || name.startsWith("script."))
            continue;
        const QString g = name.left(dot), f = name.mid(dot + 1);
        if (!groups.contains(g)) {
            groups << g;
            setup += QStringLiteral("chroma[\"%1\"] = {};\n").arg(g);
        }
        setup += QStringLiteral("chroma[\"%1\"][\"%2\"] = function (p) { return chroma.call(\"%3\", p); };\n").arg(g, f, name);
    }
    js.evaluate(setup);
    const QJSValue r = js.evaluate(code, QStringLiteral("script"));
    if (r.isError()) {
        *error = QStringLiteral("%1 (line %2)").arg(r.toString()).arg(r.property("lineNumber").toInt());
        return {};
    }
    QJsonObject out;
    out["value"] = r.isUndefined() ? QJsonValue(QJsonValue::Null) : QJsonValue::fromVariant(r.toVariant());
    out["log"] = QJsonArray::fromStringList(bridge.out);
    return out;
}

// ---- the methods -----------------------------------------------------------------------------------------------

void Api::addBuiltins()
{
    auto ro = [this](const QString &n, const QString &params, const QString &doc, Fn fn) {
        add(n, {params, doc, false, std::move(fn)});
    };
    auto ed = [this](const QString &n, const QString &params, const QString &doc, Fn fn) {
        add(n, {params, doc, true, std::move(fn)});
    };
    auto color = [this](const QJsonObject &p, const char *key, bool primary, QColor &out, QString *err) {
        if (!p.contains(key)) {
            out = paletteColor ? paletteColor(primary) : QColor(primary ? Qt::black : Qt::white);
            return true;
        }
        if (!toColor(p[key], out))
            return *err = QStringLiteral("%1: \"#rrggbb\", \"#rrggbbaa\", a colour name or [r, g, b, a]").arg(key), false;
        return true;
    };

    // -- api
    add("api.help", {"{}", "Every method: its parameters and what it does.", false,
                     [this](const QJsonObject &, QString *) {
                         QJsonArray a;
                         for (const auto &[n, m] : m_methods)
                             a.append(QJsonObject{{"method", n}, {"params", m.params}, {"doc", m.doc}, {"edits", m.edits}});
                         return QJsonValue(a);
                     },
                     false, false});
    add("api.version", {"{}", "The protocol version and the application.", false,
                        [](const QJsonObject &, QString *) {
                            return QJsonValue(QJsonObject{{"protocol", 1}, {"app", "Chroma"}});
                        },
                        false, false});

    // -- doc
    ro("doc.info", "{}", "Size, layers, file, selection and what Undo and Redo would do.", [this](const QJsonObject &, QString *) {
        Document *d = doc();
        const auto &h = d->history();
        const int i = d->historyIndex();
        QJsonObject o{{"width", d->width()},
                      {"height", d->height()},
                      {"dpi", d->dpi},
                      {"layers", d->layerCount()},
                      {"activeLayer", d->activeIndex()},
                      {"name", d->displayName()},
                      {"file", d->filePath},
                      {"modified", d->isDirty()},
                      {"selection", d->hasSelection() ? QJsonValue(fromRect(d->selectionBounds())) : QJsonValue()},
                      {"undo", i > 0 ? h[i].name : QString()},
                      {"redo", i + 1 < h.size() ? h[i + 1].name : QString()}};
        return QJsonValue(o);
    });

    // -- history
    auto navigate = [this](Document *d) {
        if (beforeEdit)
            beforeEdit(d);
    };
    ro("history.undo", "{}", "Undoes the last step.", [this, navigate](const QJsonObject &, QString *err) {
        if (m_explicitOps)
            return *err = "an op is open (op.commit or op.cancel first)", QJsonValue();
        navigate(doc());
        const bool can = doc()->canUndo();
        doc()->undo();
        return QJsonValue(can);
    });
    ro("history.redo", "{}", "Redoes the last undone step.", [this, navigate](const QJsonObject &, QString *err) {
        if (m_explicitOps)
            return *err = "an op is open (op.commit or op.cancel first)", QJsonValue();
        navigate(doc());
        const bool can = doc()->canRedo();
        doc()->redo();
        return QJsonValue(can);
    });
    ro("history.list", "{}",
       "Every step, oldest first: {steps: [{name, author}], index} (index: the current step; the ones after it are undone).",
       [this](const QJsonObject &, QString *) {
           QJsonArray steps;
           for (const HistoryItem &h : doc()->history())
               steps.append(QJsonObject{{"name", h.name}, {"author", h.author}});
           return QJsonValue(QJsonObject{{"steps", steps}, {"index", doc()->historyIndex()}});
       });
    ro("history.jump", "{index}", "Goes back or forward to that step (0: the start).", [this, navigate](const QJsonObject &p, QString *err) {
        if (m_explicitOps)
            return *err = "an op is open (op.commit or op.cancel first)", QJsonValue();
        const int i = p["index"].toInt(-1);
        if (i < 0 || i >= doc()->history().size())
            return *err = QStringLiteral("index: 0 to %1").arg(doc()->history().size() - 1), QJsonValue();
        navigate(doc());
        doc()->jumpTo(i);
        return QJsonValue(true);
    });

    // -- op (several calls, one step)
    ro("op.begin", "{name}", "Starts one History step that the calls until op.commit share.", [this](const QJsonObject &p, QString *err) {
        if (m_explicitOps == 0) {
            if (beforeEdit)
                beforeEdit(doc());
            m_opDoc = doc();
            m_opName = p["name"].toString("API").left(120);
        } else if (m_opDoc != doc()) {
            return *err = "an op is open on another image", QJsonValue();
        }
        ++m_explicitOps;
        return QJsonValue(true);
    });
    add("op.commit", {"{}", "Ends the step op.begin started.", false, [this](const QJsonObject &, QString *err) {
                          if (m_explicitOps <= 0)
                              return *err = "no op.begin", QJsonValue();
                          if (--m_explicitOps == 0 && m_opDoc) {
                              m_opDoc->pushHistory(m_opName, Icons::get("collab"));
                              if (onEdited)
                                  onEdited("op.commit");
                          }
                          return QJsonValue(true);
                      },
                      false, false});
    add("op.cancel", {"{}", "Throws away everything since op.begin.", false, [this](const QJsonObject &, QString *err) {
                          if (m_explicitOps <= 0)
                              return *err = "no op.begin", QJsonValue();
                          if (--m_explicitOps == 0 && m_opDoc)
                              m_opDoc->revertToCurrent();
                          return QJsonValue(true);
                      },
                      false, false});

    // -- image
    ro("image.get", "{maxSide?, rect?:[x,y,w,h]}", "The flattened image as base64 PNG: {png, width, height}.",
       [this](const QJsonObject &p, QString *err) {
           QImage img = doc()->flattened();
           if (p.contains("rect")) {
               QRectF r;
               if (!toRect(p["rect"], r))
                   return *err = "rect: [x, y, width, height]", QJsonValue();
               img = img.copy(r.toAlignedRect());
           }
           const int m = p["maxSide"].toInt(0);
           if (m > 0 && (img.width() > m || img.height() > m))
               img = img.scaled(m, m, Qt::KeepAspectRatio, Qt::SmoothTransformation);
           return QJsonValue(QJsonObject{{"png", png(img)}, {"width", img.width()}, {"height", img.height()}});
       });
    ed("image.resize", "{width, height, resample?: smooth|nearest}", "Resizes the image (every layer).",
       [this](const QJsonObject &p, QString *err) {
           Document *d = doc();
           const QSize ns(p["width"].toInt(), p["height"].toInt());
           if (ns.width() < 1 || ns.height() < 1 || ns.width() > kMaxSide || ns.height() > kMaxSide)
               return *err = QStringLiteral("width, height: 1 to %1").arg(kMaxSide), QJsonValue();
           const auto mode = p["resample"].toString() == "nearest" ? Qt::FastTransformation : Qt::SmoothTransformation;
           QVector<Layer> layers = d->layers();
           for (Layer &l : layers)
               l.image = l.image.scaled(ns, Qt::IgnoreAspectRatio, mode).convertToFormat(QImage::Format_ARGB32_Premultiplied);
           d->clearSelection();
           d->setLayers(layers, ns, d->activeIndex());
           return QJsonValue(true);
       });
    ed("image.canvasSize", "{width, height, anchor?: center|top|bottom|left|right|topleft|..., background?}",
       "Changes the canvas size, keeping the pixels where the anchor says; new background pixels get `background` "
       "(default: the secondary colour) on the bottom layer, transparent on the others.",
       [this, color](const QJsonObject &p, QString *err) {
           Document *d = doc();
           const QSize ns(p["width"].toInt(), p["height"].toInt());
           if (ns.width() < 1 || ns.height() < 1 || ns.width() > kMaxSide || ns.height() > kMaxSide)
               return *err = QStringLiteral("width, height: 1 to %1").arg(kMaxSide), QJsonValue();
           QColor bg;
           if (!color(p, "background", false, bg, err))
               return QJsonValue();
           const QString a = p["anchor"].toString("center").toLower();
           const int dx = a.contains("left") ? 0 : a.contains("right") ? ns.width() - d->width() : (ns.width() - d->width()) / 2;
           const int dy = a.contains("top") ? 0 : a.contains("bottom") ? ns.height() - d->height() : (ns.height() - d->height()) / 2;
           QVector<Layer> layers = d->layers();
           for (int i = 0; i < layers.size(); ++i) {
               QImage n(ns, QImage::Format_ARGB32_Premultiplied);
               n.fill(i == 0 ? bg : QColor(Qt::transparent));
               QPainter q(&n);
               q.setCompositionMode(QPainter::CompositionMode_Source);
               q.drawImage(dx, dy, layers[i].image);
               q.end();
               layers[i].image = n;
           }
           const QPainterPath sel = d->hasSelection() ? d->selection().translated(dx, dy) : QPainterPath();
           d->setLayers(layers, ns, d->activeIndex());
           if (sel.isEmpty())
               d->clearSelection();
           else
               d->setSelection(sel);
           return QJsonValue(true);
       });
    ed("image.crop", "{rect?:[x,y,w,h]}", "Crops to the rectangle (default: the selection's bounds).", [this](const QJsonObject &p, QString *err) {
        Document *d = doc();
        QRectF rf = d->selectionBounds();
        if (p.contains("rect") && !toRect(p["rect"], rf))
            return *err = "rect: [x, y, width, height]", QJsonValue();
        const QRect r = rf.toAlignedRect().intersected(d->rect());
        if (r.isEmpty())
            return *err = "nothing of the image is in that rectangle", QJsonValue();
        QVector<Layer> layers = d->layers();
        for (Layer &l : layers)
            l.image = l.image.copy(r);
        d->clearSelection();
        d->setLayers(layers, r.size(), d->activeIndex());
        return QJsonValue(true);
    });
    auto transformAll = [this](const QTransform &t, const QSize &ns) {
        Document *d = doc();
        QVector<Layer> layers = d->layers();
        for (Layer &l : layers)
            l.image = l.image.transformed(t).convertToFormat(QImage::Format_ARGB32_Premultiplied);
        QPainterPath sel;
        if (d->hasSelection()) {
            const QRectF mapped = t.mapRect(QRectF(d->rect()));
            sel = (t * QTransform::fromTranslate(-mapped.left(), -mapped.top())).map(d->selection());
        }
        d->setLayers(layers, ns, d->activeIndex());
        if (sel.isEmpty())
            d->clearSelection();
        else
            d->setSelection(sel);
    };
    ed("image.flip", "{direction: horizontal|vertical}", "Flips the whole image.", [this, transformAll](const QJsonObject &p, QString *err) {
        const QString dir = p["direction"].toString().toLower();
        if (dir != "horizontal" && dir != "vertical")
            return *err = "direction: horizontal or vertical", QJsonValue();
        transformAll(dir == "horizontal" ? QTransform().scale(-1, 1) : QTransform().scale(1, -1), doc()->size());
        return QJsonValue(true);
    });
    ed("image.rotate", "{angle: 90|180|270|-90}", "Rotates the whole image clockwise.", [this, transformAll](const QJsonObject &p, QString *err) {
        const int a = ((p["angle"].toInt() % 360) + 360) % 360;
        if (a != 90 && a != 180 && a != 270)
            return *err = "angle: 90, 180 or 270 (or -90)", QJsonValue();
        transformAll(QTransform().rotate(a), a == 180 ? doc()->size() : doc()->size().transposed());
        return QJsonValue(true);
    });
    ed("image.flatten", "{}", "Merges every layer into one.", [this](const QJsonObject &, QString *) {
        Document *d = doc();
        Layer l;
        l.image = d->flattened();
        l.name = d->layer(0).name;
        d->setLayers({l}, d->size(), 0);
        return QJsonValue(true);
    });

    // -- layers
    ro("layer.list", "{}", "Every layer, bottom first: {index, name, visible, opacity (0-255), blend, alphaMask, active}.",
       [this](const QJsonObject &, QString *) {
           QJsonArray a;
           for (int i = 0; i < doc()->layerCount(); ++i)
               a.append(layerJson(doc(), i));
           return QJsonValue(a);
       });
    ro("layer.select", "{layer}", "Makes that layer the active one (what tools and effects work on).", [this](const QJsonObject &p, QString *err) {
        const int i = layerOf(doc(), p, err);
        if (i < 0)
            return QJsonValue();
        doc()->setActiveIndex(i);
        return QJsonValue(i);
    });
    ed("layer.add", "{name?, at?, image?: base64, x?, y?}",
       "Adds a layer (above the active one, or at index `at`), empty or with an image placed at x, y; answers its index.",
       [this](const QJsonObject &p, QString *err) {
           Document *d = doc();
           QVector<Layer> layers = d->layers();
           Layer l;
           l.image = d->blankLayerImage();
           l.name = p.contains("name") ? p["name"].toString().left(200) : d->nextLayerName();
           if (p.contains("image")) {
               QImage img;
               if (!fromImageData(p["image"], img, err))
                   return QJsonValue();
               QPainter q(&l.image);
               q.drawImage(QPointF(p["x"].toDouble(), p["y"].toDouble()), img);
           }
           const int at = p.contains("at") ? std::clamp(p["at"].toInt(), 0, int(layers.size())) : d->activeIndex() + 1;
           layers.insert(at, l);
           d->setLayers(layers, d->size(), at);
           return QJsonValue(at);
       });
    ed("layer.delete", "{layer?}", "Deletes a layer (not the last one).", [this](const QJsonObject &p, QString *err) {
        Document *d = doc();
        const int i = layerOf(d, p, err);
        if (i < 0)
            return QJsonValue();
        if (d->layerCount() < 2)
            return *err = "an image keeps one layer at least", QJsonValue();
        QVector<Layer> layers = d->layers();
        layers.remove(i);
        d->setLayers(layers, d->size(), std::clamp(d->activeIndex() > i ? d->activeIndex() - 1 : d->activeIndex(), 0, int(layers.size()) - 1));
        return QJsonValue(true);
    });
    ed("layer.duplicate", "{layer?}", "Duplicates a layer; answers the copy's index.", [this](const QJsonObject &p, QString *err) {
        Document *d = doc();
        const int i = layerOf(d, p, err);
        if (i < 0)
            return QJsonValue();
        QVector<Layer> layers = d->layers();
        Layer l = layers[i];
        l.name = QObject::tr("%1 copy").arg(l.name);
        layers.insert(i + 1, l);
        d->setLayers(layers, d->size(), i + 1);
        return QJsonValue(i + 1);
    });
    ed("layer.move", "{layer?, to}", "Moves a layer to another index.", [this](const QJsonObject &p, QString *err) {
        Document *d = doc();
        const int i = layerOf(d, p, err);
        if (i < 0)
            return QJsonValue();
        const int to = p["to"].toInt(-1);
        if (to < 0 || to >= d->layerCount())
            return *err = QStringLiteral("to: 0 to %1").arg(d->layerCount() - 1), QJsonValue();
        QVector<Layer> layers = d->layers();
        layers.move(i, to);
        d->setLayers(layers, d->size(), to);
        return QJsonValue(to);
    });
    ed("layer.merge", "{layer?}", "Merges a layer into the one below it.", [this](const QJsonObject &p, QString *err) {
        Document *d = doc();
        const int i = layerOf(d, p, err);
        if (i < 0)
            return QJsonValue();
        if (i < 1)
            return *err = "the bottom layer has nothing below it", QJsonValue();
        QVector<Layer> layers = d->layers();
        if (layers[i - 1].alphaMask) {
            Layer merged = maskedLayer(layers[i], layers[i - 1], d->rect());
            merged.name = layers[i - 1].name;
            layers[i - 1] = merged;
        } else if (i > 1 && layers[i - 2].alphaMask) {
            blendLayer(layers[i - 1].image, maskedLayer(layers[i], layers[i - 2], d->rect()), d->rect());
        } else {
            blendLayer(layers[i - 1].image, layers[i], d->rect());
        }
        layers.remove(i);
        d->setLayers(layers, d->size(), i - 1);
        return QJsonValue(true);
    });
    ed("layer.set", "{layer?, name?, visible?, opacity? (0-255), blend?, alphaMask?}",
       "Changes a layer's properties. blend: Normal, Multiply, Additive, Color Burn, Color Dodge, Reflect, Glow, Overlay, "
       "Difference, Negation, Lighten, Darken, Screen, Xor.",
       [this](const QJsonObject &p, QString *err) {
           Document *d = doc();
           const int i = layerOf(d, p, err);
           if (i < 0)
               return QJsonValue();
           Layer &l = d->layer(i);
           if (p.contains("blend")) {
               BlendMode m;
               if (!toBlend(p["blend"].toString(), m))
                   return *err = "blend: a blend mode's name (layer.set's help lists them)", QJsonValue();
               l.blend = m;
           }
           if (p.contains("name"))
               l.name = p["name"].toString().left(200);
           if (p.contains("visible"))
               l.visible = p["visible"].toBool();
           if (p.contains("opacity"))
               l.opacity = std::clamp(p["opacity"].toInt(), 0, 255);
           if (p.contains("alphaMask"))
               l.alphaMask = p["alphaMask"].toBool();
           d->notifyStructureChanged();
           return QJsonValue(layerJson(d, i));
       });
    ro("layer.get", "{layer?, rect?:[x,y,w,h]}", "A layer's pixels as base64 PNG: {png, width, height}.", [this](const QJsonObject &p, QString *err) {
        Document *d = doc();
        const int i = layerOf(d, p, err);
        if (i < 0)
            return QJsonValue();
        QImage img = d->layers()[i].image;
        if (p.contains("rect")) {
            QRectF r;
            if (!toRect(p["rect"], r))
                return *err = "rect: [x, y, width, height]", QJsonValue();
            img = img.copy(r.toAlignedRect());
        }
        return QJsonValue(QJsonObject{{"png", png(img.convertToFormat(QImage::Format_ARGB32))}, {"width", img.width()}, {"height", img.height()}});
    });
    ed("layer.put", "{image: base64, layer?, x?, y?, mode?: over|replace}",
       "Draws an image onto a layer at x, y: blended over what is there, or replacing it (transparency included).",
       [this](const QJsonObject &p, QString *err) {
           Document *d = doc();
           const int i = layerOf(d, p, err);
           if (i < 0)
               return QJsonValue();
           QImage img;
           if (!fromImageData(p["image"], img, err))
               return QJsonValue();
           const QPointF at(p["x"].toDouble(), p["y"].toDouble());
           QPainter q(&d->layer(i).image);
           if (p["mode"].toString() == "replace")
               q.setCompositionMode(QPainter::CompositionMode_Source);
           q.drawImage(at, img);
           q.end();
           d->invalidate(QRectF(at, img.size()).toAlignedRect());
           return QJsonValue(true);
       });

    // -- selection
    ro("selection.get", "{}", "The selection: {bounds: [x,y,w,h], polygons: [[[x,y], ...], ...]}, or null when there is none.",
       [this](const QJsonObject &, QString *) {
           Document *d = doc();
           if (!d->hasSelection())
               return QJsonValue();
           QJsonArray polys;
           for (const QPolygonF &poly : d->selection().toFillPolygons()) {
               QJsonArray pts;
               for (const QPointF &q : poly)
                   pts.append(QJsonArray{q.x(), q.y()});
               polys.append(pts);
           }
           return QJsonValue(QJsonObject{{"bounds", fromRect(d->selectionBounds())}, {"polygons", polys}});
       });
    ed("selection.set", "{rect | ellipse | polygon | polygons, mode?: replace|add|subtract|intersect|xor}",
       "Selects a shape (rect and ellipse: [x,y,w,h]; polygon: [[x,y], ...]), or combines it with the selection.",
       [this](const QJsonObject &p, QString *err) {
           Document *d = doc();
           QPainterPath path;
           int mode = 0;
           if (!toPath(p, path, err) || !toSelectionMode(p["mode"], mode, err))
               return QJsonValue();
           const QPainterPath s = combineSelection(d->selection(), d->hasSelection(), path, mode);
           if (s.isEmpty())
               d->clearSelection();
           else
               d->setSelection(s);
           return QJsonValue(d->hasSelection() ? QJsonValue(fromRect(d->selectionBounds())) : QJsonValue());
       });
    ed("selection.all", "{}", "Selects the whole image.", [this](const QJsonObject &, QString *) {
        QPainterPath all;
        all.addRect(doc()->rect());
        doc()->setSelection(all);
        return QJsonValue(true);
    });
    ed("selection.clear", "{}", "Deselects.", [this](const QJsonObject &, QString *) {
        doc()->clearSelection();
        return QJsonValue(true);
    });
    ed("selection.invert", "{}", "Selects what is not selected.", [this](const QJsonObject &, QString *) {
        Document *d = doc();
        QPainterPath all;
        all.addRect(d->rect());
        d->setSelection(d->hasSelection() ? all.subtracted(d->selection()) : all);
        return QJsonValue(true);
    });

    // -- draw (on a layer, inside the selection unless clip is false)
    // Paints with `draw` on the layer the params name, clipped to the selection; the dirty area is redrawn.
    auto paint = [this](const QJsonObject &p, QString *err, const std::function<QRectF(QPainter &)> &draw) {
        Document *d = doc();
        const int i = layerOf(d, p, err);
        if (i < 0)
            return QJsonValue();
        QPainter q(&d->layer(i).image);
        q.setRenderHint(QPainter::Antialiasing, p["antialias"].toBool(true));
        q.setRenderHint(QPainter::TextAntialiasing, p["antialias"].toBool(true));
        if (p["clip"].toBool(true))
            d->clipToSelection(q);
        const QRectF dirty = draw(q);
        q.end();
        d->invalidate(dirty.toAlignedRect().adjusted(-2, -2, 2, 2));
        return QJsonValue(true);
    };
    // A shape: filled with `color` (style fill, the default), outlined with it (outline), or both (fill: `fillColor`,
    // default the secondary colour).
    auto shape = [this, paint, color](const QJsonObject &p, QString *err, const QPainterPath &path) {
        QColor c, fc;
        if (!color(p, "color", true, c, err) || !color(p, "fillColor", false, fc, err))
            return QJsonValue();
        const QString style = p["style"].toString("fill");
        if (style != "fill" && style != "outline" && style != "both")
            return *err = "style: fill, outline or both", QJsonValue();
        const double w = std::clamp(p["lineWidth"].toDouble(2), 0.1, 1000.0);
        return paint(p, err, [&](QPainter &q) {
            if (style == "fill")
                q.fillPath(path, c);
            if (style == "both")
                q.fillPath(path, fc);
            if (style != "fill")
                q.strokePath(path, QPen(c, w, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            return path.boundingRect().adjusted(-w, -w, w, w);
        });
    };
    const QString shapeParams = "color?, style?: fill|outline|both, fillColor?, lineWidth?=2, layer?, antialias?=true, clip?=true";
    ed("draw.rect", "{rect:[x,y,w,h], " + shapeParams + "}", "Draws a rectangle.", [shape](const QJsonObject &p, QString *err) {
        QRectF r;
        if (!toRect(p["rect"], r))
            return *err = "rect: [x, y, width, height]", QJsonValue();
        QPainterPath path;
        path.addRect(r);
        return shape(p, err, path);
    });
    ed("draw.ellipse", "{rect:[x,y,w,h], " + shapeParams + "}", "Draws an ellipse inside the rectangle.", [shape](const QJsonObject &p, QString *err) {
        QRectF r;
        if (!toRect(p["rect"], r))
            return *err = "rect: [x, y, width, height]", QJsonValue();
        QPainterPath path;
        path.addEllipse(r);
        return shape(p, err, path);
    });
    ed("draw.polygon", "{points:[[x,y], ...], " + shapeParams + "}", "Draws a closed polygon.", [shape](const QJsonObject &p, QString *err) {
        QVector<QPointF> pts;
        if (!toPoints(p["points"], pts) || pts.size() < 3)
            return *err = "points: [[x, y], ...], three at least", QJsonValue();
        QPainterPath path;
        path.addPolygon(QPolygonF(pts));
        path.closeSubpath();
        return shape(p, err, path);
    });
    ed("draw.line", "{points:[[x,y], ...], color?, lineWidth?=2, layer?, antialias?, clip?}", "Draws a line through the points.",
       [paint, color](const QJsonObject &p, QString *err) {
           QVector<QPointF> pts;
           if (!toPoints(p["points"], pts) || pts.size() < 2)
               return *err = "points: [[x, y], ...], two at least", QJsonValue();
           QColor c;
           if (!color(p, "color", true, c, err))
               return QJsonValue();
           const double w = std::clamp(p["lineWidth"].toDouble(2), 0.1, 1000.0);
           return paint(p, err, [&](QPainter &q) {
               q.setPen(QPen(c, w, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
               q.drawPolyline(QPolygonF(pts));
               return QPolygonF(pts).boundingRect().adjusted(-w, -w, w, w);
           });
       });
    ed("draw.text",
       "{text, x, y, size?=24 (px), font?, bold?, italic?, underline?, strike?, align?: left|center|right, spacing?=0, "
       "warp?: none|arc|circle|wave|curve, bend?=50, flip?, center?:[x,y], radius?, angle?=-90, curve?:[[x,y] x4], color?, layer?, antialias?, clip?}",
       "Writes text; x, y is its top left corner (the top centre / right for align). warp lays it along a path: arc and wave bend "
       "it by `bend` (-100..100); circle runs it round `center` at `radius`, centred at `angle` degrees (-90 = top); curve "
       "follows the cubic Bezier `curve`. flip hangs it under the path (on a circle it then runs anticlockwise).",
       [paint, color](const QJsonObject &p, QString *err) {
           const QString text = p["text"].toString();
           if (text.isEmpty())
               return *err = "text", QJsonValue();
           QColor c;
           if (!color(p, "color", true, c, err))
               return QJsonValue();
           QFont f(p["font"].toString(QFont().family()));
           f.setPixelSize(std::clamp(p["size"].toInt(24), 1, 4000));
           f.setBold(p["bold"].toBool());
           f.setItalic(p["italic"].toBool());
           f.setUnderline(p["underline"].toBool());
           f.setStrikeOut(p["strike"].toBool());
           if (p["spacing"].toDouble() != 0)
               f.setLetterSpacing(QFont::AbsoluteSpacing, std::clamp(p["spacing"].toDouble(), -1000.0, 1000.0));
           static const QStringList aligns = {"left", "center", "right"}, warps = {"none", "arc", "circle", "wave", "curve"};
           const int align = aligns.indexOf(p["align"].toString("left"));
           if (align < 0)
               return *err = "align: left, center or right", QJsonValue();
           TextWarp w;
           w.mode = warps.indexOf(p["warp"].toString("none"));
           if (w.mode < 0)
               return *err = "warp: none, arc, circle, wave or curve", QJsonValue();
           w.bend = std::clamp(p["bend"].toDouble(50), -100.0, 100.0);
           w.flip = p["flip"].toBool();
           const QPointF xy(p["x"].toDouble(), p["y"].toDouble());
           if (w.mode == TextWarp::Circle) {
               QVector<QPointF> ctr;
               if (p.contains("center") && (!toPoints(QJsonArray{p["center"]}, ctr) || ctr.size() != 1))
                   return *err = "center: [x, y]", QJsonValue();
               w.center = ctr.isEmpty() ? xy : ctr[0];
               w.radius = std::clamp(p["radius"].toDouble(100), 1.0, 1e6);
               w.angle = p["angle"].toDouble(-90);
           } else if (w.mode == TextWarp::Curve) {
               QVector<QPointF> pts;
               if (!toPoints(p["curve"], pts) || pts.size() != 4)
                   return *err = "curve: four points [[x, y], ...] (start, control, control, end)", QJsonValue();
               for (int i = 0; i < 4; ++i)
                   w.ctrl[i] = pts[i];
           }
           const QPainterPath path = TextLayoutPath(text.split('\n'), f, align, xy, w).path();
           return paint(p, err, [&](QPainter &q) {
               q.fillPath(path, c);
               return path.boundingRect();
           });
       });
    ed("draw.fill", "{color?, layer?}", "Fills the selection (or the whole layer) with a colour.", [this, paint, color](const QJsonObject &p, QString *err) {
        QColor c;
        if (!color(p, "color", true, c, err))
            return QJsonValue();
        const QPainterPath area = doc()->selectionOrAll();
        return paint(p, err, [&](QPainter &q) {
            q.fillPath(area, c);
            return area.boundingRect();
        });
    });
    ed("draw.erase", "{layer?}", "Makes the selection (or the whole layer) transparent.", [this, paint](const QJsonObject &p, QString *err) {
        const QPainterPath area = doc()->selectionOrAll();
        return paint(p, err, [&](QPainter &q) {
            q.setCompositionMode(QPainter::CompositionMode_Clear);
            q.fillPath(area, Qt::black);
            return area.boundingRect();
        });
    });

    // -- effects and adjustments (the menus' own, on a layer, inside the selection)
    ro("effect.list", "{}", "Every adjustment and effect, with its parameters {key, label, type, min, max, default, choices}.",
       [](const QJsonObject &, QString *) {
           QJsonArray a;
           for (const EffectDef &d : effectRegistry()) {
               QJsonArray ps;
               for (const EffectParam &p : d.params) {
                   QJsonObject o{{"key", p.key}, {"label", p.label}, {"type", paramType(p.type)}};
                   if (p.type != EffectParam::Curve && p.type != EffectParam::Points) {
                       o["min"] = p.min;
                       o["max"] = p.max;
                       o["default"] = p.type == EffectParam::Bool ? QJsonValue(p.def != 0) : QJsonValue(p.def);
                   }
                   if (!p.choices.isEmpty())
                       o["choices"] = QJsonArray::fromStringList(p.choices);
                   ps.append(o);
               }
               a.append(QJsonObject{{"name", d.name},
                                    {"category", d.adjustment ? QStringLiteral("Adjustments") : d.submenu},
                                    {"params", ps}});
           }
           return QJsonValue(a);
       });
    m_methods["effect.list"].needsImage = false;
    ed("effect.apply", "{name, params?: {key: value}, layer?}",
       "Applies an adjustment or effect as its menu item does (effect.list names them and their parameters; the ones "
       "not given keep their defaults). Curves: [[in, out], ...]; anchor points: [[x, y], ...]; choices: an index or the name.",
       [this](const QJsonObject &p, QString *err) {
           Document *d = doc();
           const EffectDef *def = findEffect(p["name"].toString());
           if (!def)
               return *err = QStringLiteral("no effect \"%1\" (effect.list names them)").arg(p["name"].toString()), QJsonValue();
           const int i = layerOf(d, p, err);
           if (i < 0)
               return QJsonValue();
           const QJsonObject given = p["params"].toObject();
           QVariantMap values;
           for (const EffectParam &ep : def->params) {
               values[ep.key] = defaultValue(ep);
               if (given.contains(ep.key) && !effectValue(ep, given[ep.key], d->size(), values[ep.key], err))
                   return QJsonValue();
           }
           for (const QString &k : given.keys())
               if (!values.contains(k))
                   return *err = QStringLiteral("%1 has no parameter \"%2\"").arg(def->name, k), QJsonValue();
           values["_primary"] = paletteColor ? paletteColor(true) : QColor(Qt::black);
           values["_secondary"] = paletteColor ? paletteColor(false) : QColor(Qt::white);
           const int was = d->activeIndex();
           d->setActiveIndex(i);
           runEffect(d, *def, finalEffectValues(*def, values), d->activeImage());
           d->setActiveIndex(was);
           return QJsonValue(true);
       });

    // -- scripts
    add("script.eval", {"{code}",
                        "Runs JavaScript with chroma.<group>.<method>(params) (or chroma.call(method, params)); log(...) "
                        "is answered as {value, log}. Everything it changes is one History step; an exception undoes it.",
                        true, [this](const QJsonObject &p, QString *err) { return evalScript(p["code"].toString(), err); }});
}

#include "api.moc"
