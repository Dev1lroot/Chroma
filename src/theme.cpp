// SPDX-License-Identifier: AGPL-3.0-or-later
#include "theme.h"
#include "icons.h"

#include <QApplication>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QPainter>
#include <QPalette>
#include <QPushButton>
#include <QSettings>
#include <QSlider>
#include <QSpinBox>
#include <QStyleFactory>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

static const char *kOrg = "Dev1lroot Software";
static const char *kApp = "Chroma";

ThemeSettings ThemeSettings::load()
{
    QSettings s(kOrg, kApp);
    ThemeSettings t;
    t.dark = s.value("ui/dark", t.dark).toBool();
    t.duotone = s.value("ui/duotone", t.duotone).toBool();
    const QColor p(s.value("ui/iconPrimary", t.primary.name()).toString());
    const QColor q(s.value("ui/iconSecondary", t.secondary.name()).toString());
    if (p.isValid())
        t.primary = p;
    if (q.isValid())
        t.secondary = q;
    t.secondaryOpacity = std::clamp(s.value("ui/iconSecondaryOpacity", t.secondaryOpacity).toDouble(), 0.0, 1.0);
    t.fontSize = std::clamp(s.value("ui/fontSize", t.fontSize).toInt(), 0, 32);
    t.iconSize = std::clamp(s.value("ui/iconSize", t.iconSize).toInt(), 12, 64);
    return t;
}

void ThemeSettings::save() const
{
    QSettings s(kOrg, kApp);
    s.setValue("ui/dark", dark);
    s.setValue("ui/duotone", duotone);
    s.setValue("ui/iconPrimary", primary.name());
    s.setValue("ui/iconSecondary", secondary.name());
    s.setValue("ui/iconSecondaryOpacity", secondaryOpacity);
    s.setValue("ui/fontSize", fontSize);
    s.setValue("ui/iconSize", iconSize);
}

namespace Theme {

namespace {

ThemeSettings &state()
{
    static ThemeSettings s = ThemeSettings::load();
    return s;
}

int &rev()
{
    static int r = 0;
    return r;
}

// Chroma's classic look: light chrome with blue-gradient hover states.
const char *kLightSheet = R"(
    #topArea { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #ffffff, stop:0.5 #f3f6fb, stop:1 #dbe4f1);
               border-bottom: 1px solid #a6b5ca; }
    QMenuBar { background: transparent; spacing: 1px; }
    QMenuBar::item { padding: 3px 8px; background: transparent; border: 1px solid transparent; border-radius: 2px; }
    QMenuBar::item:selected { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #f4f9fe, stop:1 #d5e7fb); border-color: #a7c6ec; }
    QMenuBar::item:pressed { background: #cfe3fb; border-color: #84acdd; }
    QMenu { background: #fbfbfb; border: 1px solid #979797; padding: 2px; }
    QMenu::item { padding: 4px 28px 4px 26px; border: 1px solid transparent; border-radius: 2px; }
    QMenu::item:selected { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #eef5fd, stop:1 #d6e7fb); border-color: #aecff7; color: #000; }
    QMenu::item:disabled { color: #9a9a9a; }
    QMenu::separator { height: 1px; background: #e0e0e0; margin: 3px 4px 3px 26px; }
    QMenu::icon { padding-left: 4px; }
    QToolBar { background: transparent; border: none; spacing: 1px; padding: 1px 3px; }
    QToolBar::separator { width: 1px; background: #b4c2d6; margin: 4px 5px; }
    QToolBar QLabel { color: #1a1a1a; }
    QToolButton { border: 1px solid transparent; border-radius: 2px; padding: 2px; background: transparent; }
    QToolButton:hover { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #fbfdff, stop:1 #d9ebfd); border-color: #8fb4e0; }
    QToolButton:pressed, QToolButton:checked { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #e2eefb, stop:1 #bcd7f5); border-color: #6c93c4; }
    QToolButton:disabled { background: transparent; border-color: transparent; }
    QToolButton[popupMode="2"] { padding-right: 10px; }
    QToolButton::menu-indicator { subcontrol-position: right center; width: 7px; }
    QStatusBar { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #f7f8fa, stop:1 #dfe5ee); border-top: 1px solid #a9b6c8; }
    QStatusBar::item { border: none; border-left: 1px solid #b9c4d4; }
    #historyList, #layerList { border: 1px solid #a9b4c4; background: white; }
    #historyList::item { padding: 1px; }
    #historyList::item:selected { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #dcebfc, stop:1 #c1dbfc); color: black; border: 1px solid #7da2ce; }
    #panelToolbar { background: transparent; padding: 1px 0px; spacing: 0px; }
    #panelToolbar QToolButton { padding: 1px; margin: 0px; }
    QLabel#colorHeader { color: #1e3287; }
)";

// The same layout in Forma's dark colours.
const char *kDarkSheet = R"(
    #topArea { background: #2b2d31; border-bottom: 1px solid #1e2023; }
    QMenuBar { background: transparent; spacing: 1px; }
    QMenuBar::item { padding: 3px 8px; background: transparent; border: 1px solid transparent; border-radius: 2px; }
    QMenuBar::item:selected { background: #3b3f45; border-color: #4a4e55; }
    QMenuBar::item:pressed { background: #2c4566; border-color: #4f8fe0; }
    QMenu { background: #2f3236; border: 1px solid #1c1e21; padding: 2px; }
    QMenu::item { padding: 4px 28px 4px 26px; border: 1px solid transparent; border-radius: 2px; }
    QMenu::item:selected { background: #3574cc; color: white; }
    QMenu::item:disabled { color: #73767c; }
    QMenu::separator { height: 1px; background: #44474d; margin: 3px 4px 3px 26px; }
    QMenu::icon { padding-left: 4px; }
    QToolBar { background: transparent; border: none; spacing: 1px; padding: 1px 3px; }
    QToolBar::separator { width: 1px; background: #44474d; margin: 4px 5px; }
    QToolBar QLabel { color: #dee1e5; }
    QToolButton { border: 1px solid transparent; border-radius: 3px; padding: 2px; background: transparent; }
    QToolButton:hover { border-color: #4a6f9e; background: #34404f; }
    QToolButton:pressed, QToolButton:checked { border-color: #4f8fe0; background: #2c4566; }
    QToolButton:disabled { background: transparent; border-color: transparent; }
    QToolButton[popupMode="2"] { padding-right: 10px; }
    QToolButton::menu-indicator { subcontrol-position: right center; width: 7px; }
    QToolTip { background: #181a1d; color: #dee1e5; border: 1px solid #44474d; }
    QStatusBar { background: #2b2d31; border-top: 1px solid #1e2023; }
    QStatusBar::item { border: none; border-left: 1px solid #3a3d42; }
    #historyList, #layerList { border: 1px solid #1e2023; background: #1e2023; }
    #historyList::item { padding: 1px; }
    #historyList::item:selected { background: #2c4566; color: white; border: 1px solid #4f8fe0; }
    #panelToolbar { background: transparent; padding: 1px 0px; spacing: 0px; }
    #panelToolbar QToolButton { padding: 1px; margin: 0px; }
    QLabel#colorHeader { color: #8fb8ff; }
)";

void applyPalette(QApplication &app, bool dark)
{
    app.setStyle(QStyleFactory::create("Fusion"));
    QPalette p;
    if (dark) {
        const QColor window(43, 45, 49), base(30, 32, 35), text(222, 225, 229), button(52, 55, 60);
        p.setColor(QPalette::Window, window);
        p.setColor(QPalette::WindowText, text);
        p.setColor(QPalette::Base, base);
        p.setColor(QPalette::AlternateBase, QColor(37, 39, 43));
        p.setColor(QPalette::ToolTipBase, QColor(24, 26, 29));
        p.setColor(QPalette::ToolTipText, text);
        p.setColor(QPalette::Text, text);
        p.setColor(QPalette::Button, button);
        p.setColor(QPalette::ButtonText, text);
        p.setColor(QPalette::BrightText, QColor(255, 100, 100));
        p.setColor(QPalette::Highlight, QColor(53, 116, 204));
        p.setColor(QPalette::HighlightedText, Qt::white);
        p.setColor(QPalette::Link, QColor(110, 170, 255));
        p.setColor(QPalette::PlaceholderText, QColor(130, 134, 140));
        p.setColor(QPalette::Light, QColor(70, 73, 79));
        p.setColor(QPalette::Midlight, QColor(60, 63, 68));
        p.setColor(QPalette::Mid, QColor(36, 38, 41));
        p.setColor(QPalette::Dark, QColor(25, 26, 29));
        p.setColor(QPalette::Shadow, QColor(10, 10, 12));
        for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText})
            p.setColor(QPalette::Disabled, role, QColor(115, 118, 124));
        p.setColor(QPalette::Disabled, QPalette::Base, QColor(38, 40, 44));
    } else {
        p.setColor(QPalette::Window, QColor(0xf0, 0xf0, 0xf0));
        p.setColor(QPalette::WindowText, QColor(0x10, 0x10, 0x10));
        p.setColor(QPalette::Base, Qt::white);
        p.setColor(QPalette::AlternateBase, QColor(0xf5, 0xf7, 0xfa));
        p.setColor(QPalette::Text, QColor(0x10, 0x10, 0x10));
        p.setColor(QPalette::Button, QColor(0xf0, 0xf0, 0xf0));
        p.setColor(QPalette::ButtonText, QColor(0x10, 0x10, 0x10));
        p.setColor(QPalette::Highlight, QColor(0x33, 0x99, 0xff));
        p.setColor(QPalette::HighlightedText, Qt::white);
        p.setColor(QPalette::ToolTipBase, QColor(0xff, 0xff, 0xe1));
        p.setColor(QPalette::ToolTipText, Qt::black);
        p.setColor(QPalette::Disabled, QPalette::Text, QColor(0x9a, 0x9a, 0x9a));
        p.setColor(QPalette::Disabled, QPalette::WindowText, QColor(0x9a, 0x9a, 0x9a));
        p.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(0x9a, 0x9a, 0x9a));
    }
    app.setPalette(p);
    app.setStyleSheet(QString::fromLatin1(dark ? kDarkSheet : kLightSheet));
}

} // namespace

const ThemeSettings &current() { return state(); }

ThemeNotifier *notifier()
{
    static ThemeNotifier *n = new ThemeNotifier;
    return n;
}

int revision() { return rev(); }

QImage recolor(const QImage &icon, const ThemeSettings &s)
{
    if (!s.duotone)
        return icon;
    // Every painted pixel becomes one of the two colours: dark outlines the primary,
    // lighter fills the secondary one, darker/more saturated originals more strongly
    // so shapes stay readable. Antialiased edges in between blend the two.
    QImage img = icon.convertToFormat(QImage::Format_ARGB32);
    const double pr = s.primary.redF(), pg = s.primary.greenF(), pb = s.primary.blueF();
    const double sr = s.secondary.redF(), sg = s.secondary.greenF(), sb = s.secondary.blueF();
    for (int y = 0; y < img.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(img.scanLine(y));
        for (int x = 0; x < img.width(); ++x) {
            const int a = qAlpha(line[x]);
            if (!a)
                continue;
            const QColor c = QColor::fromRgb(line[x]);
            const double l = c.lightnessF();
            const double sat = c.hslSaturationF();
            const double t = std::clamp((l - 0.25) / 0.2, 0.0, 1.0);
            const double w = t * t * (3 - 2 * t);   // 0 = outline, 1 = fill
            const double fillOp = s.secondaryOpacity * std::clamp(0.35 + 0.8 * (1.0 - l) + 0.35 * sat, 0.3, 1.0);
            const double op = (1 - w) + w * fillOp;
            // colour weighted by each part's opacity so a faint fill does not wash out the outline
            const double wp = (1 - w), ws = w * fillOp, sum = std::max(1e-6, wp + ws);
            const auto mixc = [&](double p, double q) { return int(std::lround((p * wp + q * ws) / sum * 255)); };
            line[x] = qRgba(mixc(pr, sr), mixc(pg, sg), mixc(pb, sb), int(std::lround(a * op)));
        }
    }
    return img;
}

void apply(const ThemeSettings &s)
{
    state() = s;
    ++rev();
    if (auto *app = qobject_cast<QApplication *>(QCoreApplication::instance())) {
        applyPalette(*app, s.dark);
        // Font: Chroma's default (the system's, at most 9.5 pt) or the chosen size.
        static const QFont systemFont = [] {
            QFont f = QApplication::font();
            if (f.pointSizeF() > 10)
                f.setPointSizeF(9.5);
            return f;
        }();
        QFont f = systemFont;
        if (s.fontSize > 0)
            f.setPointSize(s.fontSize);
        if (QApplication::font() != f)
            QApplication::setFont(f);
        for (QWidget *w : QApplication::allWidgets())
            w->update();
    }
    emit notifier()->changed();
}

void applyStored() { apply(ThemeSettings::load()); }

} // namespace Theme

// ============================================================ Settings dialog

namespace {

class IconPreview : public QWidget
{
public:
    explicit IconPreview(QWidget *parent) : QWidget(parent) { setMinimumHeight(44); }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), palette().color(QPalette::Window));
        int x = 6;
        for (const char *n : {"rectselect", "move", "magicwand", "bucket", "gradient", "brush", "eraser", "pencil",
                              "colorpicker", "text", "save", "layers"}) {
            p.drawPixmap(x, 8, Icons::get(QString::fromLatin1(n)).pixmap(28, 28));
            x += 34;
        }
    }
};

void colorButton(QToolButton *b, const QColor &c)
{
    QPixmap pm(36, 16);
    pm.fill(c);
    b->setIcon(QIcon(pm));
    b->setIconSize(pm.size());
    b->setText(c.name());
    b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
}

} // namespace

SettingsDialog::SettingsDialog(QWidget *parent) : QDialog(parent)
{
    setWindowTitle(tr("Settings"));
    m_original = m_edit = Theme::current();
    auto *lay = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    lay->addLayout(form);

    m_theme = new QComboBox(this);
    m_theme->addItems({tr("Dark"), tr("Light")});
    form->addRow(tr("Interface:"), m_theme);

    m_iconStyle = new QComboBox(this);
    m_iconStyle->addItems({tr("Duotone"), tr("Full colour")});
    form->addRow(tr("Icons:"), m_iconStyle);

    m_primaryBtn = new QToolButton(this);
    m_secondaryBtn = new QToolButton(this);
    form->addRow(tr("Primary colour (lines):"), m_primaryBtn);
    form->addRow(tr("Secondary colour (fills):"), m_secondaryBtn);
    m_opacity = new QSlider(Qt::Horizontal, this);
    m_opacity->setRange(10, 100);
    form->addRow(tr("Secondary strength:"), m_opacity);

    m_fontSize = new QSpinBox(this);
    m_fontSize->setRange(0, 32);
    m_fontSize->setSpecialValueText(tr("Default"));
    m_fontSize->setSuffix(tr(" pt"));
    form->addRow(tr("Font size:"), m_fontSize);
    m_iconSize = new QComboBox(this);
    for (int px : {16, 20, 24, 28, 32, 40, 48})
        m_iconSize->addItem(tr("%1 px").arg(px), px);
    form->addRow(tr("Toolbar icons:"), m_iconSize);

    auto *presets = new QHBoxLayout;
    struct Preset {
        const char *name;
        QColor a, b;
    };
    const Preset list[] = {
        {"Blue", QColor(226, 230, 236), QColor(79, 156, 255)},
        {"Amber", QColor(232, 228, 220), QColor(255, 170, 40)},
        {"Green", QColor(222, 232, 224), QColor(70, 200, 120)},
        {"Violet", QColor(230, 226, 238), QColor(170, 120, 255)},
        {"Mono", QColor(230, 230, 230), QColor(150, 150, 150)},
    };
    for (const Preset &pr : list) {
        auto *b = new QPushButton(tr(pr.name), this);
        connect(b, &QPushButton::clicked, this, [this, pr] {
            m_edit.primary = pr.a;
            m_edit.secondary = pr.b;
            m_edit.duotone = true;
            refresh();
        });
        presets->addWidget(b);
    }
    form->addRow(tr("Presets:"), presets);

    m_preview = new IconPreview(this);
    lay->addWidget(m_preview);

    auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel | QDialogButtonBox::RestoreDefaults, this);
    lay->addWidget(box);
    connect(box, &QDialogButtonBox::accepted, this, [this] { m_edit.save(); accept(); });
    connect(box, &QDialogButtonBox::rejected, this, &SettingsDialog::reject);
    connect(box->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, this, [this] {
        m_edit = ThemeSettings();
        refresh();
    });

    connect(m_theme, &QComboBox::currentIndexChanged, this, [this](int i) { m_edit.dark = i == 0; refresh(); });
    connect(m_iconStyle, &QComboBox::currentIndexChanged, this, [this](int i) { m_edit.duotone = i == 0; refresh(); });
    connect(m_opacity, &QSlider::valueChanged, this, [this](int v) { m_edit.secondaryOpacity = v / 100.0; refresh(); });
    connect(m_fontSize, &QSpinBox::valueChanged, this, [this](int v) { m_edit.fontSize = v; refresh(); });
    connect(m_iconSize, &QComboBox::currentIndexChanged, this, [this](int i) {
        m_edit.iconSize = m_iconSize->itemData(i).toInt();
        refresh();
    });
    connect(m_primaryBtn, &QToolButton::clicked, this, [this] { pick(&m_edit.primary); });
    connect(m_secondaryBtn, &QToolButton::clicked, this, [this] { pick(&m_edit.secondary); });
    refresh();
}

void SettingsDialog::pick(QColor *target)
{
    const QColor c = QColorDialog::getColor(*target, this, tr("Icon colour"));
    if (!c.isValid())
        return;
    *target = c;
    refresh();
}

void SettingsDialog::reject()
{
    if (Theme::current() != m_original)
        Theme::apply(m_original);
    QDialog::reject();
}

void SettingsDialog::setPrimary(const QColor &c) { m_edit.primary = c; refresh(); }
void SettingsDialog::setSecondary(const QColor &c) { m_edit.secondary = c; refresh(); }
void SettingsDialog::setDuotone(bool on) { m_edit.duotone = on; refresh(); }
void SettingsDialog::setDark(bool on) { m_edit.dark = on; refresh(); }
void SettingsDialog::setFontSize(int points) { m_edit.fontSize = points; refresh(); }
void SettingsDialog::setIconSize(int pixels) { m_edit.iconSize = pixels; refresh(); }

void SettingsDialog::refresh()
{
    const QSignalBlocker b1(m_theme), b2(m_iconStyle), b3(m_opacity), b4(m_fontSize), b5(m_iconSize);
    m_fontSize->setValue(m_edit.fontSize);
    int iconIndex = m_iconSize->findData(m_edit.iconSize);
    if (iconIndex < 0) {
        m_iconSize->addItem(tr("%1 px").arg(m_edit.iconSize), m_edit.iconSize);
        iconIndex = m_iconSize->count() - 1;
    }
    m_iconSize->setCurrentIndex(iconIndex);
    m_theme->setCurrentIndex(m_edit.dark ? 0 : 1);
    m_iconStyle->setCurrentIndex(m_edit.duotone ? 0 : 1);
    m_opacity->setValue(int(std::lround(m_edit.secondaryOpacity * 100)));
    colorButton(m_primaryBtn, m_edit.primary);
    colorButton(m_secondaryBtn, m_edit.secondary);
    for (QWidget *w : {static_cast<QWidget *>(m_primaryBtn), static_cast<QWidget *>(m_secondaryBtn), static_cast<QWidget *>(m_opacity)})
        w->setEnabled(m_edit.duotone);
    if (m_edit != Theme::current())
        Theme::apply(m_edit); // live preview everywhere
    m_preview->update();
}
