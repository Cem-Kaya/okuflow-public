#include "bench.hpp"
#include "uct_letter_cover_image.hpp"
#include "okuflow/ui/ultra_clear_text_overlay.hpp"
#include "okuflow/ui/uct_overlay_snapshot.hpp"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFontDatabase>
#include <QRawFont>
#include <QFile>
#include <QPainter>
#include <stdexcept>

namespace okuflow::uct::bench {
namespace {

QColor Color(QJsonArray rgb)
{
    Require(rgb.size() == 3, "Missing known-layout color.");
    QColor color(rgb[0].toInt(-1), rgb[1].toInt(-1), rgb[2].toInt(-1));
    Require(color.isValid(), "Invalid known-layout color.");
    return color;
}

void SupplyLayout(Frame& frame, const QJsonArray& known)
{
    const QSizeF size = frame.source.size();
    for (const auto item : known) {
        const auto word = item.toObject();
        const auto r = word["box"].toArray();
        Require(r.size() == 4 && !word["text"].toString().isEmpty(), "Invalid reference word.");
        const QRectF box(r[0].toDouble(), r[1].toDouble(), r[2].toDouble(), r[3].toDouble());
        Require(box.isValid() && QRectF(QPointF(), size).contains(box), "Invalid reference ink bounds.");
        SceneWord scene;
        scene.text = word["text"].toString();
        scene.sceneRect = QRectF(box.x() / size.width(), box.y() / size.height(),
                                 box.width() / size.width(), box.height() / size.height());
        scene.lineId = 1 + word["row"].toInt();
        scene.wordIndex = int(frame.words.size());
        scene.colors = {Color(word["ink"].toArray()), Color(word["paper"].toArray())};
        if (frame.shading && frame.words.size() < surface_geometry::WordLimit) {
            RecognizedWord source;
            source.boundsPx = box;
            source.colors = scene.colors;
            scene.cover = MeasureLetterCover(frame.source, source);
        }
        frame.words.push_back(std::move(scene));
    }
}

QString OmissionName(UltraClearTextOverlay::PaintOmission reason)
{
    using Reason = UltraClearTextOverlay::PaintOmission;
    switch (reason) {
    case Reason::kNone: return {};
    case Reason::kInvalidGlyph: return "invalid glyph";
    case Reason::kDuplicate: return "duplicate";
    case Reason::kCollision: return "collision";
    case Reason::kGeometryOrSize: return "geometry or size";
    case Reason::kClipped: return "clipped";
    case Reason::kProtectedInk: return "protected ink";
    case Reason::kProtectionLimit: return "protection limit";
    case Reason::kProjectedSize: return "projected size";
    }
    throw std::runtime_error("Unknown overlay omission.");
}

void Save(const QImage& image, const QString& name)
{
    QFile file(name);
    Require(file.open(QIODevice::NewOnly | QIODevice::WriteOnly) && image.save(&file, "PNG") &&
            file.flush(), "Could not record the offscreen image.");
}

void Render(Frame& frame, const QJsonArray& known)
{
    SupplyLayout(frame, known);
    const ViewTransform view{0, 0, 1, 1, 0, 0, 1, 1, true};
    QWidget target;
    target.resize(frame.source.size());
    target.show();
    UltraClearTextOverlay overlay(&target, &target);
    overlay.SetViewTransform(view);
    overlay.SetPreserveBackground(frame.shading);
    overlay.SetWords(frame.words);
    overlay.SetInkOutlines(frame.outlines);
    QElapsedTimer clock;
    clock.start();
    if (!frame.words.isEmpty() || overlay.InkOutlineCount()) {
        while (!overlay.PaintedGeometryCurrent()) {
            Require(clock.elapsed() < 3000, "Offscreen painter did not publish the current geometry.");
            QApplication::processEvents();
        }
    }
    QJsonArray geometry;
    for (const auto& word : frame.words) {
        UltraClearTextOverlay::PaintedWordGeometry output;
        Require(overlay.PaintedWord(word.lineId, word.wordIndex, word.text, output),
                "Missing painted-word record.");
        geometry.push_back(QJsonObject{{"text", word.text}, {"box", Rect(output.box)},
            {"source", Rect(word.sceneRect)}, {"drawn", output.drawn}, {"omission", int(output.omission)},
            {"reason", OmissionName(output.omission)}, {"wash", output.usedLetterWash}});
    }
    // Measure a warm snapshot and its rasterization only. Neither source
    // decoding, initial Qt layout, nor writing evidence is on this clock.
    QImage painted;
    QJsonArray paintMs;
    for (int pass = 0; pass <= frame.passes; ++pass) {
        painted = frame.source.copy();
        clock.restart();
        const auto snapshot = overlay.CaptureSnapshot(view, painted.size());
        QPainter painter(&painted);
        snapshot.Paint(painter, painted.size());
        painter.end();
        if (pass) paintMs.append(clock.nsecsElapsed() / 1e6);
    }

    // The extra transparent pass distinguishes actual lettering and holes
    // from unpainted original ink, even if both have identical RGB values.
    QImage layer(frame.source.size(), QImage::Format_ARGB32_Premultiplied);
    layer.fill(Qt::transparent);
    QPainter painter(&layer);
    overlay.CaptureSnapshot(view, layer.size()).Paint(painter, layer.size());
    painter.end();
    const auto id = frame.evidence["name"].toString();
    Save(layer, id + ".layer.png");
    Save(painted, id + ".painted.png");
    frame.evidence["geometry"] = geometry;
    frame.evidence["snapshotMs"] = paintMs;
    frame.evidence["outlines"] = overlay.InkOutlineCount();
}

} // namespace
} // namespace okuflow::uct::bench

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    if (QApplication::platformName() != "offscreen") return 1;
    // Some Qt offscreen builds have no system font database. Qt still
    // returns plausible geometry when it has substituted its box font.
    const QDir windows(qEnvironmentVariable("WINDIR"));
    for (const auto* name : {"segoeui.ttf", "seguisb.ttf", "segoeuib.ttf"}) {
        const int id = QFontDatabase::addApplicationFont(windows.filePath("Fonts/" + QString::fromLatin1(name)));
        const auto families = QFontDatabase::applicationFontFamilies(id);
        if (id < 0 || (!families.contains("Segoe UI") && !families.contains("Segoe UI Semibold"))) {
            qCritical("Missing required Segoe UI face %s.", name);
            return 1;
        }
    }
    QFont sample(QStringLiteral("Segoe UI"));
    sample.setPixelSize(100);
    sample.setWeight(QFont::Medium);
    const auto face = QRawFont::fromFont(sample);
    if (!face.isValid() || face.familyName() != "Segoe UI" || !face.supportsCharacter(QChar('M')) ||
        !face.supportsCharacter(QChar('7'))) {
        qCritical("The overlay font could not be resolved.");
        return 1;
    }
    return okuflow::uct::bench::Run(okuflow::uct::bench::Render);
}
