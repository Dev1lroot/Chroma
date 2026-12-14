#pragma once

#include <QObject>
#include <QCursor>
#include <QIcon>
#include <QImage>
#include <QPainterPath>
#include <QTransform>
#include <QVector>
#include <QFont>

class MainWindow;
class Document;
class CanvasView;
class ToolSettings;
class ColorState;
class QPainter;
class QKeyEvent;

enum class ToolId {
    RectSelect, Move, Lasso, MoveSelection, EllipseSelect, Zoom, MagicWand, Pan,
    Bucket, Gradient, Brush, Eraser, Pencil, ColorPicker, CloneStamp, Recolor,
    Text, Line, Rectangle, Polygon, Ellipse, Freeform, Count
};

enum ToolOption : quint32 {
    OptBrushWidth = 1 << 0,
    OptAntialias = 1 << 1,
    OptAlphaBlend = 1 << 2,
    OptFill = 1 << 3,
    OptShapeType = 1 << 4,
    OptTolerance = 1 << 5,
    OptFloodMode = 1 << 6,
    OptSelectionMode = 1 << 7,
    OptGradient = 1 << 8,
    OptSampling = 1 << 9,
    OptFont = 1 << 10,
    OptLineStyle = 1 << 11,
    OptRadius = 1 << 12,            // corner rounding
    OptSides = 1 << 15,
    OptResample = 1 << 13,
    OptHardness = 1 << 14,
    OptTextWarp = 1 << 16,
};

struct ToolEvent {
    QPointF pos;                 // image coordinates (sub-pixel)
    QPointF viewPos;             // viewport coordinates
    Qt::MouseButton button = Qt::NoButton;
    Qt::MouseButtons buttons;
    Qt::KeyboardModifiers mods;
};

class Tool : public QObject
{
    Q_OBJECT
public:
    explicit Tool(MainWindow *m) : main(m) {}

    virtual ToolId id() const = 0;
    virtual QString name() const = 0;
    virtual QString iconName() const = 0;
    virtual QString helpText() const = 0;
    virtual QChar shortcut() const = 0;
    virtual quint32 options() const { return 0; }
    virtual QCursor cursor() const;

    virtual void activate() {}
    virtual void deactivate() { commit(); }
    virtual void commit() {}                 // finalise pending work (pushes history)
    virtual void reset() {}                  // drop transient state without history
    // called before undo/redo/history jumps: tools whose pending state is already the
    // top history item just drop it, others finalise first
    virtual void prepareForHistory() { commit(); }
    virtual bool isEditing() const { return false; }
    // how pointer positions are delivered in tile view: raw (may lie on a neighbour tile),
    // or wrapped back into the canvas for click-to-sample tools
    enum TileBehavior { TileRaw, TileWrap };
    virtual TileBehavior tileBehavior() const { return TileRaw; }
    virtual bool wantsKeys() const { return false; }

    virtual void mousePress(CanvasView *, const ToolEvent &) {}
    virtual void mouseMove(CanvasView *, const ToolEvent &) {}
    virtual void mouseRelease(CanvasView *, const ToolEvent &) {}
    virtual void mouseDoubleClick(CanvasView *, const ToolEvent &) {}
    virtual bool keyPress(QKeyEvent *) { return false; }
    virtual void paintOverlay(QPainter &, CanvasView *) {}

    QIcon icon() const;

protected:
    Document *doc() const;
    CanvasView *view() const;
    ToolSettings &settings() const;
    ColorState &colors() const;
    void setStatus(const QString &s) const;
    // flood region at `seed` for the current flood mode; null (with a status hint) if there is none
    QImage floodRegion(const QImage &src, QPoint seed, const QImage *limitMask = nullptr) const;

    MainWindow *main;
    bool m_hooked = false;                   // live-update signal hooks installed
};

QVector<Tool *> createTools(MainWindow *main);

// helpers shared with menu commands
QImage floodMask(const QImage &src, QPoint seed, int tolerancePct, bool global, const QImage *limitMask = nullptr);
QPainterPath maskToPath(const QImage &mask);
QVector<QPointF> tileOffsets(const Document *d, const ToolSettings &s);
QPainterPath combineSelection(const QPainterPath &oldSel, bool hadSel, const QPainterPath &newPath, int mode);

// Text laid along a path: arc, circle, wave or a cubic Bézier curve
struct TextWarp {
    enum Mode { None, Arc, Circle, Wave, Curve, ModeCount };
    int mode = None;
    qreal bend = 50;              // Arc: % of a half circle (negative bends down); Wave: amplitude, % of the font size
    bool flip = false;            // glyphs hang under the path; on a circle they also run counter-clockwise
    QPointF center;               // Circle: centre
    qreal radius = 100;           // Circle: radius
    qreal angle = -90;            // Circle: where the text is anchored, degrees (-90 = top)
    QPointF ctrl[4];              // Curve: Bézier start, control 1, control 2, end
};
QString textWarpName(int mode);

// Lays `lines` out with `font`; `origin` is the alignment point of the first line's top
// (align: 0 left, 1 centre, 2 right). Warped text ignores `origin` for Circle and Curve,
// which carry their own geometry. Also gives caret positions and hit testing.
class TextLayoutPath
{
public:
    TextLayoutPath(const QStringList &lines, const QFont &font, int align, QPointF origin, const TextWarp &warp);
    ~TextLayoutPath();
    QPainterPath path() const;
    QLineF caret(int line, int col) const;           // from the top of the glyphs to the bottom
    void hit(QPointF pos, int *line, int *col) const;
    QPainterPath guide() const;                      // the baseline the text follows (warped modes)
private:
    struct Impl;
    Impl *d;
};

// Interface the Move Selected Pixels tool exposes for paste
class MoveTool;
void movetoolBeginPaste(Tool *moveTool, const QImage &img, const QPoint &pos);
