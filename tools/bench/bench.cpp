#include "bench.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

namespace okuflow::uct::bench {
namespace {

QJsonObject LoadRequest(const QString& path)
{
    QFile file(path);
    Require(file.open(QIODevice::ReadOnly) && file.size() <= 16 * 1024 * 1024, "Missing or oversized request.");
    const auto request = QJsonDocument::fromJson(file.readAll()).object();
    Require(request["schema"].toInt() == 1, "Unsupported benchmark protocol.");
    return request;
}

QImage LoadImage(const QDir& inputs, const QString& name, const QString& hash)
{
    QFile file(inputs.filePath(name + ".png"));
    Require(file.open(QIODevice::ReadOnly) && file.size() <= 32 * 1024 * 1024, "Unreadable input image.");
    QCryptographicHash sha(QCryptographicHash::Sha256);
    Require(sha.addData(&file) && sha.result().toHex() == hash.toLatin1() && file.seek(0),
            "Fixture image identity changed.");
    QImageReader reader(&file, "png");
    const auto size = reader.size();
    Require(!size.isEmpty() && size.width() <= 4096 && size.height() <= 4096, "Invalid fixture dimensions.");
    const auto image = reader.read().convertToFormat(QImage::Format_ARGB32);
    Require(!image.isNull() && image.size() == size, "Fixture decoding failed.");
    return image;
}

void Execute(Paint paint)
{
    const auto arguments = QCoreApplication::arguments();
    Require(arguments.size() == 2, "Pass one generated benchmark request.");
    const auto request = LoadRequest(arguments[1]);
    const bool known = request["mode"] == "known";
    const bool prepare = request["prepare"].toBool();
    const auto cases = request["cases"].toArray();
    const int passes = request["passes"].toInt();
    Require((known && paint && !prepare) || request["mode"] == "medium", "Invalid benchmark mode.");
    Require(request["target"] == (paint ? "rerender" : "ocr"), "Wrong benchmark executable.");
    Require(passes >= 1 && passes <= 30 && cases.size() > 0 && cases.size() <= 256,
            "Invalid pass or case count.");
    Require(!QFile::exists("native.json"), "Refusing to overwrite previous results.");
    const QDir inputs(QFileInfo(arguments[1]).absolutePath());
    const QRegularExpression safeName(QStringLiteral("^[a-zA-Z0-9_]{1,96}$"));
    QJsonObject response{{"schema", 1}, {"target", request["target"]}, {"mode", request["mode"]},
                         {"prepare", prepare}, {"qt", qVersion()}};
#if OKUFLOW_BENCH_OCR
    auto reader = known ? nullptr : OpenGpuReader(prepare);
#else
    Require(known, "The known-layout executable contains no OCR backend.");
#endif
    QJsonArray rows;
    QSet<QString> seen;
    for (const auto entry : cases) {
        const auto item = entry.toObject();
        const auto name = item["name"].toString();
        Require(safeName.match(name).hasMatch() && !seen.contains(name), "Invalid or duplicate case identifier.");
        seen.insert(name);
        Frame frame;
        frame.source = LoadImage(inputs, name, item["image"].toString());
        frame.evidence = {{"name", name}, {"image", item["image"]}};
        frame.passes = passes;
        frame.shading = request["shading"].toBool();
#if OKUFLOW_BENCH_OCR
        if (reader) {
            try {
                reader->Read(frame);
            } catch (const std::exception& error) {
                throw std::runtime_error(name.toStdString() + ": " + error.what());
            }
        }
#endif
        if (prepare) break;
        if (paint) {
            // Only the renderer-only workflow gets reference text and boxes.
            // A failed OCR read must never be replaced with the truth.
            paint(frame, known ? item["words"].toArray() : QJsonArray{});
        }
        rows.push_back(frame.evidence);
    }
#if OKUFLOW_BENCH_OCR
    if (reader) response["backend"] = reader->Close();
#endif
    response["cases"] = rows;
    QFile output("native.json");
    const auto bytes = QJsonDocument(response).toJson(QJsonDocument::Compact);
    Require(output.open(QIODevice::NewOnly | QIODevice::WriteOnly) &&
            output.write(bytes) == bytes.size() && output.flush(), "Cannot write measurement evidence.");
}

} // namespace

int Run(Paint paint)
{
    try {
        Execute(paint);
        return 0;
    } catch (const std::exception& error) {
        qCritical("Measurement incomplete. %s", error.what());
        return 1;
    }
}

} // namespace okuflow::uct::bench
