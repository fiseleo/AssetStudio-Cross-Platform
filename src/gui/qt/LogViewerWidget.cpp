#include "LogViewerWidget.hpp"
#include <QScrollBar>

namespace assetstudio::gui {
LogViewerWidget::LogViewerWidget(QWidget *parent) : QPlainTextEdit(parent) {
    setReadOnly(true);
    setMaximumBlockCount(1000);
}
void LogViewerWidget::display(const std::vector<std::string> &lines) {
    QStringList text;
    for (auto &line : lines)
        text.append(QString::fromStdString(line));
    setPlainText(text.join('\n'));
    verticalScrollBar()->setValue(verticalScrollBar()->maximum());
}
}
