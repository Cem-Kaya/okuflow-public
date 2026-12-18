#pragma once

#include <QFileInfo>
#include <QImageReader>

namespace okuflow {
inline QByteArray PictureFormat(const QString& path) {
    const auto suffix = QFileInfo(path).suffix().toLower();
    if (suffix == "jpg" || suffix == "jpeg") return "jpeg";
    if (suffix == "tif" || suffix == "tiff") return "tiff";
    if (suffix == "png" || suffix == "bmp" || suffix == "webp") return suffix.toLatin1();
    return {};
}

// Pin the decoder before even querying the dimensions. Export reads an
// extensionless staged copy, so always take the format from the original name.
inline bool ConfigurePictureReader(QImageReader& reader, const QString& source) {
    const auto format = PictureFormat(source);
    if (format.isEmpty()) return false;
    reader.setAutoDetectImageFormat(false);
    reader.setFormat(format);
    reader.setAutoTransform(true);
    return reader.canRead();
}
} // namespace okuflow
