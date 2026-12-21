#pragma once

#include "okuflow/common/ultra_clear_text.hpp"
#include <QJsonArray>
#include <QJsonObject>
#include <memory>
#include <stdexcept>

namespace okuflow::uct::bench {

// This protocol carries generated fixtures only. Neither executable reads
// user settings, talks to the camera or loads the application.
inline void Require(bool condition, const QString& message)
{
    if (!condition) throw std::runtime_error(message.toStdString());
}

inline QJsonArray Rect(QRectF box)
{
    return {box.x(), box.y(), box.width(), box.height()};
}

struct Frame {
    QImage source;
    QVector<SceneWord> words;
    QVector<ink::SceneOutline> outlines;
    QJsonObject evidence;
    int passes{};
    bool shading{};
};

using Paint = void (*)(Frame&, const QJsonArray& known);
int Run(Paint paint = nullptr);

#if OKUFLOW_BENCH_OCR
class Reader {
public:
    virtual ~Reader() = default;
    virtual void Read(Frame& frame) = 0;
    virtual QJsonObject Close() = 0;
};

std::unique_ptr<Reader> OpenGpuReader(bool prepare);
#endif

} // namespace okuflow::uct::bench
