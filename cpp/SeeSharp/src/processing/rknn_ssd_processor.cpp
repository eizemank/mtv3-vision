#include "processing/rknn_ssd_processor.hpp"
#include "processing/detection_label.hpp"
#include "platform/rga_bgr.hpp"

#include <rknn_api.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace
{
constexpr int side = 300;
constexpr int anchors = 1917;
constexpr int classes = 91;

void check(int status, const char* operation)
{
    if (status != RKNN_SUCC)
        throw std::runtime_error(std::string("SSD ") + operation + " failed (" +
                                 std::to_string(status) + ")");
}

struct Context
{
    rknn_context handle = 0;
    ~Context() { if (handle) rknn_destroy(handle); }
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
};

struct Outputs
{
    rknn_context context;
    rknn_output values[2]{};

    explicit Outputs(rknn_context ctx) : context(ctx)
    {
        for (unsigned i = 0; i < 2; ++i)
        {
            values[i].index = i;
            values[i].want_float = 1;
        }
        check(rknn_outputs_get(context, 2, values, nullptr), "outputs_get");
    }
    ~Outputs() { rknn_outputs_release(context, 2, values); }
    Outputs(const Outputs&) = delete;
    Outputs& operator=(const Outputs&) = delete;

    const float* tensor(unsigned index, size_t count) const
    {
        const auto& v = values[index];
        if (!v.buf || v.size != count * sizeof(float))
            throw std::runtime_error("SSD unexpected tensor size");
        return static_cast<const float*>(v.buf);
    }
};

class SsdProcessor final : public IFrameProcessor
{
    Context ctx_;
    YoloParams params_;
    std::array<std::array<float, anchors>, 4> priors_;
    std::array<int, classes> ids_;
    std::vector<std::string> labels_;
    unsigned boxesIndex_ = 0;
    RgaBgr scaler_;
    cv::Mat input_;

    void loadTables(const std::filesystem::path& dir)
    {
        std::ifstream priors(dir / "box_priors.txt");
        for (auto& row : priors_)
            for (float& value : row)
                if (!(priors >> value) || !std::isfinite(value))
                    throw std::runtime_error("SSD missing or invalid box_priors.txt");

        // SDK labels include background and unused COCO categories. Keep the
        // same dense zero-based IDs as the YOLO metadata on the wire.
        std::ifstream names(params_.classNamesFile);
        for (int& id : ids_)
        {
            std::string label;
            if (!std::getline(names, label))
                throw std::runtime_error("SSD expected SDK coco_labels_list.txt");
            if (!label.empty() && label.back() == '\r')
                label.pop_back();
            id = -1;
            if (!label.empty() && label != "???")
            {
                id = static_cast<int>(labels_.size());
                labels_.push_back(label);
            }
        }
        if (ids_[0] != -1 || labels_.size() != 80)
            throw std::runtime_error("SSD invalid SDK COCO labels");
    }

    void loadModel()
    {
        std::ifstream f(params_.modelRknn, std::ios::binary | std::ios::ate);
        const auto size = f.tellg();
        if (size <= 0 || size > UINT32_MAX)
            throw std::runtime_error("SSD cannot open " + params_.modelRknn);
        std::vector<uint8_t> data(static_cast<size_t>(size));
        if (!f.seekg(0).read(reinterpret_cast<char*>(data.data()), size))
            throw std::runtime_error("SSD failed reading model");
        check(rknn_init(&ctx_.handle, data.data(), data.size(), 0), "init");
        rknn_input_output_num io{};
        check(rknn_query(ctx_.handle, RKNN_QUERY_IN_OUT_NUM, &io, sizeof io), "query");
        if (io.n_input != 1 || io.n_output != 2)
            throw std::runtime_error("SSD expected one input and two outputs");
        rknn_tensor_attr attr{};
        check(rknn_query(ctx_.handle, RKNN_QUERY_INPUT_ATTR, &attr, sizeof attr), "input");
        if (attr.n_elems != side * side * 3)
            throw std::runtime_error("SSD expected 300x300 input");
        for (unsigned i = 0; i < 2; ++i)
        {
            attr = {};
            attr.index = i;
            check(rknn_query(ctx_.handle, RKNN_QUERY_OUTPUT_ATTR, &attr, sizeof attr), "output");
            if (i == 0)
                boxesIndex_ = attr.n_elems == anchors * 4 ? 0 : 1;
            if (attr.n_elems != anchors * (i == boxesIndex_ ? 4 : classes))
                throw std::runtime_error("SSD expected 1917 boxes and 91 class logits");
        }
    }

    std::vector<BlobMetaData> decode(const float* offsets, const float* logits,
                                     cv::Size size) const
    {
        std::vector<BlobMetaData> candidates;
        const float threshold = params_.confidenceThreshold;
        const float cutoff = threshold <= 0 ? -INFINITY : threshold >= 1 ? INFINITY :
                             std::log(threshold / (1 - threshold));
        for (int i = 0; i < anchors; ++i)
        {
            const float* scores = logits + i * classes;
            const auto best = std::max_element(scores + 1, scores + classes);
            const int id = ids_[best - scores];
            if (id < 0 || !std::isfinite(*best) || *best < cutoff)
                continue;
            const float* d = offsets + i * 4;
            const float cy = priors_[0][i] + d[0] * priors_[2][i] / 10;
            const float cx = priors_[1][i] + d[1] * priors_[3][i] / 10;
            const float h = priors_[2][i] * std::exp(d[2] / 5) / 2;
            const float w = priors_[3][i] * std::exp(d[3] / 5) / 2;
            auto pixel = [](float x, int length) {
                return cvRound(std::clamp(x, 0.f, 1.f) * length);
            };
            const int x = pixel(cx - w, size.width), y = pixel(cy - h, size.height);
            cv::Rect box(x, y, pixel(cx + w, size.width) - x, pixel(cy + h, size.height) - y);
            if (box.empty())
                continue;
            BlobMetaData item;
            item.id = id;
            item.boundingBox = box;
            item.center = {x + box.width * .5f, y + box.height * .5f};
            item.area = item.confidence = 1.f / (1.f + std::exp(-*best));
            candidates.push_back(std::move(item));
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            return a.confidence > b.confidence;
        });
        std::vector<BlobMetaData> kept;
        for (const auto& item : candidates)
        {
            if (std::none_of(kept.begin(), kept.end(), [&](const auto& other) {
                if (item.id != other.id)
                    return false;
                const auto& a = item.boundingBox;
                const auto& b = other.boundingBox;
                const int overlap = (a & b).area();
                return overlap > params_.nmsThreshold * (a.area() + b.area() - overlap);
            }))
                kept.push_back(item);
            if (kept.size() >= static_cast<size_t>(std::max(1, params_.maxObjects)))
                break;
        }
        return kept;
    }

public:
    explicit SsdProcessor(const YoloParams& params) : params_(params)
    {
        loadTables(std::filesystem::path(params.modelRknn).parent_path());
        loadModel();
    }

    std::pair<cv::Mat, std::vector<BlobMetaData>> process(cv::Mat& frame) override
    {
        // Match Rockchip's SSD demo: stretched BGR, no YOLO letterbox or RGB swap.
        if (!scaler_.convert(frame, input_, {side, side}))
            cv::resize(frame, input_, {side, side});
        rknn_input in{};
        in.type = RKNN_TENSOR_UINT8;
        in.fmt = RKNN_TENSOR_NHWC;
        in.size = side * side * 3;
        in.buf = input_.data;
        check(rknn_inputs_set(ctx_.handle, 1, &in), "inputs_set");
        check(rknn_run(ctx_.handle, nullptr), "run");
        Outputs out(ctx_.handle);
        auto items = decode(out.tensor(boxesIndex_, anchors * 4),
                            out.tensor(1 - boxesIndex_, anchors * classes), frame.size());
        cv::Mat result = frame.clone();
        std::vector<cv::Rect> labelAreas;
        for (const auto& item : items)
        {
            const auto& label = labels_[item.id];
            const auto& box = item.boundingBox;
            cv::Scalar color(0, 220, 0), text = color;
            if (const auto* custom = findClassColors(params_.classColors, label, item.id))
            {
                color = custom->box.value_or(color);
                text = custom->label.value_or(text);
            }
            cv::rectangle(result, box, color, 2);
            drawDetectionLabel(result, labelAreas, box, label + cv::format(" %.2f", item.confidence), text);
        }
        return {result, std::move(items)};
    }
};
}

std::unique_ptr<IFrameProcessor> makeRknnSsdProcessor(const YoloParams& params)
{
    return std::make_unique<SsdProcessor>(params);
}
