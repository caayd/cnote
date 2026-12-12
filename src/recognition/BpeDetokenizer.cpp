#include "recognition/BpeDetokenizer.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <array>
#include <string_view>
#include <utility>

namespace cnote::recognition {
namespace {

// GPT-2's byte-level alphabet: printable Latin-1 bytes spell themselves, the
// other 68 bytes are shifted to U+0100..U+0143 in byte order.  Inverted here:
// code point -> byte, -1 for code points outside the alphabet.
std::array<int, 0x144> CharToByte() {
    std::array<int, 0x144> table {};
    table.fill(-1);
    int shifted = 0;
    for (int byte = 0; byte < 256; ++byte) {
        const bool printable = (byte >= '!' && byte <= '~') || (byte >= 0xA1 && byte <= 0xAC) ||
                               (byte >= 0xAE && byte <= 0xFF);
        table[printable ? byte : 0x100 + shifted++] = byte;
    }
    return table;
}

// Tokenizers' ByteLevel decoder: a token whose characters all belong to the
// byte alphabet stands for those bytes; any other token (an added token such
// as a CJK character) stands for its own UTF-8.
std::string TokenBytes(const QString& token) {
    static const std::array<int, 0x144> charToByte = CharToByte();
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(token.size()));
    for (const QChar c : token) {
        const int byte = c.unicode() < charToByte.size() ? charToByte[c.unicode()] : -1;
        if (byte < 0) {
            return token.toStdString();
        }
        bytes.push_back(static_cast<char>(byte));
    }
    return bytes;
}

void ReplaceAll(std::u16string& text, std::u16string_view from, std::u16string_view to) {
    for (std::size_t at = text.find(from); at != std::u16string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}

}  // namespace

std::optional<BpeDetokenizer> BpeDetokenizer::Load(const QString& tokenizerJsonPath, QString* error) {
    QFile file(tokenizerJsonPath);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("cannot read %1: %2").arg(tokenizerJsonPath, file.errorString());
        return std::nullopt;
    }
    QJsonParseError parseError;
    const QJsonDocument json = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (json.isNull()) {
        *error = QStringLiteral("%1 is not JSON: %2").arg(tokenizerJsonPath, parseError.errorString());
        return std::nullopt;
    }
    const QJsonObject root = json.object();
    const QJsonObject model = root.value(QStringLiteral("model")).toObject();
    if (model.value(QStringLiteral("type")).toString() != QStringLiteral("BPE") ||
        root.value(QStringLiteral("decoder")).toObject().value(QStringLiteral("type")).toString() !=
            QStringLiteral("ByteLevel")) {
        *error = QStringLiteral("%1 is not a byte-level BPE tokenizer").arg(tokenizerJsonPath);
        return std::nullopt;
    }

    BpeDetokenizer detokenizer;
    const auto place = [&](int id, const QString& content, bool special) {
        if (id < 0) {
            return false;
        }
        if (static_cast<std::size_t>(id) >= detokenizer.tokens_.size()) {
            detokenizer.tokens_.resize(static_cast<std::size_t>(id) + 1);
        }
        detokenizer.tokens_[static_cast<std::size_t>(id)] = Token { TokenBytes(content), special };
        return true;
    };
    const QJsonObject vocab = model.value(QStringLiteral("vocab")).toObject();
    for (auto it = vocab.begin(); it != vocab.end(); ++it) {
        if (!place(it.value().toInt(-1), it.key(), false)) {
            *error = QStringLiteral("%1 has a bad id for vocabulary token %2").arg(tokenizerJsonPath, it.key());
            return std::nullopt;
        }
    }
    // Added tokens come last so their `special` flag wins for ids that are
    // also in the vocabulary (<s>, </s>, ...).
    for (const QJsonValue added : root.value(QStringLiteral("added_tokens")).toArray()) {
        const QJsonObject token = added.toObject();
        if (!place(token.value(QStringLiteral("id")).toInt(-1), token.value(QStringLiteral("content")).toString(),
                   token.value(QStringLiteral("special")).toBool())) {
            *error = QStringLiteral("%1 has an added token without an id").arg(tokenizerJsonPath);
            return std::nullopt;
        }
    }
    if (detokenizer.tokens_.empty()) {
        *error = QStringLiteral("%1 has an empty vocabulary").arg(tokenizerJsonPath);
        return std::nullopt;
    }
    return detokenizer;
}

std::u16string BpeDetokenizer::Decode(std::span<const int> ids) const {
    std::string bytes;
    for (const int id : ids) {
        if (id < 0 || static_cast<std::size_t>(id) >= tokens_.size() || tokens_[static_cast<std::size_t>(id)].special) {
            continue;
        }
        bytes += tokens_[static_cast<std::size_t>(id)].bytes;
    }
    std::u16string text = QString::fromUtf8(bytes.data(), static_cast<qsizetype>(bytes.size())).toStdU16String();
    // transformers' clean_up_tokenization, in its order.
    static constexpr std::array<std::pair<std::u16string_view, std::u16string_view>, 10> kCleanUp { {
        { u" .", u"." },
        { u" ?", u"?" },
        { u" !", u"!" },
        { u" ,", u"," },
        { u" ' ", u"'" },
        { u" n't", u"n't" },
        { u" 'm", u"'m" },
        { u" 's", u"'s" },
        { u" 've", u"'ve" },
        { u" 're", u"'re" },
    } };
    for (const auto& [from, to] : kCleanUp) {
        ReplaceAll(text, from, to);
    }
    return text;
}

}  // namespace cnote::recognition
