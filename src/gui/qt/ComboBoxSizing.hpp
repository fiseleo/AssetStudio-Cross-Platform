#pragma once

#include <QAbstractItemView>
#include <QComboBox>
#include <QFontMetrics>
#include <QStyle>
#include <algorithm>

namespace assetstudio::gui {

inline void fitComboBoxWidth(QComboBox *combo, int minWidth = 180, int maxButtonWidth = 320) {
    if (!combo)
        return;

    combo->setSizeAdjustPolicy(QComboBox::AdjustToContents);

    const QFontMetrics comboMetrics(combo->font());
    auto *view = combo->view();
    const QFontMetrics viewMetrics(view ? view->font() : combo->font());

    int widest = 0;
    for (int i = 0; i < combo->count(); ++i) {
        const QString text = combo->itemText(i);
        widest = std::max(widest, comboMetrics.horizontalAdvance(text));
        widest = std::max(widest, viewMetrics.horizontalAdvance(text));
    }

    const int scrollExtent = combo->style() ? combo->style()->pixelMetric(QStyle::PM_ScrollBarExtent) : 16;
    const int buttonWidth = std::clamp(widest + 52, minWidth, std::max(minWidth, maxButtonWidth));
    const int popupWidth = std::clamp(widest + scrollExtent + 48, buttonWidth, std::max(buttonWidth, 640));

    combo->setMinimumWidth(buttonWidth);
    if (view) {
        view->setTextElideMode(Qt::ElideNone);
        view->setMinimumWidth(popupWidth);
    }
    combo->updateGeometry();
}

} // namespace assetstudio::gui
