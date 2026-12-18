#pragma once

#include <string_view>

namespace okuflow::agent {

// Neutral label for any key outside the finite receipt vocabulary, including
// text that did not originate from the app's own field names.
inline constexpr std::string_view kReceiptFallbackLabel = "Settings";

// Maps an app-normalized receipt key (a canonical parameter id such as
// "image.contrast" or a legacy FieldName alias such as "contrast") to the
// English source text of an existing translation-catalog entry. Callers
// translate the result with TranslateUi and replace "&&" with "&". Pure and
// desktop-free; it never echoes the key itself.
std::string_view ReceiptLabelSource(std::string_view key);

} // namespace okuflow::agent
