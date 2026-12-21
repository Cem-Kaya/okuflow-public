#pragma once

#include "okuflow/common/ultra_clear_text.hpp"
#include "uct_letter_cover_core.hpp"

namespace okuflow::uct {

// Analyse only the exact upright fit. The returned bit mask and aggregate
// palette never retain an image lease or authorize an OCR replacement.
inline LetterCover MeasureLetterCover(const QImage& image, const RecognizedWord& word)
{
    if (!word.colors || image.isNull()) return {};
    if (image.format()!=QImage::Format_ARGB32 && image.format()!=QImage::Format_RGB32 &&
        image.format()!=QImage::Format_ARGB32_Premultiplied) return {};
    const QRectF r=word.boundsPx;
    const cover::Pixels pixel{image.constBits(),std::size_t(image.bytesPerLine()),image.width(),image.height(),
                              {r.x(),r.y(),r.width(),r.height()}};
    const auto rgb=[](QColor c){return surface_geometry::Rgb{c.red(),c.green(),c.blue()};};
    cover::Scratch scratch;
    cover::Evidence output{};
    cover::Analyze(surface_geometry::SerialTeam{},rgb(word.colors->foreground),
                   rgb(word.colors->background),pixel,scratch,output);
    return cover::Valid(output) ? std::make_shared<cover::Evidence>(output) : nullptr;
}

} // namespace okuflow::uct
