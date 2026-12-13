#include "processing/aruco_processor.hpp"
#include <algorithm>
#include <string>
#include <opencv2/aruco.hpp>
#include <opencv2/imgproc.hpp>

namespace
{
int dictionaryByName(const std::string& name)
{
    if (name == "DICT_4X4_100") return cv::aruco::DICT_4X4_100;
    if (name == "DICT_4X4_250") return cv::aruco::DICT_4X4_250;
    if (name == "DICT_4X4_1000") return cv::aruco::DICT_4X4_1000;
    if (name == "DICT_5X5_50") return cv::aruco::DICT_5X5_50;
    if (name == "DICT_5X5_100") return cv::aruco::DICT_5X5_100;
    if (name == "DICT_5X5_250") return cv::aruco::DICT_5X5_250;
    if (name == "DICT_5X5_1000") return cv::aruco::DICT_5X5_1000;
    if (name == "DICT_6X6_50") return cv::aruco::DICT_6X6_50;
    if (name == "DICT_6X6_100") return cv::aruco::DICT_6X6_100;
    if (name == "DICT_6X6_250") return cv::aruco::DICT_6X6_250;
    if (name == "DICT_6X6_1000") return cv::aruco::DICT_6X6_1000;
    if (name == "DICT_7X7_50") return cv::aruco::DICT_7X7_50;
    if (name == "DICT_7X7_100") return cv::aruco::DICT_7X7_100;
    if (name == "DICT_7X7_250") return cv::aruco::DICT_7X7_250;
    if (name == "DICT_7X7_1000") return cv::aruco::DICT_7X7_1000;
    if (name == "DICT_ARUCO_ORIGINAL") return cv::aruco::DICT_ARUCO_ORIGINAL;
    return cv::aruco::DICT_4X4_50;
}

// Рамка, отметка первого угла и подпись "id=N" маркера. Раньше их рисовал
// cv::aruco::drawDetectedMarkers линией в 1 пиксель: после уменьшения кадра для
// превью она пропадала, а светлая рамка на светлом фоне была почти не видна.
// Здесь толщина растёт с размером кадра, под цветной линией и текстом лежит
// тёмная подложка, а цвет подписи задаётся отдельно (text_color).
void drawMarker(cv::Mat& image, const std::vector<cv::Point2f>& corners, int id,
                const cv::Scalar& borderColor, const cv::Scalar& textColor)
{
    const cv::Scalar shadow(0, 0, 0);
    const int side = std::min(image.cols, image.rows);
    const int thickness = std::max(2, cvRound(side / 240.0));   // 480p: 2, 1080p: 4

    std::vector<cv::Point> polygon;
    for (const cv::Point2f& p : corners)
        polygon.emplace_back(cvRound(p.x), cvRound(p.y));
    const std::vector<std::vector<cv::Point>> polygons{polygon};
    cv::polylines(image, polygons, true, shadow, thickness + 2, cv::LINE_AA);
    cv::polylines(image, polygons, true, borderColor, thickness, cv::LINE_AA);

    // Первый угол задаёт ориентацию маркера; цвет — как у drawDetectedMarkers
    // (цвет рамки с переставленными зелёным и красным каналами).
    const cv::Scalar cornerColor(borderColor[0], borderColor[2], borderColor[1]);
    const cv::Point corner = polygon.front(), half(thickness * 2, thickness * 2);
    cv::rectangle(image, corner - half, corner + half, shadow, thickness + 2, cv::LINE_AA);
    cv::rectangle(image, corner - half, corner + half, cornerColor, thickness, cv::LINE_AA);

    cv::Point2f center(0, 0);
    for (const cv::Point2f& p : corners)
        center += p;
    center *= 0.25f;
    const std::string text = "id=" + std::to_string(id);
    const double scale = std::max(0.5, side / 960.0);
    const int textThickness = std::max(2, cvRound(scale * 2.5));
    int baseline = 0;
    const cv::Size size = cv::getTextSize(text, cv::FONT_HERSHEY_SIMPLEX, scale,
                                          textThickness, &baseline);
    const cv::Point origin(cvRound(center.x) - size.width / 2,
                           cvRound(center.y) + size.height / 2);
    cv::putText(image, text, origin, cv::FONT_HERSHEY_SIMPLEX, scale, shadow,
                textThickness + 3, cv::LINE_AA);
    cv::putText(image, text, origin, cv::FONT_HERSHEY_SIMPLEX, scale, textColor,
                textThickness, cv::LINE_AA);
}
}

std::pair<cv::Mat, std::vector<BlobMetaData>> ArucoProcessor::process(cv::Mat& frame)
{
    cv::Mat resultFrame = frame.clone();
    std::vector<BlobMetaData> metadata;

#if CV_VERSION_MAJOR > 4 || (CV_VERSION_MAJOR == 4 && CV_VERSION_MINOR >= 6)
    cv::Ptr<cv::aruco::Dictionary> dictionary =
        cv::makePtr<cv::aruco::Dictionary>(
            cv::aruco::getPredefinedDictionary(dictionaryByName(params_.dictionary)));
#else
    cv::Ptr<cv::aruco::Dictionary> dictionary =
        cv::aruco::getPredefinedDictionary(dictionaryByName(params_.dictionary));
#endif

    std::vector<int> markerIds;
    std::vector<std::vector<cv::Point2f>> markerCorners;

    // Распознавание маркеров
    cv::aruco::detectMarkers(frame, dictionary, markerCorners, markerIds);

    // Визуализация + метаданные (как в python-версии)
    if (!markerIds.empty()) {
        for (size_t i = 0; i < markerIds.size(); ++i)
            drawMarker(resultFrame, markerCorners[i], markerIds[i],
                       params_.drawColor, params_.textColor);

        for (size_t i = 0; i < markerIds.size(); ++i) {
            if (!params_.allowedIds.empty() &&
                std::find(params_.allowedIds.begin(), params_.allowedIds.end(),
                          markerIds[i]) == params_.allowedIds.end())
                continue;
            const auto& pts = markerCorners[i];   // 4 угла маркера

            cv::Point2f center(0, 0);
            for (const auto& p : pts)
                center += p;
            center *= 0.25f;

            std::vector<cv::Point> ipts;
            for (const auto& p : pts)
                ipts.emplace_back(cvRound(p.x), cvRound(p.y));

            BlobMetaData meta;
            meta.id = markerIds[i];
            meta.center = center;
            meta.area = cv::contourArea(ipts);
            if (meta.area < params_.minArea || meta.area > params_.maxArea)
                continue;
            meta.boundingBox = cv::boundingRect(ipts);
            meta.points = pts;
            metadata.push_back(meta);
        }
    }

    return { resultFrame, metadata };
}
