#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "Document.h"

class QString;

namespace cnote::recognition {

// Handwritten math -> LaTeX, offline, with TexTeller (Apache-2.0) converted to
// ncnn and 8-bit block-quantized weights.
//
// The model directory holds:
//   tt_enc.ncnn.{param,bin}      pixels [1,448,448] -> encoder states [785,768]
//   tt_crosskv.ncnn.{param,bin}  encoder states -> each layer's cross-attention
//                                key and value [16,785,64]: out0..out23 as
//                                layer 0 key, layer 0 value, layer 1 key, ...
//   tt_decM.ncnn.{param,bin}     one decoding step: in0 token [1]; per layer l,
//                                in(1+4l)/in(2+4l) its self-attention key/value
//                                cache [16,P,64] and in(3+4l)/in(4+4l) its
//                                cross key/value; in49 the position id
//                                (index + 2); in50 an additive self-attention
//                                mask [1,1,P+1] -> out0 logits [15000] and
//                                out(1+2l)/out(2+2l) the grown caches [16,P+1,64]
//   tokenizer.json               the Hugging Face tokenizer (BpeDetokenizer)
// The step decoder cannot take an empty cache, so every cache starts with one
// zero slot that the mask hides.
//
// Decoding is greedy.  The decoder runs single-threaded: with GCC's OpenMP
// runtime every extra thread makes its small per-token layers slower.
//
// Recognize may be called from any one thread at a time; it does not touch
// the caller's Qt objects.
class MathRecognizer {
public:
    struct Options {
        int encoderThreads = 4;
        int maxTokens = 300;
    };

    // Loads the model directory.  Returns null and sets *error when a file is
    // missing or malformed.  The weights stay memory-mapped while the
    // recognizer lives.
    [[nodiscard]] static std::unique_ptr<MathRecognizer> Load(const std::filesystem::path& modelDir,
                                                              QString* error, Options options);
    [[nodiscard]] static std::unique_ptr<MathRecognizer> Load(const std::filesystem::path& modelDir,
                                                              QString* error) {
        return Load(modelDir, error, Options {});
    }

    ~MathRecognizer();
    MathRecognizer(const MathRecognizer&) = delete;
    MathRecognizer& operator=(const MathRecognizer&) = delete;

    // The LaTeX for the strokes, without display delimiters; nullopt when the
    // strokes hold no ink, `stop` was requested or the model failed to run.
    [[nodiscard]] std::optional<std::u16string> Recognize(std::span<const Stroke> strokes,
                                                          std::stop_token stop = {}) const;

    // The model's token ids for an image tensor (MathInkTensor); nullopt when
    // the tensor is not kMathInputSize x kMathInputSize values, `stop` was
    // requested or the model failed to run.  Exposed for tests and tools.
    [[nodiscard]] std::optional<std::vector<int>> RecognizeTokens(std::span<const float> tensor,
                                                                  std::stop_token stop = {}) const;

private:
    struct Impl;
    explicit MathRecognizer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace cnote::recognition
