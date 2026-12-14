// Run on MTV3 with the SDK's rknn_ssd_demo/model/road.bmp and deployed SDK files.
#include "platform/rga_bgr.hpp"
#include "processing/rknn_ssd_processor.hpp"
#include <iostream>
#include <set>

int main(int argc, char** argv)
{
    if (argc != 4)
    {
        std::cerr << "usage: ssd_smoke model.rknn coco_labels_list.txt road.bmp\n";
        return 2;
    }
    YoloParams p;
    p.modelRknn = argv[1];
    p.classNamesFile = argv[2];
    p.confidenceThreshold = .4f;
    auto detector = makeRknnSsdProcessor(p);
    auto road = cv::imread(argv[3]);
    if (road.empty())
        return 3;
    cv::Mat source, i420, nv12, bgr, reference, small;
    cv::resize(road, source, {1056, 784});
    cv::cvtColor(source, i420, cv::COLOR_BGR2YUV_I420);
    nv12 = i420.clone();
    const int pixels = source.rows * source.cols;
    for (int i = 0; i < pixels / 4; ++i)
    {
        nv12.data[pixels + 2*i] = i420.data[pixels + i];
        nv12.data[pixels + 2*i + 1] = i420.data[pixels + pixels/4 + i];
    }
    RgaBgr convert, resize;
    if (!convert.convert(nv12, bgr, source.size()) || !resize.convert(bgr, small, {300, 300}))
        return 4;
    cv::cvtColor(nv12, reference, cv::COLOR_YUV2BGR_NV12);
    const auto error = cv::mean(cv::abs(bgr - reference));
    std::cout << "NV12 mean absolute channel error " << error << std::endl;
    if (std::max({error[0], error[1], error[2]}) > 5)
        return 5;
    auto result = detector->process(bgr);
    std::set<int> ids;
    for (const auto& item : result.second)
    {
        std::cout << item.id << " " << item.confidence << " " << item.boundingBox << "\n";
        if (item.boundingBox.empty() || (item.boundingBox & cv::Rect(0,0,bgr.cols,bgr.rows)) != item.boundingBox ||
            item.confidence < p.confidenceThreshold || item.confidence > 1)
            return 6;
        ids.insert(item.id);
    }
    return ids.count(0) && ids.count(1) && ids.count(2) ? 0 : 7;
}
