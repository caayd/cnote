#include "recognition/MathRecognizer.h"

#include <QFile>
#include <QString>

#include <net.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>

#include "recognition/BpeDetokenizer.h"
#include "recognition/MathInkInput.h"

namespace cnote::recognition {
namespace {

constexpr int kLayers = 12;
constexpr int kHeads = 16;
constexpr int kHeadDim = 64;
constexpr int kBos = 0;
constexpr int kEos = 2;
constexpr int kPositionOffset = 2;  // the decoder's learned positions start at 2
constexpr float kMasked = -1e4f;

// Blob names, built once: in0..in50 and out0..out24.
struct BlobNames {
    std::array<std::string, 1 + 4 * kLayers + 2> in;
    std::array<std::string, 1 + 4 * kLayers> out;
    BlobNames() {
        for (std::size_t i = 0; i < in.size(); ++i) {
            in[i] = "in" + std::to_string(i);
        }
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = "out" + std::to_string(i);
        }
    }
};
const BlobNames& Names() {
    static const BlobNames names;
    return names;
}

// A (1,16,L,64) 4-D blob as the (16,L,64) 3-D layout the step decoder takes.
ncnn::Mat As3d(const ncnn::Mat& m) {
    return m.dims == 4 ? m.reshape(m.w, m.h, m.c * m.d) : m;
}

ncnn::Mat IntBlob(int value) {
    ncnn::Mat m(1, std::size_t { 4 });
    *static_cast<int*>(m.data) = value;
    return m;
}

int ArgMax(const ncnn::Mat& logits) {
    const float* p = static_cast<const float*>(logits.data);
    return static_cast<int>(std::max_element(p, p + logits.total()) - p);
}

std::u16string StripDisplayDelimiters(std::u16string latex) {
    const auto trim = [&] {
        const auto first = latex.find_first_not_of(u" \t\n");
        const auto last = latex.find_last_not_of(u" \t\n");
        latex = first == std::u16string::npos ? std::u16string() : latex.substr(first, last - first + 1);
    };
    trim();
    if (latex.starts_with(u"\\[")) {
        latex.erase(0, 2);
    }
    if (latex.ends_with(u"\\]")) {
        latex.erase(latex.size() - 2);
    }
    trim();
    return latex;
}

}  // namespace

struct MathRecognizer::Impl {
    // One network plus the mapped weights it references; the network is
    // destroyed first.
    struct Model {
        QFile weights;
        ncnn::Net net;
    };
    Options options;
    Model encoder, crossKv, decoder;
    BpeDetokenizer detokenizer;

    Impl(Options o, BpeDetokenizer d) : options(o), detokenizer(std::move(d)) {}

    static bool LoadModel(Model& model, const std::filesystem::path& dir, const char* name, int threads,
                          QString* error) {
        model.net.opt.num_threads = threads;
        model.net.opt.use_vulkan_compute = false;
        const QString base = QString::fromStdU16String((dir / name).u16string());
        QFile param(base + QStringLiteral(".ncnn.param"));
        if (!param.open(QIODevice::ReadOnly)) {
            *error = QStringLiteral("cannot read %1: %2").arg(param.fileName(), param.errorString());
            return false;
        }
        const QByteArray text = param.readAll();  // null-terminated, as load_param_mem needs
        if (model.net.load_param_mem(text.constData()) != 0) {
            *error = QStringLiteral("%1 is not an ncnn model").arg(param.fileName());
            return false;
        }
        model.weights.setFileName(base + QStringLiteral(".ncnn.bin"));
        uchar* mapped = model.weights.open(QIODevice::ReadOnly) ? model.weights.map(0, model.weights.size()) : nullptr;
        if (mapped == nullptr) {
            *error = QStringLiteral("cannot map %1: %2").arg(model.weights.fileName(), model.weights.errorString());
            return false;
        }
        const std::size_t used = model.net.load_model(mapped);
        if (used != static_cast<std::size_t>(model.weights.size())) {
            *error = QStringLiteral("%1 does not match %2.ncnn.param").arg(model.weights.fileName(), base);
            return false;
        }
        return true;
    }

    // Each layer's cross-attention key and value for one image.
    bool Encode(std::span<const float> tensor, std::vector<ncnn::Mat>& cross) const {
        // ncnn::Mat does not write through a const pointer; the copy keeps the
        // caller's tensor untouched.
        ncnn::Mat pixels(kMathInputSize, kMathInputSize, 1);
        std::memcpy(pixels.data, tensor.data(), tensor.size_bytes());
        ncnn::Mat states;
        ncnn::Extractor encode = encoder.net.create_extractor();
        if (encode.input("in0", pixels) != 0 || encode.extract("out0", states) != 0) {
            return false;
        }
        ncnn::Extractor project = crossKv.net.create_extractor();
        if (project.input("in0", states) != 0) {
            return false;
        }
        cross.resize(2 * kLayers);
        for (int i = 0; i < 2 * kLayers; ++i) {
            ncnn::Mat m;
            if (project.extract(Names().out[static_cast<std::size_t>(i)].c_str(), m) != 0) {
                return false;
            }
            cross[static_cast<std::size_t>(i)] = As3d(m);
        }
        return true;
    }

    // One decoding step: feeds `token` at `position`, grows the caches and
    // returns the next token, or -1 on an ncnn error.
    int Step(int token, int position, std::vector<ncnn::Mat>& selfKv, const std::vector<ncnn::Mat>& cross) const {
        const BlobNames& names = Names();
        const int cached = selfKv.front().h;
        ncnn::Mat mask(cached + 1, 1, 1, std::size_t { 4 });  // must be 3-D: 2-D broadcasts over the wrong axes
        mask.fill(0.0f);
        static_cast<float*>(mask.data)[0] = kMasked;
        ncnn::Extractor step = decoder.net.create_extractor();
        bool ok = step.input("in0", IntBlob(token)) == 0;
        for (int l = 0; l < kLayers && ok; ++l) {
            const auto base = static_cast<std::size_t>(1 + 4 * l);
            ok = step.input(names.in[base].c_str(), selfKv[static_cast<std::size_t>(2 * l)]) == 0 &&
                 step.input(names.in[base + 1].c_str(), selfKv[static_cast<std::size_t>(2 * l + 1)]) == 0 &&
                 step.input(names.in[base + 2].c_str(), cross[static_cast<std::size_t>(2 * l)]) == 0 &&
                 step.input(names.in[base + 3].c_str(), cross[static_cast<std::size_t>(2 * l + 1)]) == 0;
        }
        ok = ok && step.input(names.in[1 + 4 * kLayers].c_str(), IntBlob(position + kPositionOffset)) == 0 &&
             step.input(names.in[2 + 4 * kLayers].c_str(), mask) == 0;
        ncnn::Mat logits;
        ok = ok && step.extract("out0", logits) == 0;
        for (std::size_t i = 0; i < selfKv.size() && ok; ++i) {
            ok = step.extract(names.out[i + 1].c_str(), selfKv[i]) == 0;
        }
        return ok ? ArgMax(logits) : -1;
    }
};

MathRecognizer::MathRecognizer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
MathRecognizer::~MathRecognizer() = default;

std::unique_ptr<MathRecognizer> MathRecognizer::Load(const std::filesystem::path& modelDir, QString* error,
                                                     Options options) {
    std::optional<BpeDetokenizer> detokenizer =
        BpeDetokenizer::Load(QString::fromStdU16String((modelDir / "tokenizer.json").u16string()), error);
    if (!detokenizer) {
        return nullptr;
    }
    auto impl = std::make_unique<Impl>(options, std::move(*detokenizer));
    const int threads = std::max(1, options.encoderThreads);
    if (!Impl::LoadModel(impl->encoder, modelDir, "tt_enc", threads, error) ||
        !Impl::LoadModel(impl->crossKv, modelDir, "tt_crosskv", threads, error) ||
        !Impl::LoadModel(impl->decoder, modelDir, "tt_decM", 1, error)) {
        return nullptr;
    }
    return std::unique_ptr<MathRecognizer>(new MathRecognizer(std::move(impl)));
}

std::optional<std::vector<int>> MathRecognizer::RecognizeTokens(std::span<const float> tensor,
                                                                std::stop_token stop) const {
    if (tensor.size() != static_cast<std::size_t>(kMathInputSize) * kMathInputSize) {
        return std::nullopt;
    }
    std::vector<ncnn::Mat> cross;
    if (stop.stop_requested() || !impl_->Encode(tensor, cross)) {
        return std::nullopt;
    }
    ncnn::Mat dummy(kHeadDim, 1, kHeads, std::size_t { 4 });
    dummy.fill(0.0f);
    std::vector<ncnn::Mat> selfKv(2 * kLayers, dummy);
    std::vector<int> ids;
    int next = impl_->Step(kBos, 0, selfKv, cross);
    while (next >= 0 && next != kEos && static_cast<int>(ids.size()) < impl_->options.maxTokens) {
        if (stop.stop_requested()) {
            return std::nullopt;
        }
        ids.push_back(next);
        next = impl_->Step(next, static_cast<int>(ids.size()), selfKv, cross);
    }
    if (next < 0) {
        return std::nullopt;
    }
    return ids;
}

std::optional<std::u16string> MathRecognizer::Recognize(std::span<const Stroke> strokes, std::stop_token stop) const {
    const QImage ink = RenderMathInk(strokes);
    if (ink.isNull()) {
        return std::nullopt;
    }
    const std::optional<std::vector<int>> ids = RecognizeTokens(MathInkTensor(ink), stop);
    if (!ids) {
        return std::nullopt;
    }
    return StripDisplayDelimiters(impl_->detokenizer.Decode(*ids));
}

}  // namespace cnote::recognition
