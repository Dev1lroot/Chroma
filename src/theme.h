// SPDX-License-Identifier: AGPL-3.0-or-later
// Chroma - application look: dark/light palette and the duotone icon colours.
// Same settings as Forma (Window → Settings), stored in QSettings under "ui/…".
#pragma once

#include <QColor>
#include <QDialog>
#include <QImage>
#include <QString>

class QComboBox;
class QSlider;
class QSpinBox;
class QToolButton;

struct ThemeSettings {
    bool dark = false;               // dark window chrome (false = Chroma's classic light one)
    bool duotone = false;            // icons drawn in the two colours below (false = full colour)
    QColor primary{226, 230, 236};   // outlines and details
    QColor secondary{79, 156, 255};  // filled areas
    double secondaryOpacity = 0.75;  // strength of the filled areas, 0..1
    int fontSize = 0;                // interface font in points (0 = Chroma's default)
    int iconSize = 16;               // toolbar icons in pixels

    static ThemeSettings load();
    void save() const;
    bool operator==(const ThemeSettings &o) const
    {
        return dark == o.dark && duotone == o.duotone && primary == o.primary && secondary == o.secondary &&
               secondaryOpacity == o.secondaryOpacity && fontSize == o.fontSize && iconSize == o.iconSize;
    }
    bool operator!=(const ThemeSettings &o) const { return !(*this == o); }
};

// Tells windows that the theme changed (connect to resize their icons).
class ThemeNotifier : public QObject
{
    Q_OBJECT
signals:
    void changed();
};

namespace Theme {

ThemeNotifier *notifier();

// Current settings (loaded once, then whatever apply() was last given).
const ThemeSettings &current();
inline bool dark() { return current().dark; }
// Palette, style sheet, font and icon colours for the whole application. Icons made
// with Icons::get() repaint themselves; open windows are refreshed.
void apply(const ThemeSettings &s);
// Applies the stored settings (call once at start-up).
void applyStored();
// Bumped by apply(); icon pixmap caches key on it.
int revision();
// Recolours a rendered icon for the given settings (unchanged when duotone is off):
// dark outlines take the primary colour, lighter fills the secondary one.
QImage recolor(const QImage &icon, const ThemeSettings &s);

} // namespace Theme

// Window → Settings: theme and icon colours, applied live.
class SettingsDialog : public QDialog
{
    Q_OBJECT
public:
    explicit SettingsDialog(QWidget *parent = nullptr);
    ThemeSettings edited() const { return m_edit; }
    // For tests: set and apply without the colour picker.
    void setPrimary(const QColor &c);
    void setSecondary(const QColor &c);
    void setDuotone(bool on);
    void setDark(bool on);
    void setFontSize(int points);
    void setIconSize(int pixels);
    // Esc, the window's close button and Cancel all undo the live preview.
    void reject() override;

private:
    void refresh();
    void pick(QColor *target);
    ThemeSettings m_original;
    ThemeSettings m_edit;
    QComboBox *m_theme = nullptr;
    QComboBox *m_iconStyle = nullptr;
    QToolButton *m_primaryBtn = nullptr;
    QToolButton *m_secondaryBtn = nullptr;
    QSlider *m_opacity = nullptr;
    QSpinBox *m_fontSize = nullptr;
    QComboBox *m_iconSize = nullptr;
    QWidget *m_preview = nullptr;
};
