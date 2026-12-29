#pragma once
#include <QPlainTextEdit>

namespace assetstudio::gui {
class LogViewerWidget final : public QPlainTextEdit {
  public:
    explicit LogViewerWidget(QWidget *parent = nullptr);
    void display(const std::vector<std::string> &);
};
}
