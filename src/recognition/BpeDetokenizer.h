#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

class QString;

namespace cnote::recognition {

// Turns token ids from the math recognizer back into text, as the Hugging Face
// tokenizer the model was trained with does (`decode(ids,
// skip_special_tokens=True)` with `clean_up_tokenization_spaces=True`).
//
// The vocabulary is a byte-level BPE `tokenizer.json`: each vocabulary token
// spells bytes through the GPT-2 byte-to-character table ("Ġ" is a space), and
// added tokens past the vocabulary stand for themselves.  Decoding concatenates
// the bytes of every non-special token and reads them as UTF-8; invalid
// sequences become U+FFFD.
class BpeDetokenizer {
public:
    // Reads a Hugging Face `tokenizer.json`.  Returns nullopt and sets *error
    // when the file is missing or not a byte-level BPE tokenizer.
    [[nodiscard]] static std::optional<BpeDetokenizer> Load(const QString& tokenizerJsonPath,
                                                            QString* error);

    // Ids outside the vocabulary are skipped.
    [[nodiscard]] std::u16string Decode(std::span<const int> ids) const;

    [[nodiscard]] std::size_t Size() const { return tokens_.size(); }

private:
    struct Token {
        std::string bytes;
        bool special = false;
    };
    std::vector<Token> tokens_;  // indexed by id
};

}  // namespace cnote::recognition
