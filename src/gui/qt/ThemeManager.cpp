#include "ThemeManager.hpp"
#include <QApplication>
#include <QStyle>

namespace assetstudio::gui {
void ThemeManager::apply(Theme theme) {
    static const QPalette system = QApplication::palette();
    qApp->setStyleSheet({});
    auto palette = system;
    if (theme != Theme::System) {
        bool dark = theme == Theme::Dark;
        QColor base(dark ? "#1a2029" : "#ffffff");
        QColor surface(dark ? "#242c38" : "#f0f3f7");
        QColor text(dark ? "#e6edf5" : "#182334");
        palette = QPalette(surface, surface, surface.lighter(), surface.darker(),
                           surface.darker(110), text, Qt::white, base, surface);
        for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText}) {
            palette.setColor(role, text);
            palette.setColor(QPalette::Disabled, role, QColor("#838a94"));
        }
        palette.setColor(QPalette::Highlight, QColor("#2766b3"));
        palette.setColor(QPalette::HighlightedText, Qt::white);
        palette.setColor(QPalette::AlternateBase, surface);
    }
    qApp->setPalette(palette);
    qApp->setStyleSheet("QToolBar { spacing: 6px; padding: 4px }"
                        "QDockWidget::title, QHeaderView::section { padding: 5px; background: palette(window); }"
                        "QLineEdit, QComboBox, QSpinBox { padding: 3px; }"
                        "QToolButton:checked { background: palette(highlight); color: palette(highlighted-text); }");
}
}
