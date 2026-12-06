#pragma once

#include <QDialog>
#include <QImage>
#include <QVariantMap>
#include <QKeySequence>
#include <QTimer>
#include <functional>

class Document;
class MainWindow;

struct EffectParam {
    enum Type { Int, Double, Bool, Choice, Angle, Seed, Curve, Points };
    QString key;
    QString label;
    Type type = Int;
    double min = 0, max = 100, def = 0;
    int decimals = 0;
    QStringList choices;
    // preview-only parameter (e.g. "show the mask"): when set, the effect is applied for real with this value,
    // whatever the dialog was showing; the dialog still remembers the user's choice
    QVariant applyAs;
};

// the parameters an effect is applied with for real (preview-only ones replaced by their applyAs value)
struct EffectDef;
QVariantMap finalEffectValues(const EffectDef &def, QVariantMap values);

// src/dst are Format_ARGB32 (straight alpha), document sized. Only pixels inside roi need writing.
using EffectFn = std::function<void(const QImage &src, QImage &dst, const QRect &roi, const QVariantMap &p)>;

struct EffectDef {
    QString name;
    QString submenu;            // "" for adjustments, otherwise effect category
    QString icon;
    QKeySequence shortcut;
    bool adjustment = false;
    // the selection picks what the effect reads (passed as "_selection", Alpha8) instead of clipping its output
    bool selectionIsSource = false;
    // the effect gets the composite of the layers under the active one as "_below" (premultiplied)
    bool needsBelow = false;
    QVector<EffectParam> params;
    EffectFn apply;
};

const QVector<EffectDef> &effectRegistry();

// Applies an effect to the active layer of `doc`, honouring the selection (antialiased mask).
void runEffect(Document *doc, const EffectDef &def, const QVariantMap &params, const QImage &backup);

class AnchorMap;

class EffectDialog : public QDialog
{
    Q_OBJECT
public:
    EffectDialog(MainWindow *main, Document *doc, const EffectDef &def, const QVariantMap &initial, QWidget *parent);
    QVariantMap values() const { return m_values; }

protected:
    void done(int r) override;

private:
    void schedulePreview();
    void preview();

    MainWindow *m_main;
    Document *m_doc;
    const EffectDef &m_def;
    QVariantMap m_values;
    QImage m_backup;
    QTimer m_timer;
    bool m_final = false; // applying for real: preview-only parameters take their applyAs value
    AnchorMap *m_anchorMap = nullptr; // shows the live preview, so it is refreshed after each one
};

// Points parameter editor: the layer (as previewed) with markers the user places on it. Click adds a point, drag
// moves one, right-click removes it; wheel zooms around the cursor, middle-drag (or Ctrl+drag) pans. The value is
// {"size": image size, "points": [QPointF in image pixels]}, so points left over from another image are dropped.
class AnchorMap : public QWidget
{
    Q_OBJECT
public:
    explicit AnchorMap(QWidget *parent = nullptr);
    void setImage(const QImage &img);
    QVariant value() const;
    void setValue(const QVariant &v);
    void clear();
    QSize sizeHint() const override { return QSize(380, 300); }
    QSize minimumSizeHint() const override { return QSize(200, 160); }

signals:
    void changed();

protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void leaveEvent(QEvent *) override;

private:
    double scale() const;
    QPointF toWidget(const QPointF &img) const;
    QPointF toImage(const QPointF &wid) const;
    int pointAt(const QPointF &wid) const;
    QImage m_img, m_thumb;
    QVector<QPointF> m_pts;
    double m_zoom = 1;        // relative to fit-to-widget
    QPointF m_center;         // image point at the widget centre
    int m_drag = -1;
    bool m_pan = false, m_moved = false;
    QPointF m_last, m_hover{-1, -1};
};

// curve editor widget used by the Curves adjustment
class CurveEditor : public QWidget
{
    Q_OBJECT
public:
    explicit CurveEditor(QWidget *parent = nullptr);
    QVariantList points() const;
    void setPoints(const QVariantList &pts);
    QSize sizeHint() const override { return QSize(258, 258); }

signals:
    void changed();

protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;

private:
    QPointF toWidget(const QPointF &p) const;
    QPointF fromWidget(const QPointF &p) const;
    QVector<QPointF> m_pts;
    int m_drag = -1;
};

QVector<int> curveLut(const QVariantList &pts);
